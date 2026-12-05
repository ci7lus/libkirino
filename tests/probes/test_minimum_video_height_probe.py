"""Exercise consumer CLI validation without starting a build or a display."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class MinimumVideoHeightProbeTests(unittest.TestCase):
    def invoke(self, *extra):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            return subprocess.run([
                sys.executable, ROOT / 'scripts/apple_consumer.py', 'build',
                '--destination', 'macos-arm64', '--package', directory / 'absent',
                '--fixture', directory / 'input.ts', '--playback-seconds', '1',
                '--playback-scenario', 'minimum-video-height', *extra,
            ], cwd=ROOT, capture_output=True, text=True)

    def test_valid_minimum_height_reaches_package_validation(self):
        result = self.invoke('--minimum-video-height', '540', '--service-id', '1')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('SBOM.spdx.jsonld', result.stdout + result.stderr)

    def test_out_of_range_height_is_rejected_before_build(self):
        for height in ['0', '-1', '2161']:
            result = self.invoke('--minimum-video-height', height)
            self.assertEqual(result.returncode, 2)
            self.assertNotIn('SBOM.spdx.jsonld', result.stdout + result.stderr)

    def test_baseline_requires_no_minimum(self):
        result = self.invoke()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('SBOM.spdx.jsonld', result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
