"""Regressions: an absent, skipped or failing native test must not report PASS."""
import os
import fcntl
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('check_driver', ROOT / 'scripts/check.py')
DRIVER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DRIVER)


class NativeGate(unittest.TestCase):
    def playback_report(self):
        return {'status': 'completed', 'activeSeconds': 10, 'timingStatus': 'pass',
                'runtimeUnchanged': True, 'sourceUnchanged': True,
                'stalePresentationSamples': 0, 'limitsReached': 0,
                'suppliedVideoFrames': 60, 'suppliedAudioSamples': 48000,
                'displayedSamples': 100, 'clockAdvanceSamples': 100,
                'peakPendingBytes': 96 << 20, 'peakRetainedOutputBytes': 192 << 20,
                'lastObservation': {'storage': {
                    'pendingBytesLimit': 384 << 20, 'retainedOutputBytesLimit': 576 << 20,
                    'sharedVideoBytesLimit': 1536 << 20, 'peakSharedVideoBytes': 384 << 20}},
                'histogram': {'samples': 100}}

    def test_playback_gate_accepts_large_images_within_effective_limits(self):
        self.assertEqual(DRIVER.validate_playback_report(self.playback_report(), 10), 1)

    def test_playback_gate_requires_shared_video_measurement_and_checks_its_limit(self):
        data = self.playback_report()
        storage = data['lastObservation']['storage']
        for peak in (None, storage['sharedVideoBytesLimit'] + 1):
            storage['peakSharedVideoBytes'] = peak
            with self.subTest(peak=peak), self.assertRaises(RuntimeError):
                DRIVER.validate_playback_report(data, 10)

    def test_playback_gate_rejects_short_unverified_or_changed_runs(self):
        data = self.playback_report()
        for key, value in [('status', 'running'), ('activeSeconds', 9.9),
                           ('timingStatus', 'unverified'), ('runtimeUnchanged', False),
                           ('sourceUnchanged', False), ('stalePresentationSamples', 1),
                           ('suppliedVideoFrames', 0), ('displayedSamples', 0),
                           ('limitsReached', 1), ('peakPendingBytes', (384 << 20) + 1),
                           ('peakRetainedOutputBytes', (576 << 20) + 1)]:
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                DRIVER.validate_playback_report({**data, key: value}, 10)

    def test_swift_filter_selects_only_requested_suite(self):
        args = SimpleNamespace(suite='apple', case='InputTests')
        with tempfile.TemporaryDirectory() as directory:
            with patch.object(DRIVER, 'logged', return_value='Executed 1 test, with 0 failures') as logged:
                self.assertEqual(DRIVER.native(args, Path(directory)), 1)
            expression = logged.call_args.args[0][-1]
            self.assertRegex('KirinoPlayerTests.InputTests/testRead', expression)
            self.assertNotRegex('KirinoPlayerTests.HTTPInputTests/testRead', expression)

    def test_swift_continuation_misuse_rejects_successful_assertions(self):
        args = SimpleNamespace(suite='apple', case='InputTests')
        output = ('SWIFT TASK CONTINUATION MISUSE: wait() leaked its continuation without resuming it.\n'
                  'Executed 7 tests, with 0 failures\n')
        with tempfile.TemporaryDirectory() as directory:
            with patch.object(DRIVER, 'logged', return_value=output):
                with self.assertRaisesRegex(RuntimeError, 'continuation misuse'):
                    DRIVER.native(args, Path(directory))

    def test_deadline_terminates_descendant_holding_resource(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            lock = root / 'held.lock'
            pid = root / 'child.pid'
            child = ('import fcntl,time,pathlib,os; '
                     f'f=open({str(lock)!r},"w"); fcntl.flock(f,fcntl.LOCK_EX); '
                     f'pathlib.Path({str(pid)!r}).write_text(str(os.getpid())); time.sleep(30)')
            parent = ('import subprocess,sys,time,pathlib; '
                      f'subprocess.Popen([sys.executable,"-c",{child!r}]); '
                      'time.sleep(30)')
            try:
                with self.assertRaises(subprocess.TimeoutExpired):
                    DRIVER.logged([sys.executable, '-c', parent], root / 'run.log', timeout=0.5)
                self.assertTrue(pid.exists(), 'child did not reach the lock barrier')
                with lock.open('r') as stream:
                    try:
                        fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    except BlockingIOError:
                        self.fail('deadline left the native test child holding a resource')
            finally:
                if pid.exists():
                    try:
                        os.kill(int(pid.read_text()), 9)
                    except ProcessLookupError:
                        pass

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
