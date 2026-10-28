# SPDX-License-Identifier: MPL-2.0
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
RELEASE = ROOT / '.local/build/consumer/macos-arm64-release/xcode/Build/Products/Release'
DEBUG = ROOT / '.local/build/consumer/macos-arm64/xcode/Build/Products/Debug'

class PlaybackDiagnosticReleaseTests(unittest.TestCase):
    def test_release_excludes_diagnostics_after_debug_build(self):
        self.assertTrue((DEBUG / 'KirinoTest.app/Contents/Resources/BuildIdentity.json').is_file())
        app = RELEASE / 'KirinoTest.app'
        self.assertTrue(app.is_dir(), 'Build the Release absence-only consumer first')
        self.assertFalse(list(app.rglob('BuildIdentity.json')))
        symbols = subprocess.check_output(['nm', '-gjU', app / 'Contents/MacOS/KirinoTest'], text=True)
        for name in ('VideoDiagnostic', 'VideoStallRecorder', 'DiagnosticMailbox',
                     'PlaybackDiagnosticLog', 'PlaybackBuildIdentity', 'InputDiagnosticPublisher'):
            self.assertNotIn(name, symbols)
        with tempfile.TemporaryDirectory(prefix='kirino-release-api-') as directory:
            source = Path(directory) / 'api.swift'
            def compile(products):
                return subprocess.run(['xcrun', 'swiftc', '-typecheck', '-I', products,
                    '-I', ROOT / 'apple/Sources/KirinoAppleBridge/include',
                    '-Xcc', '-I' + str(ROOT / 'core/include'),
                    '-Xcc', '-I' + str(ROOT / 'deinterlace/include'), source],
                    capture_output=True, text=True)
            source.write_text('import KirinoPlayer\nfunc inspect(_ session: PlaybackSession) async { _ = await session.videoDiagnostics() }\n')
            self.assertEqual(compile(DEBUG).returncode, 0)
            rejected = compile(RELEASE)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("has no member 'videoDiagnostics'", rejected.stderr)
            source.write_text('import KirinoPlayer\nlet existing = PlaybackDiagnostic(code: -1, recoverable: false, limitReached: false)\n')
            preserved = compile(RELEASE)
            self.assertEqual(preserved.returncode, 0, preserved.stderr)

    def test_release_normal_launch_does_not_touch_logs(self):
        logs = Path.home() / 'Library/Logs/KirinoTest/Playback'
        def snapshot():
            return {p.name: (p.stat().st_size, p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).hexdigest())
                    for p in logs.glob('*') if p.is_file()}
        before = snapshot()
        app = RELEASE / 'KirinoTest.app'
        with tempfile.TemporaryDirectory(prefix='kirino-release-smoke-') as directory:
            output = Path(directory) / 'report.json'
            env = {**os.environ, 'KIRINO_PERFORMANCE_FIXTURE': str(ROOT / '.local/fixtures/diagnostic-long-interlaced.ts'),
                   'KIRINO_PERFORMANCE_REPORT': str(output), 'KIRINO_PERFORMANCE_SECONDS': '3'}
            with (Path(directory) / 'output.log').open('w') as stream:
                process = subprocess.Popen([app / 'Contents/MacOS/KirinoTest'], env=env, stdout=stream, stderr=subprocess.STDOUT)
                try:
                    time.sleep(1)
                    subprocess.run(['/usr/bin/open', '-a', app], check=True)
                    code = process.wait(timeout=30)
                finally:
                    if process.poll() is None:
                        process.terminate(); process.wait(timeout=5)
            self.assertEqual(code, 0)
            data = json.loads(output.read_text())
            self.assertEqual(data['status'], 'completed')
            self.assertGreater(data['samples'][-1]['videoFrames'], 0)
            self.assertNotIn('loggerDroppedRecords', data['samples'][-1])
        self.assertEqual(snapshot(), before)

if __name__ == '__main__':
    unittest.main()
