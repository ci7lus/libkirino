"""Regressions: an absent, skipped or failing native test must not report PASS."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class NativeGate(unittest.TestCase):
    def run_case(self, body, name='input'):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'CTestTestfile.cmake').write_text(body)
            return subprocess.run([sys.executable, str(ROOT / 'scripts/check.py'),
                                   'core', '--case', name, '--build-dir', str(path)],
                                  capture_output=True, text=True)

    def test_success_counts_real_executed_tests(self):
        result = self.run_case(f'add_test(input "{sys.executable}" "-c" "exit(0)")\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS input 1', result.stdout)

    def test_absent_test_is_unperformed(self):
        result = self.run_case('')
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('PASS ', result.stdout)

    def test_all_skipped_is_unperformed(self):
        result = self.run_case(f'add_test(input "{sys.executable}" "-c" "exit(77)")\nset_tests_properties(input PROPERTIES SKIP_RETURN_CODE 77)\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('PASS ', result.stdout)

    def test_failed_test_is_failure(self):
        result = self.run_case(f'add_test(input "{sys.executable}" "-c" "exit(1)")\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('PASS ', result.stdout)


if __name__ == '__main__':
    unittest.main()
