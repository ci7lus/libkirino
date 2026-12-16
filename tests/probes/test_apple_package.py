#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise package load-closure validation with real Mach-O libraries."""
from pathlib import Path
import argparse
import itertools
import json
import os
import plistlib
import shutil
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

    def test_reader_is_a_separate_product_and_shares_only_its_runtime_dependencies(self):
        import apple_package
        native = {apple_package.framework_name(name): name for name in
                  ('libavcodec.63.dylib', 'libavutil.61.dylib', 'libavfilter.12.dylib',
                   'libaribtlv.0.dylib', 'libswresample.7.dylib')}
        targets = ['KirinoAppleBridge', 'KirinoMediaReader', *native]
        urls = {name: (f'https://example.org/{name}.xcframework.zip', 'd' * 64) for name in targets}
        with tempfile.TemporaryDirectory() as tmp:
            for remote in [None, urls]:
                manifest = apple_package.package_manifest(native, include_reader=True,
                                                          remote_artifacts=remote)
                (Path(tmp) / 'Package.swift').write_text(manifest)
                result = json.loads(subprocess.check_output(
                    ['swift', 'package', '--package-path', tmp, 'dump-package']))
                products = {entry['name']: entry['targets'] for entry in result['products']}
                self.assertEqual(products['KirinoPlayer'], ['KirinoPlayer'])
                self.assertEqual(products['KirinoMediaReader'],
                                 ['KirinoMediaReader', *sorted(set(native) - {'KirinoNative_avfilter_12'})])
                player = next(t for t in result['targets'] if t['name'] == 'KirinoPlayer')
                self.assertNotIn('KirinoMediaReader', json.dumps(player))
                self.assertEqual(sorted(t['name'] for t in result['targets'] if t['type'] == 'binary'),
                                 sorted(targets))

    def test_app_selects_reader_and_preview_types_for_every_extension_subset(self):
        import apple_consumer
        mmt = 'io.github.ci7lus.libkirino.mmt-tlv'
        link = 'io.github.ci7lus.libkirino.test.recording'
        ts = 'public.mpeg-2-transport-stream'
        avchd = 'public.avchd-mpeg-2-transport-stream'
        for count in range(1, 5):
            for names in itertools.combinations(('ts', 'm2ts', 'mts', 'mmts'), count):
                with self.subTest(names=names), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    reader = root / 'FormatReader-Info.plist'
                    preview = root / 'TransportPreview-Info.plist'
                    reader.write_bytes(plistlib.dumps({
                        'EXAppExtensionAttributes': {},
                        'UTExportedTypeDeclarations': [{'UTTypeIdentifier': t} for t in (mmt, link)],
                    }))
                    transport = set(names) - {'mmts'}
                    types = set()
                    if 'ts' in names:
                        types.add(ts)
                    if transport & {'m2ts', 'mts'}:
                        types.add(avchd)
                    if transport:
                        preview.write_bytes(plistlib.dumps({'NSExtension': {'NSExtensionAttributes': {}}}))
                    apple_consumer.select_reader_extensions(root, set(names))
                    info = plistlib.loads(reader.read_bytes())
                    attrs = info['EXAppExtensionAttributes']
                    exported = ({link} if transport else set()) | ({mmt} if 'mmts' in names else set())
                    self.assertEqual(attrs['MTUTTypeArray'], sorted(types | exported))
                    self.assertEqual(attrs['MTFileNameExtensionArray'],
                                     sorted(set(names) | ({'kirinoql'} if transport else set())))
                    self.assertEqual({t['UTTypeIdentifier'] for t in info['UTExportedTypeDeclarations']}, exported)
                    if transport:
                        info = plistlib.loads(preview.read_bytes())
                        self.assertEqual(info['KirinoTransportExtensions'], sorted(transport))
                        attrs = info['NSExtension']['NSExtensionAttributes']
                        self.assertEqual(attrs['QLSupportedContentTypes'], sorted(types))
                    else:
                        self.assertFalse(preview.exists())

    def test_reader_archive_allows_ffmpeg_references_but_rejects_definitions(self):
        import apple_package
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source, obj, archive = root / 'reader.c', root / 'reader.o', root / 'reader.a'

            def build(body):
                source.write_text(body)
                subprocess.run(['xcrun', 'clang', '-c', source, '-o', obj], check=True)
                subprocess.run(['xcrun', 'libtool', '-static', '-o', archive, obj], check=True)

            reader = 'int av_version_info(void); int KirinoCreateMediaReader(void) { return av_version_info(); }'
            build(reader)
            apple_package.validate_reader_archive(archive)
            build(reader + 'int av_version_info(void) { return 1; }')
            with self.assertRaisesRegex(ValueError, 'embedded FFmpeg definition.*_av_version_info'):
                apple_package.validate_reader_archive(archive)
            build('int missing_factory(void) { return 1; }')
            with self.assertRaisesRegex(ValueError, 'unexpected format reader exports'):
                apple_package.validate_reader_archive(archive)

    def test_consumer_resigns_framework_after_headers_are_stripped(self):
        import apple_consumer
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / 'value.c'
            source.write_text('int value(void) { return 1; }\n')
            library = root / 'libvalue.dylib'
            subprocess.run(['xcrun', 'clang', '-dynamiclib', '-target', 'arm64-apple-macos15.4',
                            source, '-o', library, '-Wl,-headerpad_max_install_names',
                            '-Wl,-install_name,@rpath/libvalue.dylib'], check=True)
            app = root / 'Consumer.app'
            frameworks = app / 'Contents/Frameworks'
            frameworks.mkdir(parents=True)
            framework = apple_package.native_frameworks(
                {'libvalue.dylib': library}, 'macos-arm64', frameworks,
                root / 'package.log', apple_package.read_sdk_version(ROOT))['libvalue.dylib']
            headers = framework / 'Versions/A/Headers'
            headers.mkdir()
            (headers / 'value.h').write_text('int value(void);\n')
            (framework / 'Headers').symlink_to('Versions/Current/Headers')
            subprocess.run(['codesign', '--force', '--sign', '-', framework], check=True)
            shutil.rmtree(headers)
            (framework / 'Headers').unlink()
            unsigned = subprocess.run(['codesign', '--verify', '--strict', framework],
                                      capture_output=True)
            self.assertNotEqual(unsigned.returncode, 0)
            executable = app / 'Contents/MacOS/Consumer'
            executable.parent.mkdir()
            source.write_text('int main(void) { return 0; }\n')
            subprocess.run(['xcrun', 'clang', source, '-o', executable], check=True)
            (app / 'Contents/Info.plist').write_bytes(plistlib.dumps({
                'CFBundleExecutable': 'Consumer', 'CFBundleIdentifier': 'io.github.ci7lus.libkirino.test.signature',
                'CFBundlePackageType': 'APPL'}))
            apple_consumer.sign_app(app, frameworks, '-')
            subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True)

    def test_native_framework_chain_survives_relocation_and_replacement(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            original = root / 'original'
            original.mkdir()
            leaf = original / 'libleaf.1.dylib'
            entry = original / 'libentry.dylib'
            source = original / 'value.c'
            source.write_text('int value(void) { return 41; }\n')
            subprocess.run(['xcrun', 'clang', '-dynamiclib', '-target', 'arm64-apple-macos15.4',
                            source, '-o', leaf, '-Wl,-headerpad_max_install_names',
                            '-Wl,-install_name,@rpath/libleaf.1.dylib'], check=True)
            source.write_text('extern int value(void); int entry(void) { return value()+1; }\n')
            subprocess.run(['xcrun', 'clang', '-dynamiclib', '-target', 'arm64-apple-macos15.4',
                            source, leaf, '-o', entry, '-Wl,-headerpad_max_install_names',
                            '-Wl,-install_name,@rpath/libentry.dylib'], check=True)
            frameworks = root / 'Frameworks'
            frameworks.mkdir()
            packaged = apple_package.native_frameworks(
                {'libentry.dylib': entry, 'libleaf.1.dylib': leaf},
                'macos-arm64', frameworks, root / 'package.log', apple_package.read_sdk_version(ROOT))
            expected = {
                'libentry.dylib': 'KirinoNative_entry',
                'libleaf.1.dylib': 'KirinoNative_leaf_1',
            }
            for original_name, name in expected.items():
                framework = packaged[original_name]
                self.assertEqual(framework.name, name + '.framework')
                info = plistlib.loads((framework / 'Resources/Info.plist').read_bytes())
                self.assertEqual(info['CFBundleExecutable'], name)
                self.assertTrue((framework / name).is_symlink())
                subprocess.run(['codesign', '--verify', '--strict', framework], check=True)
            entry_binary = packaged['libentry.dylib'] / 'KirinoNative_entry'
            self.assertIn('@rpath/KirinoNative_leaf_1.framework/Versions/A/KirinoNative_leaf_1',
                          apple_package.linked(entry_binary))
            source.write_text('#include <stdio.h>\nextern int entry(void); int main(void) { printf("%d\\n", entry()); }\n')
            consumer = root / 'consumer'
            subprocess.run(['xcrun', 'clang', '-target', 'arm64-apple-macos15.4', source,
                            entry_binary, '-F', frameworks, '-o', consumer,
                            '-Wl,-rpath,@executable_path/Frameworks'], check=True)
            moved = root / 'relocated'
            moved.mkdir()
            shutil.move(frameworks, moved / 'Frameworks')
            shutil.move(consumer, moved / 'consumer')
            shutil.rmtree(original)
            environment = {key: value for key, value in os.environ.items() if not key.startswith('DYLD_')}
            self.assertEqual(subprocess.check_output([moved / 'consumer'], env=environment), b'42\n')
            replacement = root / 'replacement.c'
            replacement.write_text('int value(void) { return 99; }\n')
            binary = moved / 'Frameworks/KirinoNative_leaf_1.framework/Versions/A/KirinoNative_leaf_1'
            subprocess.run(['xcrun', 'clang', '-dynamiclib', '-target', 'arm64-apple-macos15.4',
                            replacement, '-o', binary,
                            '-Wl,-install_name,@rpath/KirinoNative_leaf_1.framework/Versions/A/KirinoNative_leaf_1'], check=True)
            subprocess.run(['codesign', '--force', '--sign', '-', binary.parents[2]], check=True)
            self.assertEqual(subprocess.check_output([moved / 'consumer'], env=environment), b'100\n')

    def test_ios_native_framework_has_flat_signed_xcframework_slice(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / 'value.c'
            source.write_text('int value(void) { return 1; }\n')
            library = root / 'libvalue.dylib'
            subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-dynamiclib',
                            '-target', 'arm64-apple-ios18.4', source, '-o', library,
                            '-Wl,-headerpad_max_install_names', '-Wl,-install_name,@rpath/libvalue.dylib'], check=True)
            version = apple_package.SDKVersion('0.2.4', 7)
            packaged = apple_package.native_frameworks(
                {'libvalue.dylib': library}, 'ios-arm64', root, root / 'package.log', version)
            framework = packaged['libvalue.dylib']
            info = plistlib.loads((framework / 'Info.plist').read_bytes())
            self.assertEqual(info['CFBundleExecutable'], 'KirinoNative_value')
            self.assertEqual(info['CFBundleShortVersionString'], '0.2.4')
            self.assertEqual(info['CFBundleVersion'], '7')
            self.assertFalse((framework / 'Versions').exists())
            self.assertIn('@rpath/KirinoNative_value.framework/KirinoNative_value',
                          apple_package.linked(framework / 'KirinoNative_value'))
            subprocess.run(['codesign', '--verify', '--strict', framework], check=True)
            output = root / 'Value.xcframework'
            subprocess.run(['xcodebuild', '-create-xcframework', '-framework', framework,
                            '-output', output], check=True, stdout=subprocess.DEVNULL)
            contents = plistlib.loads((output / 'Info.plist').read_bytes())['AvailableLibraries']
            self.assertEqual(contents[0]['LibraryPath'], 'KirinoNative_value.framework')

    def test_native_framework_name_collision_is_rejected(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            with self.assertRaisesRegex(ValueError, 'collision'):
                apple_package.native_frameworks(
                    {'liba-b.dylib': root / 'one', 'liba_b.dylib': root / 'two'},
                    'macos-arm64', root, root / 'log', apple_package.read_sdk_version(ROOT))

    def test_framework_exports_public_dvr_header(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            framework = Path(folder)
            apple_package.bridge_headers(framework)
            header = framework / 'Headers/dvr.h'
            self.assertIn('kirino_remote_cache_reader_create', header.read_text())
            self.assertIn('kirino_dvr_complete_catch_up', header.read_text())
            self.assertNotIn('"kirino/', header.read_text())

    def test_source_and_generated_packages_copy_runtime_resources(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            generated = Path(folder)
            (generated / 'Package.swift').write_text(apple_package.package_manifest([]))
            for root in [ROOT / 'apple', generated]:
                result = subprocess.check_output(
                    ['swift', 'package', '--package-path', root, 'dump-package'], text=True)
                target = next(t for t in json.loads(result)['targets'] if t['name'] == 'KirinoPlayer')
                self.assertEqual(target['resources'], [
                    {'path': 'Output/Shaders', 'rule': {'copy': {}}},
                    {'path': 'PrivacyInfo.xcprivacy', 'rule': {'copy': {}}},
                ])
            shader = ROOT / 'apple/Sources/KirinoPlayer/Output/Shaders/YUVCaption.metal'
            self.assertTrue(shader.is_file())

    def test_native_file_metadata_api_includes_privacy_manifest(self):
        import apple_package
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / 'metadata.c'
            source.write_text('#include <sys/stat.h>\nint size(int fd) { struct stat s; return fstat(fd, &s) ? -1 : (int)s.st_size; }\n')
            library = root / 'libmetadata.dylib'
            subprocess.run(['xcrun', 'clang', '-dynamiclib', '-target', 'arm64-apple-macos15.4',
                            source, '-o', library, '-Wl,-headerpad_max_install_names',
                            '-Wl,-install_name,@rpath/libmetadata.dylib'], check=True)
            packaged = apple_package.native_frameworks(
                {'libmetadata.dylib': library}, 'macos-arm64', root, root / 'package.log',
                apple_package.read_sdk_version(ROOT))
            manifest = packaged['libmetadata.dylib'] / 'Resources/PrivacyInfo.xcprivacy'
            self.assertTrue(manifest.is_file(), 'Metadata APIs need a manifest in their framework bundle')
            contents = plistlib.loads(manifest.read_bytes())
            self.assertFalse(contents['NSPrivacyTracking'])
            self.assertEqual(contents['NSPrivacyCollectedDataTypes'], [])
            self.assertEqual(contents['NSPrivacyAccessedAPITypes'], [{
                'NSPrivacyAccessedAPIType': 'NSPrivacyAccessedAPICategoryFileTimestamp',
                'NSPrivacyAccessedAPITypeReasons': ['C617.1', '3B52.1'],
            }])
            subprocess.run(['codesign', '--verify', '--strict', packaged['libmetadata.dylib']], check=True)

    def test_output_paths_do_not_overwrite_or_nest_the_package(self):
        import apple_package
        (ROOT / '.local/tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / '.local/tmp') as folder:
            root = Path(folder)
            prefix = root / 'prefix'
            prefix.mkdir()
            lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
            (prefix / 'manifest.json').write_text(json.dumps({
                'identity': {'destination': 'macos-arm64', 'application_extension_safe': True, 'lock': lock}, 'files': []}))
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
            source.write_text(
                '@import KirinoAppleBridge;\n'
                'KirinoStatus status = KIRINO_OK;\n'
                'KirinoMMTApplicationPageView page;\n'
                'KirinoMMTApplicationResourceReceipt resource;\n'
                'KirinoMMTApplicationWake wake;\n')
            subprocess.run(['xcrun', 'clang', '-fsyntax-only', '-fmodules',
                            f'-fmodules-cache-path={root / "cache"}', '-F', root, source], check=True)
            self.assertFalse(any(p.is_symlink() for p in framework.rglob('*')))


if __name__ == '__main__':
    unittest.main()
