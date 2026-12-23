# SPDX-License-Identifier: MPL-2.0
from pathlib import Path
import argparse
import hashlib
import json
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))


class SourceArchiveTests(unittest.TestCase):
    def source_tree(self, root):
        (root / 'dependencies').mkdir()
        (root / 'cache').mkdir()
        (root / 'SDKVersion.json').write_text('{"version": "0.1.0", "build": 1}\n')
        (root / 'value.cpp').write_text('int value() { return 42; }\n')
        upstream = root / 'cache/ffmpeg-test.tar.xz'
        upstream.write_bytes(b'pinned upstream archive')
        lock = {'dependencies': {'ffmpeg': {'version': 'test', 'revision': 'b' * 40,
                'url': 'https://example.org/ffmpeg-test.tar.xz', 'license': 'LGPL-2.1-or-later',
                'sha256': hashlib.sha256(upstream.read_bytes()).hexdigest(), 'patches': []}}}
        (root / 'dependencies/lock.json').write_text(json.dumps(lock))
        files = {name: {'sha256': hashlib.sha256((root / name).read_bytes()).hexdigest(), 'mode': 0o644}
                 for name in ['value.cpp', 'dependencies/lock.json', 'SDKVersion.json']}
        (root / 'SOURCE-MANIFEST.json').write_text(json.dumps({
            'schema': 1, 'revision': 'a' * 40, 'dirty': False, 'files': files}))

    def test_archive_is_complete_deterministic_and_works_without_git(self):
        import source_archive
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            (root / '.superpowers').mkdir()
            (root / '.superpowers/private').write_text('not a source input')
            (root / 'source-link').symlink_to('value.cpp')
            (root / 'value.cpp').chmod(0o755)
            manifest = json.loads((root / 'SOURCE-MANIFEST.json').read_text())
            manifest['files']['source-link'] = {'symlink': 'value.cpp', 'mode': 0o777}
            manifest['files']['value.cpp']['mode'] = 0o755
            (root / 'SOURCE-MANIFEST.json').write_text(json.dumps(manifest))
            snapshot = source_archive.snapshot(root)
            first, second = root / 'one.tar.xz', root / 'two.tar.xz'
            source_archive.write_archive(root, root / 'cache', first, snapshot)
            source_archive.write_archive(root, root / 'cache', second, snapshot)
            self.assertEqual(first.read_bytes(), second.read_bytes())
            with tarfile.open(first) as archive:
                names = archive.getnames()
                self.assertNotIn('libkirino-source/.superpowers/private', names)
                self.assertEqual(archive.extractfile('libkirino-source/value.cpp').read(), (root / 'value.cpp').read_bytes())
                self.assertEqual(archive.extractfile('libkirino-source/upstream/ffmpeg-test.tar.xz').read(), b'pinned upstream archive')
                manifest = json.load(archive.extractfile('libkirino-source/SOURCE-MANIFEST.json'))
                self.assertEqual(manifest['revision'], 'a' * 40)
                self.assertEqual(manifest['files'], snapshot['files'])
                archive.extractall(root / 'extracted', filter='data')
            extracted = root / 'extracted/libkirino-source'
            self.assertEqual((extracted / 'source-link').readlink(), Path('value.cpp'))
            self.assertEqual((extracted / 'value.cpp').stat().st_mode & 0o777, 0o755)
            recovered = source_archive.snapshot(extracted)
            self.assertFalse(recovered['dirty'])
            self.assertEqual(recovered['files'], snapshot['files'])
            (extracted / 'value.cpp').write_text('int value() { return 43; }\n')
            self.assertTrue(source_archive.snapshot(extracted)['dirty'])

    def test_source_changes_during_build_and_corrupt_upstream_are_rejected(self):
        import source_archive
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            snapshot = source_archive.snapshot(root)
            original = (root / 'value.cpp').read_bytes()
            (root / 'value.cpp').write_text('changed during build')
            with self.assertRaisesRegex(ValueError, 'source changed'):
                source_archive.write_archive(root, root / 'cache', root / 'output.tar.xz', snapshot)
            (root / 'value.cpp').write_bytes(original)
            (root / 'cache/ffmpeg-test.tar.xz').write_bytes(b'tampered')
            with self.assertRaisesRegex(ValueError, 'checksum'):
                source_archive.write_archive(root, root / 'cache', root / 'output.tar.xz', snapshot)

    def test_exported_manifest_cannot_include_private_or_external_files(self):
        import source_archive
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            path = root / 'SOURCE-MANIFEST.json'
            manifest = json.loads(path.read_text())
            for name in ['../outside', '/etc/passwd', '.local/private', '.superpowers/private', '.git/config']:
                manifest['files'] = {name: {'sha256': '0' * 64, 'mode': 0o644}}
                path.write_text(json.dumps(manifest))
                with self.assertRaisesRegex(ValueError, 'source path'):
                    source_archive.snapshot(root)

    def test_bundled_dependency_cache_is_verified_without_network(self):
        import dependencies
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            (root / 'upstream').mkdir()
            archive = root / 'cache/ffmpeg-test.tar.xz'
            archive.rename(root / 'upstream' / archive.name)
            dependency = json.loads((root / 'dependencies/lock.json').read_text())['dependencies']['ffmpeg']
            with patch.object(dependencies, 'ROOT', root), patch.object(
                    dependencies.urllib.request, 'urlopen', side_effect=AssertionError('network not allowed')):
                cached = dependencies.ensure_archive('ffmpeg', dependency)
                self.assertEqual(cached.read_bytes(), b'pinned upstream archive')
                cached.unlink()
                (root / 'upstream/ffmpeg-test.tar.xz').write_bytes(b'tampered')
                with self.assertRaisesRegex(ValueError, 'checksum'):
                    dependencies.ensure_archive('ffmpeg', dependency)
                self.assertFalse(cached.exists())

    def test_package_rejects_build_inputs_missing_from_source_inventory(self):
        import apple_consumer
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            (root / 'core').mkdir()
            (root / 'core/new.cpp').write_text('int omitted() { return 1; }\n')
            prefix = root / 'prefix'
            prefix.mkdir()
            lock = json.loads((root / 'dependencies/lock.json').read_text())
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'macos-arm64', 'application_extension_safe': True,
                             'debug_symbols': True, 'lock': lock}, 'files': []}))
            args = argparse.Namespace(prefix=[f'macos-arm64={prefix}'], output=root / 'package',
                                      build_root=root / 'build', jobs=1)
            with patch.object(apple_package, 'ROOT', root), patch.object(apple_consumer, 'ROOT', root):
                with self.assertRaisesRegex(ValueError, 'core/new.cpp'):
                    apple_package.generate(args)
            self.assertFalse(args.output.exists())
            self.assertFalse(args.build_root.exists())

    def test_symlinks_cannot_escape_or_reference_unlisted_sources(self):
        import source_archive
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            path = root / 'SOURCE-MANIFEST.json'
            manifest = json.loads(path.read_text())
            manifest['files']['source-link'] = {'symlink': '../outside', 'mode': 0o777}
            path.write_text(json.dumps(manifest))
            (root / 'source-link').symlink_to('../outside')
            with self.assertRaisesRegex(ValueError, 'source path'):
                source_archive.snapshot(root)
            (root / 'source-link').unlink()
            (root / 'source-link').symlink_to('unlisted')
            with self.assertRaisesRegex(ValueError, 'unlisted source path'):
                source_archive.snapshot(root)

    def test_private_target_behind_ancestor_symlink_is_rejected(self):
        import source_archive
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            private = root / '.local/private'
            private.mkdir(parents=True)
            (private / 'value.cpp').write_text('private dummy input')
            (root / 'core').symlink_to('.local/private', target_is_directory=True)
            manifest = json.loads((root / 'SOURCE-MANIFEST.json').read_text())
            manifest['files']['core/value.cpp'] = {'sha256': '0' * 64, 'mode': 0o644}
            (root / 'SOURCE-MANIFEST.json').write_text(json.dumps(manifest))
            with self.assertRaisesRegex(ValueError, 'source path'):
                source_archive.snapshot(root)

    def test_uninventoried_file_and_directory_symlinks_are_rejected(self):
        import apple_consumer
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            prefix = root / 'prefix'
            prefix.mkdir()
            lock = json.loads((root / 'dependencies/lock.json').read_text())
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'macos-arm64', 'application_extension_safe': True,
                             'debug_symbols': True, 'lock': lock}, 'files': []}))
            args = argparse.Namespace(prefix=[f'macos-arm64={prefix}'], output=root / 'package',
                                      build_root=root / 'build', jobs=1)
            for name, target in [('apple/Sources/KirinoAppleBridge/extra.mm', root / 'value.cpp'),
                                 ('apple/Sources/KirinoPlayer/extra', root / 'dependencies')]:
                link = root / name
                link.parent.mkdir(parents=True, exist_ok=True)
                link.symlink_to(target, target_is_directory=target.is_dir())
                with self.subTest(name=name), patch.object(apple_package, 'ROOT', root), patch.object(apple_consumer, 'ROOT', root):
                    with self.assertRaisesRegex(ValueError, name):
                        apple_package.generate(args)
                link.unlink()

    def test_packaging_retrieves_sources_before_reusing_native_prefix(self):
        import apple_consumer
        import apple_package
        import dependencies
        class BuildReached(Exception):
            pass
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.source_tree(root)
            (root / 'scripts').mkdir()
            manifest = json.loads((root / 'SOURCE-MANIFEST.json').read_text())
            readme = root / 'packaging/local-package.md'
            readme.parent.mkdir()
            readme.write_text('# KirinoPlayer\n')
            manifest['files']['packaging/local-package.md'] = {
                'sha256': hashlib.sha256(readme.read_bytes()).hexdigest(), 'mode': 0o644}
            for name in ['packaging/REBUILD.md', 'CMakeLists.txt', 'examples/apple-player/package-extension.yml',
                         'examples/apple-player/PackageFormatReader.m',
                         'examples/apple-player/format-reader.yml', 'examples/apple-player/transport-preview.yml',
                         'extensions/transport-preview/PreviewViewController.swift',
                         'extensions/transport-preview/transport-preview.entitlements', 'scripts/build_package.sh']:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('build input\n')
                manifest['files'][name] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(), 'mode': 0o644}
            for name in ['apple_package.py', 'apple_consumer.py', 'dependencies.py', 'source_archive.py',
                         'sdk_inventory.py', 'sdk_sbom.py', 'verify_arib_gaiji_table.py']:
                path = root / 'scripts' / name
                path.write_text('source input\n')
                manifest['files']['scripts/' + name] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(), 'mode': 0o644}
            (root / 'SOURCE-MANIFEST.json').write_text(json.dumps(manifest))
            (root / 'upstream').mkdir()
            (root / 'cache/ffmpeg-test.tar.xz').rename(root / 'upstream/ffmpeg-test.tar.xz')
            prefix = root / 'prefix'
            prefix.mkdir()
            lock = json.loads((root / 'dependencies/lock.json').read_text())
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'macos-arm64', 'application_extension_safe': True,
                             'debug_symbols': True, 'lock': lock}, 'files': []}))
            (root / 'value.cpp').write_text('int value() { return 43; }\n')
            def stop_build(*args, sbom):
                self.assertTrue((root / '.local/cache/ffmpeg-test.tar.xz').is_file(), 'Retrieve corresponding sources before native build')
                source = next(node for node in json.loads(sbom)['@graph']
                              if node.get('name') == 'libkirino build source revision')
                self.assertTrue(source['software_packageVersion'].startswith(manifest['revision'] + '-dirty.'))
                raise BuildReached()
            args = argparse.Namespace(prefix=[f'macos-arm64={prefix}'], output=root / 'package',
                                      build_root=root / 'build', jobs=1)
            with patch.object(apple_package, 'ROOT', root), patch.object(apple_consumer, 'ROOT', root), patch.object(dependencies, 'ROOT', root), patch.object(apple_package, 'build_slice', side_effect=stop_build):
                with self.assertRaises(BuildReached):
                    apple_package.generate(args)
            self.assertEqual((root / '.local/cache/ffmpeg-test.tar.xz').read_bytes(), b'pinned upstream archive')
