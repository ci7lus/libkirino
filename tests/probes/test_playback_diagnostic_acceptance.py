# SPDX-License-Identifier: MPL-2.0
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from tests.probes.test_sample_playback_diagnostics import ROOT, compile_probe

class PlaybackDiagnosticAcceptanceTests(unittest.TestCase):
    def test_each_stage_persists_from_real_session(self):
        products = Path(os.environ.get('KIRINO_DIAGNOSTIC_PRODUCTS', ROOT / '.local/build/consumer/macos-arm64/xcode/Build/Products/Debug'))
        with tempfile.TemporaryDirectory(prefix='kirino-stall-acceptance-') as directory:
            executable = Path(directory) / 'acceptance'
            compiled = compile_probe(products, executable, ROOT / 'tests/probes/playback_diagnostic_acceptance.swift',
                [ROOT / 'apple/Tests/Support' / name for name in
                 ('FakeMediaWorker.swift', 'FakeOutput.swift', 'SyntheticSamples.swift', 'FixtureIdentities.swift')])
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([executable, directory], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stdout.count('PASS persisted'), 5)

if __name__ == '__main__':
    unittest.main()
