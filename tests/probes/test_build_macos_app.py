#!/usr/bin/env python3
"""Exercise the macOS build entry point without invoking Apple build tools."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class BuildMacOSAppTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        scripts = self.root / 'scripts'
        scripts.mkdir()
        shutil.copy2(ROOT / 'scripts/build_macos_app.sh', scripts)
        (scripts / 'apple_consumer.py').write_text('''
import os
from pathlib import Path

def verify_prefix(prefix, destination):
    assert prefix == Path('.local/prefix/macos-arm64')
    assert destination == 'macos-arm64'
    with open('commands', 'a') as stream:
        stream.write('verify\\n')
    error = os.environ.get('PREFIX_ERROR')
    if error == 'stale':
        raise ValueError('dependency lock mismatch')
    if error == 'missing':
        raise FileNotFoundError('manifest.json')
    if error == 'unexpected':
        raise RuntimeError('unexpected verifier failure')
''')
        binary = self.root / 'bin'
        binary.mkdir()
        dispatcher = binary / 'python3'
        dispatcher.write_text(f'#!{sys.executable}\n' + '''
import json
import os
from pathlib import Path
import sys

if sys.argv[1] == '-':
    os.execv(sys.executable, [sys.executable, *sys.argv[1:]])
command = sys.argv[1:]
with open('commands', 'a') as stream:
    stream.write(json.dumps(command) + '\\n')
if command[0] == 'scripts/dependencies.py':
    assert Path('.local/packages/KirinoPlayer/old').is_file()
    assert Path('.local/build/package/old').is_file()
    assert not Path('.local/prefix/macos-arm64').exists()
    if os.environ.get('DEPS_FAIL'):
        sys.exit(3)
    Path('.local/prefix/macos-arm64').mkdir(parents=True)
elif command[0] == 'scripts/apple_package.py':
    assert not Path('.local/packages/KirinoPlayer').exists()
    assert not Path('.local/build/package').exists()
''')
        dispatcher.chmod(0o755)
        self.env = {**os.environ, 'PATH': f'{binary}:{os.environ["PATH"]}'}
        for directory in ('.local/packages/KirinoPlayer', '.local/build/package',
                          '.local/prefix/macos-arm64', '.local/debug-capture/KirinoCapture.app',
                          '.local/build/package-consumer'):
            target = self.root / directory
            target.mkdir(parents=True)
            (target / 'old').write_text('preserve until ready')

    def run_build(self, **environment):
        result = subprocess.run(['/bin/sh', str(self.root / 'scripts/build_macos_app.sh')],
                                cwd='/', env={**self.env, **environment}, text=True,
                                capture_output=True)
        commands = (self.root / 'commands').read_text().splitlines()
        return result, [line if line == 'verify' else json.loads(line) for line in commands]

    def assert_build_commands(self, commands):
        self.assertEqual(commands, [
            ['scripts/apple_package.py', '--prefix', 'macos-arm64=.local/prefix/macos-arm64',
             '--output', '.local/packages/KirinoPlayer', '--build-root', '.local/build/package'],
            ['scripts/apple_consumer.py', 'build', '--destination', 'macos-arm64',
             '--package', '.local/packages/KirinoPlayer', '--build-root', '.local/build/package-consumer'],
        ])
        for directory in ('.local/debug-capture/KirinoCapture.app', '.local/build/package-consumer'):
            self.assertTrue((self.root / directory / 'old').is_file())

    def test_valid_prefix_reused_before_package_cleanup(self):
        result, commands = self.run_build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[0], 'verify')
        self.assert_build_commands(commands[1:])
        self.assertTrue((self.root / '.local/prefix/macos-arm64/old').is_file())

    def test_stale_or_missing_prefix_rebuilt_before_package_cleanup(self):
        for error in ('stale', 'missing'):
            with self.subTest(error=error):
                if (self.root / 'commands').exists():
                    (self.root / 'commands').unlink()
                for directory in ('.local/packages/KirinoPlayer', '.local/build/package'):
                    target = self.root / directory
                    target.mkdir(parents=True, exist_ok=True)
                    (target / 'old').touch()
                result, commands = self.run_build(PREFIX_ERROR=error)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(commands[:2], ['verify', ['scripts/dependencies.py', 'build',
                    '--destination', 'macos-arm64', '--verify']])
                self.assert_build_commands(commands[2:])

    def test_dependency_failure_preserves_existing_package(self):
        result, commands = self.run_build(PREFIX_ERROR='stale', DEPS_FAIL='1')
        self.assertEqual(result.returncode, 3, result.stderr)
        self.assertEqual(len(commands), 2)
        self.assertTrue((self.root / '.local/packages/KirinoPlayer/old').is_file())
        self.assertTrue((self.root / '.local/build/package/old').is_file())

    def test_unexpected_verifier_error_preserves_all_outputs(self):
        result, commands = self.run_build(PREFIX_ERROR='unexpected')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('unexpected verifier failure', result.stderr)
        self.assertEqual(commands, ['verify'])
        for directory in ('.local/packages/KirinoPlayer', '.local/build/package',
                          '.local/prefix/macos-arm64'):
            self.assertTrue((self.root / directory / 'old').is_file())


if __name__ == '__main__':
    unittest.main()
