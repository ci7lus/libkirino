# SPDX-License-Identifier: MPL-2.0
import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
import check_public


class PublicTestDiagnostics(unittest.TestCase):
    def test_swift_build_failure_keeps_early_compiler_error(self):
        output = ('Source.swift:1:1: error: unsupported declaration\n'
                  + 'warning: unused result\n' * 500 + 'error: fatalError\n')
        errors = io.StringIO()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'swift.log').write_text(output)
            with patch.object(check_public, 'run', return_value=1), \
                    contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
                self.assertFalse(check_public.swift(root, root, root, 3))
        self.assertIn('Source.swift:1:1: error: unsupported declaration', errors.getvalue())
        self.assertIn('error: fatalError', errors.getvalue())

    def test_required_command_failure_keeps_early_error(self):
        errors = io.StringIO()
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / 'build.log'
            command = [sys.executable, '-c',
                       'import sys; print("error: original cause"); print("warning\\n" * 2000); sys.exit(1)']
            with contextlib.redirect_stderr(errors), self.assertRaises(RuntimeError):
                check_public.require(command, log)
        self.assertIn('error: original cause', errors.getvalue())


if __name__ == '__main__':
    unittest.main()
