#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check pinned BS media dependencies and prefix rejection boundaries."""
import copy
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import apple_consumer
from dependencies import digest


class PrefixValidationTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.root = Path(self.folder.name)
        self.prefix = self.root / 'prefix'
        self.prefix.mkdir()
        self.lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
        for dependency in self.lock['dependencies'].values():
            for item in dependency['patches']:
                target = self.root / item['path']
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes((ROOT / item['path']).read_bytes())
        (self.root / 'dependencies/lock.json').write_text(json.dumps(self.lock))
        artifact = self.prefix / 'media-artifact'
        artifact.write_bytes(b'controlled artifact')
        self.record = {'identity': {'destination': 'macos-arm64', 'lock': copy.deepcopy(self.lock)},
                       'files': [{'path': artifact.name, 'sha256': digest(artifact)}]}
        self.write_manifest()
        self.patcher = patch.object(apple_consumer, 'ROOT', self.root)
        self.patcher.start()
        self.addCleanup(self.patcher.stop)

    def write_manifest(self):
        (self.prefix / 'manifest.json').write_text(json.dumps(self.record))

    def test_matching_prefix_verifies_installed_bytes(self):
        self.assertEqual(apple_consumer.verify_prefix(self.prefix, 'macos-arm64'),
                         digest(self.prefix / 'manifest.json'))

    def test_legacy_ffmpeg_build_prefix_is_rejected(self):
        self.record['ffmpeg_configuration'] = '#define FFMPEG_CONFIGURATION "--prefix=/tmp/build-stage"'
        self.write_manifest()
        with self.assertRaisesRegex(ValueError, 'portable install prefix'):
            apple_consumer.verify_prefix(self.prefix, 'macos-arm64')

    def test_other_destination_is_rejected(self):
        with self.assertRaisesRegex(ValueError, 'destination mismatch'):
            apple_consumer.verify_prefix(self.prefix, 'ios-arm64')

    def test_stale_dependency_revision_is_rejected(self):
        self.record['identity']['lock']['dependencies']['ffmpeg']['revision'] = 'stale'
        self.write_manifest()
        with self.assertRaisesRegex(ValueError, 'lock mismatch'):
            apple_consumer.verify_prefix(self.prefix, 'macos-arm64')

    def test_changed_patch_bytes_are_rejected(self):
        item = self.lock['dependencies']['libaribcaption']['patches'][-1]
        (self.root / item['path']).write_bytes(b'changed patch')
        with self.assertRaisesRegex(ValueError, 'changed dependency patch'):
            apple_consumer.verify_prefix(self.prefix, 'macos-arm64')

    def test_same_size_artifact_change_is_rejected(self):
        (self.prefix / 'media-artifact').write_bytes(b'controlled artifacT')
        with self.assertRaisesRegex(ValueError, 'changed dependency artifact'):
            apple_consumer.verify_prefix(self.prefix, 'macos-arm64')

    def test_media_extension_consumer_requires_extension_safe_prefix(self):
        result = subprocess.run([sys.executable, ROOT / 'scripts/apple_consumer.py', 'build',
                                 '--destination', 'macos-arm64', '--media-extension',
                                 '--deps-prefix', self.prefix, '--build-root', self.root / 'build'],
                                capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('app-extension-safe dependency prefix required', result.stderr)
        self.assertFalse((self.root / 'build').exists())


class MediaExtensionClosureTests(unittest.TestCase):
    def test_extension_resolves_transitive_dependencies_from_containing_app(self):
        with tempfile.TemporaryDirectory(prefix='kirino reader ') as folder:
            contents = Path(folder).resolve() / 'KirinoTest.app/Contents'
            frameworks = contents / 'Frameworks'
            executable = contents / 'Extensions/Reader.appex/Contents/MacOS/Reader'
            frameworks.mkdir(parents=True)
            executable.parent.mkdir(parents=True)
            source = Path(folder) / 'value.c'
            clang = ['xcrun', 'clang', '-target', 'arm64-apple-macos15.4']
            safe = '-fapplication-extension'
            leaf = frameworks / 'libleaf.dylib'
            leaf_command = [*clang, '-dynamiclib', source, '-o', leaf,
                            '-Wl,-install_name,@rpath/libleaf.dylib']
            source.write_text('int leaf(void) { return 1; }\n')
            subprocess.run([*leaf_command, safe], check=True, capture_output=True)
            entry = frameworks / 'libentry.dylib'
            source.write_text('int leaf(void); int entry(void) { return leaf(); }\n')
            subprocess.run([*clang, safe, '-dynamiclib', source, leaf, '-o', entry,
                            '-Wl,-install_name,@rpath/libentry.dylib'], check=True, capture_output=True)
            source.write_text('int entry(void); int main(void) { return entry(); }\n')
            command = [*clang, safe, source, entry, '-o', executable]
            subprocess.run(command, check=True, capture_output=True)
            with self.assertRaisesRegex(ValueError, 'unembedded extension dependency'):
                apple_consumer.verify_media_extension_closure(executable, frameworks)
            subprocess.run([*command, '-Wl,-rpath,@executable_path/../../../../Frameworks'],
                           check=True, capture_output=True)
            self.assertEqual(apple_consumer.verify_media_extension_closure(executable, frameworks),
                             {entry, leaf})
            source.write_text('int leaf(void) { return 1; }\n')
            subprocess.run(leaf_command, check=True, capture_output=True)
            with self.assertRaisesRegex(ValueError, 'APP_EXTENSION_SAFE'):
                apple_consumer.verify_media_extension_closure(executable, frameworks)


class InstalledMediaTests(unittest.TestCase):
    def test_mmt_allocation_domain_and_callback_lifetime(self):
        prefix = Path(os.environ.get('KIRINO_DEPS_PREFIX', ROOT / '.local/prefix/macos-arm64')).resolve()
        apple_consumer.verify_prefix(prefix, 'macos-arm64')
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder) / 'mmt-allocation'
            result = subprocess.run(
                ['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                 ROOT / 'tests/probes/bs4k8k/mmt_allocation_probe.cpp', '-o', binary,
                 '-I', prefix / 'include', '-L', prefix / 'lib', '-laribtlv',
                 f'-Wl,-rpath,{prefix / "lib"}'], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_mmt_upstream_parser_contracts(self):
        prefix = Path(os.environ.get('KIRINO_DEPS_PREFIX', ROOT / '.local/prefix/macos-arm64')).resolve()
        apple_consumer.verify_prefix(prefix, 'macos-arm64')
        lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
        source = ROOT / '.local/src/locked' / lock['dependencies']['libaribtlv']['source_dir']
        tests = ('application_resources_tests.cpp', 'demuxer_tests.cpp', 'recording_tests.cpp',
                 'package/main.cpp', 'c_api_tests.c')
        with tempfile.TemporaryDirectory() as folder:
            for name in tests:
                with self.subTest(upstream=name):
                    binary = Path(folder) / Path(name).stem
                    compiler, standard = ('clang', 'c11') if name.endswith('.c') else ('clang++', 'c++20')
                    result = subprocess.run(['xcrun', compiler, '-std=' + standard, '-UNDEBUG',
                                             source / 'tests' / name, '-o', binary,
                                             '-I', prefix / 'include', '-L', prefix / 'lib',
                                             '-laribtlv', '-lz', f'-Wl,-rpath,{prefix / "lib"}'],
                                            capture_output=True, text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = subprocess.run([binary], cwd=folder, capture_output=True,
                                            text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_b62_upstream_document_and_renderer_contracts(self):
        prefix = Path(os.environ.get('KIRINO_DEPS_PREFIX', ROOT / '.local/prefix/macos-arm64')).resolve()
        apple_consumer.verify_prefix(prefix, 'macos-arm64')
        lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
        source = ROOT / '.local/src/locked' / lock['dependencies']['libaribcaption']['source_dir']
        with tempfile.TemporaryDirectory() as folder:
            for name, compiler in (('test.cpp', 'clang++'), ('test_capi.c', 'clang')):
                with self.subTest(upstream=name):
                    binary = Path(folder) / name
                    flags = ['-std=c++17'] if compiler == 'clang++' else ['-std=c11']
                    result = subprocess.run(['xcrun', compiler, *flags, '-UNDEBUG',
                                             source / 'test/b62' / name, '-o', binary,
                                             '-I', prefix / 'include', '-L', prefix / 'lib',
                                             '-laribcaption', f'-Wl,-rpath,{prefix / "lib"}'],
                                            capture_output=True, text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = subprocess.run([binary], cwd=folder, capture_output=True,
                                            text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_required_decoders_and_hardware_registration(self):
        prefix = Path(os.environ.get('KIRINO_DEPS_PREFIX', ROOT / '.local/prefix/macos-arm64')).resolve()
        apple_consumer.verify_prefix(prefix, 'macos-arm64')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'codecs.cpp'
            source.write_text('''extern "C" {
#include <libavcodec/avcodec.h>
}
#include <cstdio>
int main() {
  const char *names[] = {"mpeg2video", "h264", "aac", "hevc", "aac_latm"};
  for (auto name : names) {
    auto codec = avcodec_find_decoder_by_name(name);
    if (!codec) continue;
    std::printf("decoder %s\\n", name);
    for (int i = 0; auto config = avcodec_get_hw_config(codec, i); ++i)
      if (config->device_type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX)
        std::printf("hardware %s\\n", name);
  }
}
''')
            binary = Path(folder) / 'codecs'
            subprocess.run(['xcrun', 'clang++', '-std=c++20', source, '-o', binary,
                            '-I', prefix / 'include', '-L', prefix / 'lib', '-lavcodec', '-lavutil',
                            f'-Wl,-rpath,{prefix / "lib"}'], check=True, capture_output=True, timeout=60)
            lines = subprocess.check_output([binary], text=True, timeout=30).splitlines()
        for name in ('mpeg2video', 'h264', 'aac', 'hevc', 'aac_latm'):
            with self.subTest(decoder=name):
                self.assertIn('decoder ' + name, lines)
        for name in ('h264', 'hevc'):
            with self.subTest(hardware=name):
                self.assertIn('hardware ' + name, lines)
        self.assertNotIn('hardware mpeg2video', lines)


if __name__ == '__main__':
    unittest.main()
