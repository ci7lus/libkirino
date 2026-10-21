#!/usr/bin/env python3
"""Capture identity/launch checks without accessing screen or audio services."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('debug_capture', Path(__file__).resolve().parents[2] / 'scripts/debug_capture.py')
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)


class CaptureTests(unittest.TestCase):
    def test_existing_install_never_compiles_or_signs(self):
        with tempfile.TemporaryDirectory() as temporary:
            app = Path(temporary) / 'KirinoCapture.app'
            app.mkdir()
            with patch.object(capture, 'APP', app), patch.object(capture, 'verify') as verify, patch.object(capture.subprocess, 'run') as run:
                capture.install('-')
                verify.assert_called_once()
                run.assert_not_called()

    def test_changed_app_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            app = root / 'KirinoCapture.app'
            app.mkdir()
            (app / 'binary').write_bytes(b'changed')
            (root / 'identity.json').write_text('{"files": {"binary": "old"}}')
            with patch.object(capture, 'HOME', root), patch.object(capture, 'APP', app), patch.object(capture.subprocess, 'run') as run:
                with self.assertRaisesRegex(ValueError, 'Capture app changed'):
                    capture.verify()
                run.assert_not_called()

    def test_launch_uses_app_via_open(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / 'capture'
            def opened(command, **kwargs):
                (output / 'helper.log').write_text('screenRecordingGranted=false\n')
                self.assertEqual(command[:4], ['/usr/bin/open', '-n', '-W', '-g'])
                self.assertEqual(command[-2:], ['--args', '--preflight'])
                self.assertIn(str(capture.APP), command)
            with patch.object(capture, 'verify'), patch.object(capture.subprocess, 'run', side_effect=opened):
                capture.launch(['--preflight'], output)

    def test_capture_output_is_not_overwritten(self):
        with tempfile.TemporaryDirectory() as temporary:
            with patch.object(capture, 'verify'), patch.object(capture.subprocess, 'run') as run:
                with self.assertRaises(FileExistsError):
                    capture.launch(['--preflight'], Path(temporary))
                run.assert_not_called()


if __name__ == '__main__':
    unittest.main()
