#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise package load-closure validation with real Mach-O libraries."""
from pathlib import Path
import argparse
import json
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))


class PackageTests(unittest.TestCase):
    def test_generated_manifest_passes_swift_format(self):
        import apple_package
        for targets in ([], ['KirinoNative_avcodec_63', 'KirinoNative_swresample_7']):
            with self.subTest(targets=targets):
                subprocess.run(['swift-format', 'lint', '--strict', '--configuration',
                                ROOT / '.swift-format', '--assume-filename', 'Package.swift', '-'],
                               input=apple_package.package_manifest(targets), text=True, check=True)

    def test_framework_exports_public_dvr_header(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            framework = Path(folder)
            apple_package.bridge_headers(framework)
            header = framework / 'Headers/dvr.h'
            self.assertIn('kirino_remote_cache_reader_create', header.read_text())
            self.assertIn('kirino_dvr_complete_catch_up', header.read_text())
            self.assertNotIn('"kirino/', header.read_text())

    def test_source_and_generated_packages_copy_shader_resources(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            generated = Path(folder)
            (generated / 'Package.swift').write_text(apple_package.package_manifest([]))
            for root in [ROOT / 'apple', generated]:
                result = subprocess.check_output(
                    ['swift', 'package', '--package-path', root, 'dump-package'], text=True)
                target = next(t for t in json.loads(result)['targets'] if t['name'] == 'KirinoPlayer')
                self.assertEqual(target['resources'], [{'path': 'Output/Shaders', 'rule': {'copy': {}}}])
            shader = ROOT / 'apple/Sources/KirinoPlayer/Output/Shaders/YUVCaption.metal'
            self.assertTrue(shader.is_file())

    def test_consumer_rejects_a_stale_dependency_lock(self):
        import apple_consumer
        with tempfile.TemporaryDirectory() as folder:
            prefix = Path(folder)
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'ios-arm64', 'lock': {}}, 'files': []}))
            with self.assertRaisesRegex(ValueError, 'dependency lock mismatch'):
                apple_consumer.verify_prefix(prefix, 'ios-arm64')

    def test_output_paths_do_not_overwrite_or_nest_the_package(self):
        import apple_package
        (ROOT / '.local/tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / '.local/tmp') as folder:
            root = Path(folder)
            prefix = root / 'prefix'
            prefix.mkdir()
            lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'macos-arm64', 'lock': lock}, 'files': []}))
            output = root / 'package'
            args = argparse.Namespace(prefix=[f'macos-arm64={prefix}'], output=output,
                                      build_root=output / 'build', jobs=1)
            with self.assertRaisesRegex(ValueError, 'must not overlap'):
                apple_package.generate(args)
            self.assertFalse(output.exists())
            output.mkdir()
            marker = output / 'existing-source'
            marker.write_text('keep this source')
            args.build_root = root / 'build'
            with self.assertRaisesRegex(ValueError, 'output already exists'):
                apple_package.generate(args)
            self.assertEqual(marker.read_text(), 'keep this source')
            self.assertFalse(args.build_root.exists())

    def test_playback_consumer_copies_all_probe_sources(self):
        import apple_consumer
        with tempfile.TemporaryDirectory() as folder:
            consumer = Path(folder)
            spec = apple_consumer.copy_playback_probe(consumer, 'sources: [Shared, macOS]')
            expected = {p.name for p in (ROOT / 'examples/playback-probe').glob('*.swift')
                        if p.name != 'Package.swift'}
            self.assertIn('CaptionProbe.swift', expected)
            self.assertEqual({p.name for p in consumer.glob('*.swift')}, expected)
            self.assertEqual(set(json.loads(spec.removeprefix('sources: '))), expected)

    def test_closure_rejects_missing_library(self):
        import apple_package
        (ROOT / '.local/tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / '.local/tmp') as folder:
            root = Path(folder)
            source = root / 'value.c'
            source.write_text('int value(void) { return 1; }\n')
            dependency = root / 'libvalue.dylib'
            subprocess.run(['xcrun', 'clang', '-dynamiclib', source, '-o', dependency,
                            '-Wl,-install_name,@rpath/libvalue.dylib'], check=True)
            source.write_text('extern int value(void); int entry(void) { return value(); }\n')
            entry = root / 'libentry.dylib'
            subprocess.run(['xcrun', 'clang', '-dynamiclib', source, dependency, '-o', entry,
                            '-Wl,-install_name,@rpath/libentry.dylib'], check=True)
            closure = apple_package.runtime_closure(entry, [root])
            self.assertEqual(set(closure), {'libvalue.dylib'})
            dependency.unlink()
            with self.assertRaisesRegex(ValueError, 'missing.*libvalue'):
                apple_package.runtime_closure(entry, [root])

    def test_bridge_headers_are_self_contained(self):
        import apple_package
        (ROOT / '.local/tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / '.local/tmp') as folder:
            root = Path(folder)
            framework = root / 'KirinoAppleBridge.framework'
            apple_package.bridge_headers(framework)
            source = root / 'consumer.m'
            source.write_text('@import KirinoAppleBridge;\nKirinoStatus status = KIRINO_OK;\n')
            subprocess.run(['xcrun', 'clang', '-fsyntax-only', '-fmodules',
                            f'-fmodules-cache-path={root / "cache"}', '-F', root, source], check=True)
            self.assertFalse(any(p.is_symlink() for p in framework.rglob('*')))


if __name__ == '__main__':
    unittest.main()
