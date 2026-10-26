import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class RunIOSAppTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='kirino ios ')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / 'scripts').mkdir()
        self.script = self.root / 'scripts/run_ios_app.sh'
        source = ROOT / 'scripts/run_ios_app.sh'
        if source.exists():
            shutil.copy2(source, self.script)
        self.trace = self.root / 'trace.jsonl'
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        fake = f'''#!{shutil.which('python3')}
import json, os, sys
from pathlib import Path
with open(os.environ['TRACE'], 'a') as stream:
    stream.write(json.dumps([Path(sys.argv[0]).name, *sys.argv[1:]]) + '\\n')
if os.environ.get('FAIL_INSTALL') and 'install' in sys.argv:
    sys.exit(9)
'''
        for name in ('python3', 'xcrun', 'open'):
            path = self.bin / name
            path.write_text(fake)
            path.chmod(0o755)
        package = self.root / 'scripts/build_package.sh'
        package.write_text('#!/bin/sh\nexec python3 package-generation\n')
        package.chmod(0o755)
        self.env = dict(os.environ, PATH=f'{self.bin}:/usr/bin:/bin', TRACE=str(self.trace))
        self.env.pop('KIRINO_IOS_DEVICE', None)
        self.env.pop('KIRINO_DEVELOPMENT_TEAM', None)

    def run_script(self, *arguments):
        result = subprocess.run(['/bin/sh', str(self.script), *arguments], cwd='/tmp',
                                env=self.env, capture_output=True, text=True)
        commands = [json.loads(line) for line in self.trace.read_text().splitlines()] if self.trace.exists() else []
        return result, commands

    def test_device_build_install_and_normal_launch(self):
        result, commands = self.run_script('--device', 'phone-id', '--development-team', 'TEAM')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[0], ['python3', 'package-generation'])
        build = commands[1]
        self.assertIn('ios-arm64', build)
        self.assertEqual(build[-2:], ['--development-team', 'TEAM'])
        self.assertEqual(commands[2][1:7], ['devicectl', 'device', 'install', 'app', '--device', 'phone-id'])
        self.assertEqual(commands[3], ['xcrun', 'devicectl', 'device', 'process', 'launch',
                                     '--device', 'phone-id', '--terminate-existing',
                                     'io.github.ci7lus.libkirino.test'])

    def test_simulator_boot_install_launch_with_existing_package(self):
        self.env.update(KIRINO_IOS_DEVICE='env-phone', KIRINO_DEVELOPMENT_TEAM='ENVTEAM')
        result, commands = self.run_script('--simulator', 'sim-id', '--skip-package')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('ios-simulator-arm64', commands[0])
        self.assertEqual(commands[1], ['xcrun', 'simctl', 'bootstatus', 'sim-id', '-b'])
        self.assertEqual(commands[-1], ['xcrun', 'simctl', 'launch', '--terminate-running-process',
                                      'sim-id', 'io.github.ci7lus.libkirino.test'])

    def test_device_and_team_from_environment(self):
        self.env.update(KIRINO_IOS_DEVICE='env-phone', KIRINO_DEVELOPMENT_TEAM='ENVTEAM')
        result, commands = self.run_script('--skip-package')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[0][-2:], ['--development-team', 'ENVTEAM'])
        self.assertEqual(commands[-1][6], 'env-phone')

    def test_arguments_override_environment(self):
        self.env.update(KIRINO_IOS_DEVICE='env-phone', KIRINO_DEVELOPMENT_TEAM='ENVTEAM')
        result, commands = self.run_script('--device', 'argument-phone',
                                           '--development-team', 'ARGTEAM', '--skip-package')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(commands[0][-2:], ['--development-team', 'ARGTEAM'])
        self.assertEqual(commands[-1][6], 'argument-phone')

    def test_invalid_selection_does_not_build(self):
        for arguments in ((), ('--device', 'phone'), ('--device', 'phone', '--simulator', 'sim'),
                          ('--simulator',), ('--unknown',)):
            with self.subTest(arguments=arguments):
                result, commands = self.run_script(*arguments)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(commands, [])

    def test_install_failure_does_not_launch(self):
        self.env['FAIL_INSTALL'] = '1'
        result, commands = self.run_script('--device', 'phone', '--development-team', 'TEAM')
        self.assertEqual(result.returncode, 9, result.stderr)
        self.assertFalse(any('launch' in command for command in commands))


if __name__ == '__main__':
    unittest.main()
