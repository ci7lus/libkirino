# SPDX-License-Identifier: MPL-2.0
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]

class PlaybackBuildIdentityTests(unittest.TestCase):
    def load(self):
        spec = importlib.util.spec_from_file_location('playback_build_identity', ROOT / 'scripts/playback_build_identity.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def test_identity_changes_with_actual_inputs(self):
        module = self.load()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample, library = root / 'sample', root / 'library'
            sample.mkdir(); (library / 'Sources').mkdir(parents=True)
            (sample / 'Player.swift').write_text('sample')
            (library / 'Sources/Player.swift').write_text('library')
            native, dependency = root / 'native.dylib', root / 'manifest.json'
            native.write_bytes(b'native'); dependency.write_text('{"secret":"PRIVATE_SENTINEL"}')
            subprocess.run(['git', 'init', '-q', root], check=True)
            def identity(configuration='Debug'):
                return module.generate(root, sample, library, [native], dependency, configuration)
            first = identity()
            (sample / 'Player.swift').write_text('sample changed')
            second = identity()
            self.assertNotEqual(first['sample']['inputsSHA256'], second['sample']['inputsSHA256'])
            (library / 'Sources/Player.swift').write_text('editable package changed')
            third = identity()
            self.assertNotEqual(second['library']['inputsSHA256'], third['library']['inputsSHA256'])
            native.write_bytes(b'changed native')
            fourth = identity()
            self.assertNotEqual(third['nativeSHA256'], fourth['nativeSHA256'])
            self.assertNotIn(str(root), json.dumps(fourth))
            self.assertNotIn('PRIVATE_SENTINEL', json.dumps(fourth))
            self.assertIsNone(fourth['sample']['revision'])
            with patch.object(module, 'hash_files', side_effect=AssertionError('Release hashed inputs')):
                self.assertIsNone(identity('Release'))

    def test_copied_sample_and_probe_inputs_are_the_hashed_inputs(self):
        module = self.load()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample, copied, library = [root / name for name in ('sample', 'copied', 'library')]
            for folder in (sample, copied, library):
                folder.mkdir()
            (sample / 'App.swift').write_text('newer source after copy')
            (copied / 'App.swift').write_text('actual compiled probe')
            dependency = root / 'manifest.json'; dependency.write_text('{}')
            value = module.generate(root, sample, library, [], dependency, 'Debug', sample_inputs=copied)
            self.assertEqual(value['sample']['inputsSHA256'], module.hash_files(copied, [copied / 'App.swift']))
            (sample / 'App.swift').write_text('another unrelated later edit')
            self.assertEqual(value['sample']['inputsSHA256'],
                module.generate(root, sample, library, [], dependency, 'Debug', sample_inputs=copied)['sample']['inputsSHA256'])

    def test_reader_extensions_distinguish_inputs_independently_of_order_and_duplicates(self):
        module = self.load()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample, library = root / 'sample', root / 'library'
            sample.mkdir()
            library.mkdir()
            dependency = root / 'manifest.json'
            dependency.write_text('{}')

            def identity(extensions):
                value = module.generate(root, sample, library, [], dependency, 'Debug',
                                        sample_inputs=sample, reader_extensions=extensions)
                return value['sample']['inputsSHA256']

            self.assertEqual(identity(None), module.hash_files(sample, []))
            self.assertEqual(len({identity([name]) for name in ('ts', 'mts', 'm2ts', 'mmts')}), 4)
            self.assertEqual(identity(['mts', 'ts']), identity(['ts', 'mts', 'ts']))
            self.assertNotEqual(identity(['mts', 'ts']), identity(['mts']))

    def test_missing_identity_is_not_inferred(self):
        module = self.load()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(module.source_identity(root, [root]), {'revision': None, 'dirty': None, 'inputsSHA256': module.hash_files(root, [])})

    def test_debug_conditions_and_release_resource_exclusion(self):
        project = (ROOT / 'examples/apple-player/project.yml').read_text()
        self.assertIn('SWIFT_ACTIVE_COMPILATION_CONDITIONS:', project)
        self.assertIn('EXCLUDED_SOURCE_FILE_NAMES:', project)
        self.assertIn('BuildIdentity.json', project)

if __name__ == '__main__':
    unittest.main()
