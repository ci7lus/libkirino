#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise source downloads into a source cache shared by several checkouts."""
import hashlib
import http.server
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest

ROOT = Path(__file__).resolve().parents[2]
DRIVER = '''
import json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import dependencies
dependencies.ROOT = Path(sys.argv[2])
dependencies.source_for('fake', json.loads(sys.argv[3]))
'''


def archive_bytes():
    data = b'source'
    member = tarfile.TarInfo('fake-1/README')
    member.size = len(data)
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w:gz') as tar:
        tar.addfile(member, io.BytesIO(data))
    return buffer.getvalue()


class DependencyCacheTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base = Path(folder.name).resolve()
        self.cache = self.base / 'cache'
        self.cache.mkdir()
        self.body = archive_bytes()
        self.barrier = threading.Barrier(2, timeout=10)
        test = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                body = test.body if self.path == '/good' else b'tampered'
                half = len(body) // 2
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body[:half])
                self.wfile.flush()
                if self.path == '/good':
                    test.barrier.wait()
                self.wfile.write(body[half:])

            def log_message(self, *args):
                pass

        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def checkout(self, name):
        checkout = self.base / name
        (checkout / '.local').mkdir(parents=True)
        (checkout / '.local/cache').symlink_to(self.cache)
        return checkout

    def download(self, checkout, path):
        dep = {'version': '1', 'url': f'http://127.0.0.1:{self.server.server_port}{path}',
               'sha256': hashlib.sha256(self.body).hexdigest(), 'source_dir': 'fake-1', 'patches': []}
        return subprocess.Popen([sys.executable, '-I', '-c', DRIVER, ROOT / 'scripts', checkout, json.dumps(dep)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_concurrent_downloads_of_one_archive_both_succeed(self):
        downloads = [self.download(self.checkout(name), '/good') for name in ('a', 'b')]
        for download in downloads:
            _, stderr = download.communicate(timeout=30)
            self.assertEqual(download.returncode, 0, stderr)
        self.assertEqual(sorted(p.name for p in self.cache.iterdir()), ['fake-1.tar.gz'])
        self.assertEqual((self.cache / 'fake-1.tar.gz').read_bytes(), self.body)
        for name in ('a', 'b'):
            self.assertEqual((self.base / name / '.local/src/locked/fake-1/README').read_text(), 'source')

    def test_checksum_mismatch_leaves_no_archive_or_partial_download(self):
        download = self.download(self.checkout('a'), '/tampered')
        _, stderr = download.communicate(timeout=30)
        self.assertNotEqual(download.returncode, 0)
        self.assertIn('source checksum mismatch', stderr)
        self.assertEqual(list(self.cache.iterdir()), [])


if __name__ == '__main__':
    unittest.main()
