#!/usr/bin/env python3
"""Exercise package and macOS app entry points without Apple build tools."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
DESTINATIONS = ('macos-arm64', 'macos-x86_64', 'ios-arm64', 'ios-simulator-arm64')
VERIFY_COMMANDS = [['verify', destination] for destination in DESTINATIONS]


def prefix_path(destination):
    directory = 'package-media-extension' if destination.startswith('macos-') else 'video-owned'
    return f'.local/prefix/{directory}/{destination}'


MANIFEST = json.dumps({'identity': {'debug_symbols': True}})


class BuildMacOSAppTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        scripts = self.root / 'scripts'
        scripts.mkdir()
        for name in ('build_macos_app.sh', 'build_package.sh', 'dependencies.py'):
            shutil.copy2(ROOT / 'scripts' / name, scripts)
        (scripts / 'apple_consumer.py').write_text('''
import json
import os
from pathlib import Path

def verify_prefix(prefix, destination, media_extension=False):
    assert media_extension == destination.startswith('macos-')
    assert prefix == Path('.local/prefix') / ('package-media-extension' if media_extension else 'video-owned') / destination
    with open('commands', 'a') as stream:
        stream.write(json.dumps(['verify', destination]) + '\\n')
    if destination != os.environ.get('PREFIX_DESTINATION', 'macos-arm64'):
        return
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
    destination = command[command.index('--destination') + 1]
    assert ('--app-extension' in command) == destination.startswith('macos-')
    prefix = Path(command[command.index('--prefix') + 1])
    assert not prefix.exists()
    if os.environ.get('DEPS_FAIL'):
        sys.exit(3)
    prefix.mkdir(parents=True)
    (prefix / 'manifest.json').write_text(json.dumps({'identity': {'debug_symbols': True}}))
elif command[0] == 'scripts/apple_package.py':
    assert not Path('.local/packages/KirinoPlayer').exists()
    assert Path('.local/build/package/old').is_file()
    Path('.local/packages/KirinoPlayer').mkdir(parents=True)
''')
        dispatcher.chmod(0o755)
        self.env = {**os.environ, 'PATH': f'{binary}:{os.environ["PATH"]}'}
        for directory in ('.local/packages/KirinoPlayer', '.local/build/package',
                          *(prefix_path(destination) for destination in DESTINATIONS),
                          '.local/prefix/ios-simulator-arm64', '.local/debug-capture/KirinoCapture.app',
                          '.local/build/package-consumer'):
            target = self.root / directory
            target.mkdir(parents=True)
            (target / 'old').write_text('preserve until ready')
        for destination in DESTINATIONS:
            (self.root / prefix_path(destination) / 'manifest.json').write_text(MANIFEST)

    def run_build(self, script='build_macos_app.sh', arguments=(), **environment):
        result = subprocess.run(['/bin/sh', str(self.root / 'scripts' / script), *arguments],
                                cwd='/', env={**self.env, **environment}, text=True,
                                capture_output=True)
        log = self.root / 'commands'
        commands = log.read_text().splitlines() if log.exists() else []
        return result, [json.loads(line) for line in commands]

    def assert_build_commands(self, commands, app=True):
        expected = [
            ['scripts/apple_package.py', '--prefix', 'macos-arm64=.local/prefix/package-media-extension/macos-arm64',
             '--prefix', 'macos-x86_64=.local/prefix/package-media-extension/macos-x86_64',
             '--prefix', 'ios-arm64=.local/prefix/video-owned/ios-arm64',
             '--prefix', 'ios-simulator-arm64=.local/prefix/video-owned/ios-simulator-arm64',
             '--output', '.local/packages/KirinoPlayer', '--build-root', '.local/build/package'],
        ]
        if app:
            expected.append(['scripts/apple_consumer.py', 'build', '--destination', 'macos-arm64',
                '--package', '.local/packages/KirinoPlayer', '--build-root', '.local/build/package-consumer'])
        self.assertEqual(commands, expected)
        for directory in ('.local/debug-capture/KirinoCapture.app', '.local/build/package-consumer',
                          '.local/prefix/ios-simulator-arm64'):
            self.assertTrue((self.root / directory / 'old').is_file())

    def test_valid_prefixes_reused_before_package_cleanup(self):
        result, commands = self.run_build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[:4], VERIFY_COMMANDS)
        self.assert_build_commands(commands[4:])
        for destination in DESTINATIONS:
            self.assertTrue((self.root / prefix_path(destination) / 'old').is_file())

    def test_package_entrypoint_does_not_build_an_app(self):
        result, commands = self.run_build(script='build_package.sh')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[:4], VERIFY_COMMANDS)
        self.assert_build_commands(commands[4:], app=False)

    def test_intel_app_uses_its_own_build_cache(self):
        result, commands = self.run_build(arguments=['macos-x86_64'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[:4], VERIFY_COMMANDS)
        self.assert_build_commands(commands[4:-1], app=False)
        self.assertEqual(commands[-1], ['scripts/apple_consumer.py', 'build', '--destination',
            'macos-x86_64', '--package', '.local/packages/KirinoPlayer',
            '--build-root', '.local/build/package-consumer/macos-x86_64'])

    def test_invalid_destination_leaves_all_outputs_untouched(self):
        result, commands = self.run_build(arguments=['ios-arm64'])
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(commands, [])
        self.assertTrue((self.root / '.local/packages/KirinoPlayer/old').is_file())

    def test_stale_or_missing_prefix_rebuilt_before_package_cleanup(self):
        for destination in DESTINATIONS:
            for error in ('stale', 'missing'):
                with self.subTest(destination=destination, error=error):
                    if (self.root / 'commands').exists():
                        (self.root / 'commands').unlink()
                    for directory in ('.local/packages/KirinoPlayer', '.local/build/package'):
                        target = self.root / directory
                        target.mkdir(parents=True, exist_ok=True)
                        (target / 'old').touch()
                    result, commands = self.run_build(PREFIX_ERROR=error, PREFIX_DESTINATION=destination)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    before = VERIFY_COMMANDS.copy()
                    before.insert(DESTINATIONS.index(destination) + 1, ['scripts/dependencies.py', 'build',
                        '--destination', destination,
                        '--prefix', prefix_path(destination), '--verify',
                        *(['--app-extension'] if destination.startswith('macos-') else [])])
                    self.assertEqual(commands[:5], before)
                    self.assert_build_commands(commands[5:])

    def test_prefix_without_debug_symbols_is_rebuilt(self):
        (self.root / prefix_path('ios-arm64') / 'manifest.json').write_text('{"identity": {}}')
        result, commands = self.run_build(script='build_package.sh')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('dependency prefix with dSYMs required', result.stderr)
        expected = VERIFY_COMMANDS.copy()
        expected.insert(3, ['scripts/dependencies.py', 'build', '--destination', 'ios-arm64',
                            '--prefix', prefix_path('ios-arm64'), '--verify'])
        self.assertEqual(commands[:5], expected)
        self.assert_build_commands(commands[5:], app=False)

    def test_dependency_failure_preserves_existing_package(self):
        result, commands = self.run_build(PREFIX_ERROR='stale', PREFIX_DESTINATION='ios-simulator-arm64', DEPS_FAIL='1')
        self.assertEqual(result.returncode, 3, result.stderr)
        self.assertEqual(commands, VERIFY_COMMANDS + [
            ['scripts/dependencies.py', 'build', '--destination', 'ios-simulator-arm64',
             '--prefix', '.local/prefix/video-owned/ios-simulator-arm64', '--verify']])
        self.assertTrue((self.root / '.local/packages/KirinoPlayer/old').is_file())
        self.assertTrue((self.root / '.local/build/package/old').is_file())

    def test_unexpected_verifier_error_preserves_all_outputs(self):
        result, commands = self.run_build(PREFIX_ERROR='unexpected', PREFIX_DESTINATION='ios-arm64')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('unexpected verifier failure', result.stderr)
        self.assertEqual(commands, VERIFY_COMMANDS[:3])
        for directory in ('.local/packages/KirinoPlayer', '.local/build/package',
                          '.local/prefix/package-media-extension/macos-arm64'):
            self.assertTrue((self.root / directory / 'old').is_file())

    def test_stale_prefix_outside_checkout_is_not_replaced(self):
        outside = tempfile.TemporaryDirectory()
        self.addCleanup(outside.cleanup)
        shared = self.root / '.local/prefix/package-media-extension'
        shutil.move(shared, Path(outside.name) / 'video-owned')
        shared.symlink_to(Path(outside.name) / 'video-owned')
        result, commands = self.run_build(PREFIX_ERROR='stale', PREFIX_DESTINATION='macos-arm64')
        self.assertEqual(result.returncode, 11, result.stderr)
        self.assertIn('refusing to replace', result.stderr)
        self.assertEqual(commands, [['verify', 'macos-arm64']])
        self.assertTrue((Path(outside.name) / 'video-owned/macos-arm64/old').is_file())
        self.assertTrue((self.root / '.local/packages/KirinoPlayer/old').is_file())


if __name__ == '__main__':
    unittest.main()
