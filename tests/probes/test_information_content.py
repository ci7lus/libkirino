"""Generated content facades must track the existing owned field schema."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'scripts/generate_information_content.py'


class InformationContentGenerationTests(unittest.TestCase):
    def test_formatter_failure_preserves_output(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'content.swift'
            output.write_text('original')
            result = subprocess.run([sys.executable, str(SCRIPT), '--output', str(output)],
                                    env={**os.environ, 'PATH': directory}, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b'swift-format', result.stderr)
            self.assertEqual(output.read_text(), 'original')


    def test_checked_in_facades_are_current(self):
        subprocess.run([sys.executable, str(SCRIPT), '--check'], check=True)

    def test_check_rejects_missing_and_modified_output(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'content.swift'
            command = [sys.executable, str(SCRIPT), '--output', str(output)]
            self.assertNotEqual(subprocess.run([*command, '--check'], capture_output=True).returncode, 0)
            subprocess.run(command, check=True)
            subprocess.run([*command, '--check'], check=True)
            output.write_text(output.read_text().replace('public var eventID', 'private var eventID'))
            self.assertNotEqual(subprocess.run([*command, '--check'], capture_output=True).returncode, 0)


if __name__ == '__main__':
    unittest.main()
