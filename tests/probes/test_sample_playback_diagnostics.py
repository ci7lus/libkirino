# SPDX-License-Identifier: MPL-2.0
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

def compile_probe(products, executable, source, support=()):
    libraries = products / 'KirinoTest.app/Contents/MacOS'
    return subprocess.run([
        'xcrun', 'swiftc', '-DDEBUG', '-swift-version', '6', '-parse-as-library',
        '-I', products, '-I', ROOT / 'apple/Sources/KirinoAppleBridge/include',
        '-Xcc', '-I' + str(ROOT / 'core/include'),
        '-Xcc', '-I' + str(ROOT / 'deinterlace/include'), '-F', products,
        '-F', products / 'PackageFrameworks', source, *support,
        libraries / 'KirinoTest.debug.dylib',
        '-Xlinker', '-rpath', '-Xlinker', libraries,
        '-Xlinker', '-rpath', '-Xlinker', products / 'KirinoTest.app/Contents/Frameworks',
        '-o', executable,
    ], capture_output=True, text=True)


class SamplePlaybackDiagnosticsTests(unittest.TestCase):
    def test_actual_sample_writer(self):
        products = Path(os.environ.get('KIRINO_DIAGNOSTIC_PRODUCTS',
            ROOT / '.local/build/consumer/macos-arm64/xcode/Build/Products/Debug'))
        libraries = products / 'KirinoTest.app/Contents/MacOS'
        self.assertTrue((libraries / 'KirinoTest.debug.dylib').is_file(), 'Build Debug macOS source consumer first')
        with tempfile.TemporaryDirectory(prefix='kirino-diagnostic-probe-') as directory:
            executable = Path(directory) / 'diagnostics'
            compiled = compile_probe(products, executable, ROOT / 'tests/probes/sample_playback_diagnostics.swift')
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([executable, directory, ROOT / '.local/fixtures/avc-stereo.ts'], capture_output=True, text=True, timeout=40)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('PASS bounded rotating diagnostic writer', result.stdout)

if __name__ == '__main__':
    unittest.main()
