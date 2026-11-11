# SPDX-License-Identifier: MPL-2.0
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import subprocess
import tempfile
from threading import Event, Thread
import unittest

ROOT = Path(__file__).resolve().parents[2]


class SampleFileSelectionTests(unittest.TestCase):
    def test_selection_and_access_lifetime(self):
        with tempfile.TemporaryDirectory(prefix='kirino-file-selection-') as directory:
            executable = Path(directory) / 'selection-tests'
            subprocess.run([
                'xcrun', 'swiftc', '-swift-version', '6', '-parse-as-library',
                ROOT / 'examples/apple-player/Shared/FileSelection.swift',
                ROOT / 'tests/probes/sample_file_selection.swift', '-o', executable,
            ], check=True)
            result = subprocess.run([executable], check=True, capture_output=True, text=True)
            self.assertIn('PASS selection and access lifetime', result.stdout)

    def test_actual_sample_playback_lifecycle(self):
        fixture = ROOT / '.local/fixtures/avc-stereo.ts'
        captions = ROOT / '.local/fixtures/p5-captions.ts'
        if not fixture.is_file() or not captions.is_file():
            self.skipTest('Generate Apple fixtures first')
        with tempfile.TemporaryDirectory(prefix='kirino-sample-playback-') as directory:
            executable = self.build_sample_playback_probe(directory)
            release = Event()

            class StalledInput(BaseHTTPRequestHandler):
                def do_GET(self):
                    self.send_response(200)
                    self.send_header('Content-Type', 'video/mp2t')
                    self.send_header('Content-Length', '1048576')
                    self.end_headers()
                    release.wait(30)

                def log_message(self, *arguments):
                    pass

            with ThreadingHTTPServer(('127.0.0.1', 0), StalledInput) as server:
                thread = Thread(target=server.serve_forever, daemon=True)
                thread.start()
                try:
                    result = subprocess.run([
                        executable, fixture, f'http://127.0.0.1:{server.server_port}/stalled.ts', captions,
                    ], capture_output=True, text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                finally:
                    release.set()
                    server.shutdown()
                    thread.join()
            self.assertIn('PASS actual sample prepare', result.stdout)

    def test_actual_sample_playback_known_end(self):
        fixture = ROOT / '.local/acceptance/duration-vbr.ts'
        if not fixture.is_file():
            self.skipTest('Generate acceptance fixtures first')
        with tempfile.TemporaryDirectory(prefix='kirino-sample-playback-') as directory:
            executable = self.build_sample_playback_probe(directory)
            result = subprocess.run([executable, '--known-end', fixture], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('PASS actual sample recording endpoint', result.stdout)

    def build_sample_playback_probe(self, directory):
        products = ROOT / '.local/build/package-consumer/xcode/Build/Products/Debug'
        libraries = products / 'KirinoTest.app/Contents/MacOS'
        app_library = libraries / 'KirinoTest.debug.dylib'
        if not app_library.is_file():
            self.skipTest('Build the Debug macOS package consumer first')
        executable = Path(directory) / 'model-tests'
        subprocess.run([
            'xcrun', 'swiftc', '-swift-version', '6', '-parse-as-library',
            '-I', products, '-F', products, '-F', products / 'PackageFrameworks',
            ROOT / 'tests/probes/sample_playback_input.swift', app_library,
            '-Xlinker', '-rpath', '-Xlinker', libraries,
            '-Xlinker', '-rpath', '-Xlinker', products / 'KirinoTest.app/Contents/Frameworks',
            '-o', executable,
        ], check=True)
        return executable


if __name__ == '__main__':
    unittest.main()
