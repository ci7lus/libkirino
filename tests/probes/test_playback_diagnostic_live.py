# SPDX-License-Identifier: MPL-2.0
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Event, Thread
import time
import unittest
from tests.probes.test_sample_playback_diagnostics import ROOT, compile_probe

class PlaybackDiagnosticLiveTests(unittest.TestCase):
    def test_paced_live_dvr_diagnostics(self):
        products = Path(os.environ.get('KIRINO_DIAGNOSTIC_PRODUCTS', ROOT / '.local/build/consumer/macos-arm64/xcode/Build/Products/Debug'))
        fixture = ROOT / '.local/fixtures/diagnostic-long-interlaced.ts'
        self.assertTrue(fixture.is_file(), 'Generate the documented 660-second fixture')
        release, requests = Event(), []
        rate = fixture.stat().st_size / 660
        class PacedInput(BaseHTTPRequestHandler):
            def do_GET(self):
                requests.append(self.path)
                self.send_response(200); self.send_header('Content-Type', 'video/mp2t'); self.end_headers()
                try:
                    with fixture.open('rb') as stream:
                        self.wfile.write(stream.read(2 * 1024 * 1024)); self.wfile.flush()
                        begin, sent = time.monotonic(), 0
                        while not release.is_set():
                            block = stream.read(188 * 64)
                            if not block:
                                break
                            sent += len(block)
                            if release.wait(max(0, sent / rate - (time.monotonic() - begin))):
                                break
                            self.wfile.write(block); self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass
            def log_message(self, *args):
                pass
        with tempfile.TemporaryDirectory(prefix='kirino-live-diagnostics-') as directory:
            executable = Path(directory) / 'live'
            compiled = compile_probe(products, executable, ROOT / 'tests/probes/playback_diagnostic_live.swift')
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            with ThreadingHTTPServer(('127.0.0.1', 0), PacedInput) as server:
                thread = Thread(target=server.serve_forever, daemon=True); thread.start()
                try:
                    result = subprocess.run([executable, f'http://127.0.0.1:{server.server_port}/live.ts', Path(directory) / 'logs'],
                        capture_output=True, text=True, timeout=70)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn('PASS paced live DVR diagnostic publication', result.stdout)
                    self.assertEqual(len(requests), 1)
                finally:
                    release.set(); server.shutdown(); thread.join()

if __name__ == '__main__':
    unittest.main()
