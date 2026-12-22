#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Inspect Intel build commands and Universal framework artifacts without running them."""
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import apple_consumer
import apple_package
from dependencies import create_debug_symbols


class MacOSIntelBuildTests(unittest.TestCase):
    def test_consumer_signs_intel_preview_dylibs(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            app = root / 'Consumer.app'
            executable = app / 'Contents/MacOS/Consumer'
            executable.parent.mkdir(parents=True)
            frameworks = app / 'Contents/Frameworks'
            frameworks.mkdir()
            source = root / 'value.c'
            source.write_text('int main(void) { return 0; }\n')
            compiler = ['xcrun', 'clang', '-target', 'x86_64-apple-macos15.4']
            subprocess.run([*compiler, source, '-o', executable], check=True)
            subprocess.run([*compiler, '-dynamiclib', source, '-o',
                            executable.parent / '__preview.dylib'], check=True)
            (app / 'Contents/Info.plist').write_bytes(plistlib.dumps({
                'CFBundleExecutable': 'Consumer', 'CFBundlePackageType': 'APPL',
                'CFBundleIdentifier': 'io.github.ci7lus.libkirino.test.intel-signature'}))
            apple_consumer.sign_app(app, frameworks, '-')
            subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True)

    def test_native_intel_build_uses_macos_sdk_and_architecture(self):
        with patch.object(apple_consumer.subprocess, 'check_output', return_value='/SDK\n'), \
                patch.object(apple_consumer, 'run') as run:
            apple_consumer.build_native('macos-x86_64', Path('/prefix'), Path('/build'),
                                        Path('/log'), 2)
        configure = run.call_args_list[0].args[0]
        self.assertIn('-DCMAKE_OSX_ARCHITECTURES=x86_64', configure)
        self.assertIn('-DCMAKE_OSX_SYSROOT=/SDK', configure)
        self.assertNotIn('-DCMAKE_SYSTEM_NAME=iOS', configure)

    def test_macos_frameworks_merge_into_one_xcframework_slice(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / 'value.c'
            source.write_text('int value(void) { return 1; }\n')
            frameworks = []
            for arch in ('arm64', 'x86_64'):
                destination = f'macos-{arch}'
                output = root / destination
                output.mkdir()
                library = output / 'libvalue.dylib'
                compiler = ['xcrun', 'clang', '-target', apple_package.DESTINATIONS[destination][1]]
                # dsymutil reads the DWARF from the object file, so keep it.
                subprocess.run([*compiler, '-g', '-c', source, '-o', output / 'value.o'], check=True)
                subprocess.run([*compiler, '-dynamiclib', output / 'value.o', '-o', library,
                                '-Wl,-headerpad_max_install_names',
                                '-Wl,-install_name,@rpath/libvalue.dylib'], check=True)
                symbols = output / 'dSYMs'
                symbols.mkdir()
                create_debug_symbols(library, symbols / 'libvalue.dylib.dSYM', root / 'log')
                framework = apple_package.native_frameworks(
                    {'libvalue.dylib': library}, destination, output, root / 'log',
                    apple_package.read_sdk_version(ROOT), symbols=symbols)['libvalue.dylib']
                frameworks.append(framework)
            merged = apple_package.merge_macos_frameworks(frameworks, root / 'universal', root / 'log')
            binary = merged / merged.stem
            self.assertEqual(set(subprocess.check_output(['lipo', '-archs', binary], text=True).split()),
                             {'arm64', 'x86_64'})
            self.assertTrue(binary.is_symlink())
            dependencies = apple_consumer.linked(binary)
            self.assertTrue(dependencies)
            self.assertTrue(all(name.startswith(('@rpath/', '/usr/lib/', '/System/Library/'))
                                for name in dependencies), dependencies)
            subprocess.run(['codesign', '--verify', '--strict', merged], check=True)
            artifact = root / 'Value.xcframework'
            subprocess.run(['xcodebuild', '-create-xcframework', '-framework', merged,
                            '-output', artifact], check=True, stdout=subprocess.DEVNULL)
            slices = plistlib.loads((artifact / 'Info.plist').read_bytes())['AvailableLibraries']
            self.assertEqual(len(slices), 1)
            self.assertEqual(slices[0]['SupportedPlatform'], 'macos')
            self.assertEqual(set(slices[0]['SupportedArchitectures']), {'arm64', 'x86_64'})
            self.assertEqual(apple_package.merge_macos_frameworks(
                frameworks[:1], root / 'single', root / 'log'), frameworks[0])
            (frameworks[1] / 'Resources/Info.plist').write_bytes(b'changed metadata')
            with self.assertRaisesRegex(ValueError, 'differ'):
                apple_package.merge_macos_frameworks(frameworks, root / 'mismatch', root / 'log')


if __name__ == '__main__':
    unittest.main()
