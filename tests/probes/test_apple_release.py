# SPDX-License-Identifier: MPL-2.0
import io
import json
from pathlib import Path
import plistlib
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
import apple_release
from apple_package import read_sdk_version
from sdk_inventory import write_inventory
from sdk_sbom import SBOM, read_sbom, write_sbom
from dependencies import create_debug_symbols, digest
import source_archive


class AppleReleaseTests(unittest.TestCase):
    def git(self, *args):
        subprocess.run(['git', '-c', 'core.hooksPath=/dev/null', '-c', 'commit.gpgSign=false',
                        '-c', 'user.name=Kirino test', '-c', 'user.email=test@example.invalid',
                        *args], cwd=self.root, check=True)

    def commit(self, message, *paths):
        self.git('add', '--', *paths)
        self.git('commit', '-qm', message, '-m', 'Co-authored-by: Codex <codex@openai.com>')

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.git('init', '-q')
        (self.root / '.gitignore').write_text('.local/\n')
        (self.root / 'SDKVersion.json').write_text('{"version":"0.1.0","build":1}\n')
        (self.root / 'dependencies').mkdir()
        (self.root / 'dependencies/lock.json').write_text('{"dependencies":{}}\n')
        templates = self.root / 'packaging'
        templates.mkdir()
        for name in ('sdk', 'xcframework'):
            (templates / f'{name}.md.in').write_text(
                name + ' {{tag}}\n{{source_url}}\n', encoding='utf-8')
        self.commit('source', '.gitignore', 'SDKVersion.json', 'dependencies/lock.json', 'packaging')
        root_patch = patch.object(apple_release, 'ROOT', self.root)
        root_patch.start()
        self.addCleanup(root_patch.stop)

        self.package = self.root / '.local/KirinoPlayer'
        self.candidate = self.root / '.local/v0.1.0'
        self.binary = self.candidate / 'Binaries/KirinoAppleBridge.xcframework.zip'
        xcframework = self.package / 'Artifacts/KirinoAppleBridge.xcframework'
        self.framework = xcframework / 'macos-arm64/KirinoAppleBridge.framework'
        self.framework.mkdir(parents=True)
        reader = self.package / 'Artifacts/KirinoMediaReader.xcframework'
        reader.mkdir()
        (reader / 'KirinoMediaReader').write_bytes(b'static reader')
        source, obj = self.root / '.local/value.c', self.root / '.local/value.o'
        source.write_text('int value(void) { return 1; }\n')
        subprocess.run(['xcrun', 'clang', '-c', '-g',
                        f'-ffile-prefix-map={self.root / ".local"}=/test-source',
                        '-fdebug-compilation-dir=/test-build',
                        source, '-o', obj], check=True)
        subprocess.run(['xcrun', 'clang', '-dynamiclib', obj, '-o', self.framework / 'Payload'], check=True)
        (self.framework / 'KirinoAppleBridge').symlink_to('Payload')
        self.symbols = self.framework.with_suffix('.framework.dSYM')
        create_debug_symbols(self.framework / 'Payload', self.symbols, self.root / '.local/build.log')
        (xcframework / 'Info.plist').write_bytes(plistlib.dumps({'AvailableLibraries': [{
            'LibraryIdentifier': 'macos-arm64', 'LibraryPath': self.framework.name,
            'DebugSymbolsPath': 'dSYMs',
        }]}))
        symbols = self.framework.parent / 'dSYMs'
        symbols.mkdir()
        self.symbols = self.symbols.rename(symbols / self.symbols.name)
        (self.package / 'Package.swift').write_text('// local package\n')
        (self.package / 'LICENSE').write_text('libkirino test license\n')
        (self.package / 'Licenses').mkdir()
        (self.package / 'Licenses/example.txt').write_text('dependency test license\n')
        notices = self.package / 'Provenance/dependencies'
        notices.mkdir(parents=True)
        (notices / 'NOTICE-arib-tables.md').write_text('ARIB table test notice\n')
        (notices / 'lock.json').write_bytes((self.root / 'dependencies/lock.json').read_bytes())
        state = source_archive.snapshot(self.root)
        archive = source_archive.write_archive(
            self.root, self.root / '.local/cache', self.package / apple_release.SOURCE_ARCHIVE, state)
        self.destinations = {key: {'target': target, 'minimumOS': minimum, 'sdkVersion': '27.2',
                                   'prefixManifestSHA256': 'a' * 64}
                             for key, (_, target, minimum) in apple_release.DESTINATIONS.items()}
        self.source = archive
        write_inventory(self.package)
        self.write_sbom()

    def write_sbom(self):
        write_sbom(self.package, read_sdk_version(self.root), self.source['revision'], self.source,
                   self.destinations, {})

    def commit_manifest(self):
        manifest = self.root / 'Package.swift'
        manifest.write_bytes((self.candidate / manifest.name).read_bytes())
        self.commit('SwiftPM release manifest', manifest.name)
        return manifest

    def test_finalize_binds_identical_binary_zips_and_tagged_source(self):
        apple_release.prepare(self.package, self.candidate)
        reader_zip = self.binary.with_name('KirinoMediaReader.xcframework.zip')
        reader_sha = digest(reader_zip)
        binary_sha = digest(self.binary)
        manifest = self.commit_manifest()
        subprocess.run(['swift-format', 'lint', '--strict', '--configuration',
                        Path(__file__).resolve().parents[2] / '.swift-format', manifest], check=True)
        package = json.loads(subprocess.check_output(
            ['swift', 'package', '--package-path', self.root,
             '--scratch-path', self.root / '.local/swiftpm', 'dump-package']))
        binaries = {target['name']: (target['url'], target['checksum'])
                    for target in package['targets'] if target['type'] == 'binary'}
        base = 'https://github.com/ci7lus/libkirino/releases/download/v0.1.0'
        self.assertEqual(binaries, {
            'KirinoAppleBridge': (f'{base}/{self.binary.name}', binary_sha),
            'KirinoMediaReader': (f'{base}/{reader_zip.name}', reader_sha),
        })
        apple_release.finalize(self.package, self.candidate, expected_build_revision=self.source['revision'])
        assets = self.candidate / 'Assets'
        self.assertEqual(digest(assets / self.binary.name), binary_sha)
        self.assertEqual(digest(assets / reader_zip.name), reader_sha)
        subprocess.run(['shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=assets,
                       stdout=subprocess.DEVNULL, check=True)
        source = assets / 'KirinoPlayer-v0.1.0-Source.tar.xz'
        state = source_archive.snapshot(self.root)
        with tarfile.open(source, 'r:xz') as archive:
            saved = json.load(archive.extractfile('libkirino-source/SOURCE-MANIFEST.json'))
        self.assertEqual(saved['revision'], state['revision'])
        self.assertEqual(saved['files'], state['files'])
        source_url = 'https://github.com/ci7lus/libkirino/releases/download/v0.1.0/KirinoPlayer-v0.1.0-Source.tar.xz'
        with zipfile.ZipFile(assets / 'KirinoPlayer-v0.1.0.zip') as archive:
            self.assertEqual(archive.read('KirinoPlayer/README.md').decode(), f'sdk v0.1.0\n{source_url}\n')
            self.assertEqual(archive.read('KirinoPlayer/CorrespondingSource.tar.xz'), source.read_bytes())
            embedded = archive.read(f'KirinoPlayer/{SBOM}')
            self.assertEqual(embedded, (assets / 'KirinoPlayer-v0.1.0.spdx.jsonld').read_bytes())
            published = self.root / '.local/published'
            published.mkdir()
            (published / SBOM).write_bytes(embedded)
            sbom = read_sbom(published)
            self.assertEqual(sbom.revision, state['revision'])
            self.assertEqual(sbom.build_revision, self.source['revision'])
            self.assertEqual(sbom.release_tag, 'v0.1.0')
            self.assertEqual(sbom.source_sha256, digest(source))
            self.assertNotEqual(sbom.build_revision, sbom.revision)
            self.assertIn(binary_sha.encode(), embedded)
        with zipfile.ZipFile(self.binary) as archive:
            link = 'KirinoAppleBridge.xcframework/macos-arm64/KirinoAppleBridge.framework/KirinoAppleBridge'
            self.assertTrue(stat.S_ISLNK(archive.getinfo(link).external_attr >> 16))
            self.assertEqual(archive.read(link), b'Payload')
            self.assertEqual(archive.read('LICENSE'), b'libkirino test license\n')
            self.assertEqual(archive.read('Licenses/example.txt'), b'dependency test license\n')
            self.assertEqual(archive.read('NOTICE-arib-tables.md'), b'ARIB table test notice\n')
            self.assertEqual(archive.read('README.md').decode(), f'xcframework v0.1.0\n{source_url}\n')
            self.assertTrue(any('.dSYM/Contents/Resources/DWARF/Payload' in name for name in archive.namelist()))

    def test_refuses_package_without_debug_symbols_even_with_updated_inventory(self):
        import shutil
        shutil.rmtree(self.symbols)
        write_inventory(self.package)
        self.write_sbom()
        with self.assertRaises((ValueError, subprocess.CalledProcessError)):
            apple_release.prepare(self.package, self.candidate)
        self.assertFalse(self.candidate.exists())

    def test_refuses_source_drift_beyond_manifest(self):
        apple_release.prepare(self.package, self.candidate)
        self.commit_manifest()
        (self.root / 'new-source').write_text('changed release source\n')
        self.commit('changed source', 'new-source')
        with self.assertRaisesRegex(ValueError, 'outside Package.swift'):
            apple_release.finalize(self.package, self.candidate)
        self.assertFalse((self.candidate / 'Assets').exists())

    def test_refuses_package_without_simulator(self):
        del self.destinations['ios-simulator-arm64']
        self.write_sbom()
        with self.assertRaisesRegex(ValueError, 'iOS Simulator'):
            apple_release.prepare(self.package, self.candidate)
        self.assertFalse(self.candidate.exists())

    def test_excludes_local_swiftpm_state_from_published_package(self):
        settings = self.package / '.swiftpm/xcode/xcuserdata/local.plist'
        settings.parent.mkdir(parents=True)
        settings.write_text('local Xcode settings\n')
        apple_release.prepare(self.package, self.candidate)
        self.commit_manifest()
        cache = self.package / '.build/swiftpm-cache'
        cache.parent.mkdir()
        cache.write_text('local build state\n')
        apple_release.finalize(self.package, self.candidate)
        with zipfile.ZipFile(self.candidate / 'Assets/KirinoPlayer-v0.1.0.zip') as archive:
            self.assertFalse(any(entry.startswith(('KirinoPlayer/.swiftpm/', 'KirinoPlayer/.build/'))
                                 for entry in archive.namelist()))
        self.assertTrue(settings.is_file())
        self.assertTrue(cache.is_file())

    def test_refuses_binary_zip_changed_after_manifest(self):
        apple_release.prepare(self.package, self.candidate)
        self.commit_manifest()
        with zipfile.ZipFile(self.binary, 'a') as archive:
            archive.writestr('unexpected', 'changed release ZIP')
        with self.assertRaisesRegex(ValueError, 'binary ZIP changed'):
            apple_release.finalize(self.package, self.candidate)
        self.assertFalse((self.candidate / 'Assets').exists())

    def test_finalize_rejects_release_commit_as_expected_build_revision(self):
        apple_release.prepare(self.package, self.candidate)
        self.commit_manifest()
        release_revision = source_archive.snapshot(self.root)['revision']
        with patch.object(sys, 'stderr', new_callable=io.StringIO) as errors:
            status = apple_release.main(['finalize', '--package', str(self.package),
                                         '--candidate', str(self.candidate),
                                         '--expected-build-revision', release_revision])
        self.assertEqual(status, 1)
        self.assertIn('expected build revision', errors.getvalue())
        self.assertFalse((self.candidate / 'Assets').exists())

    def test_finalize_rejects_replacement_build_sbom(self):
        apple_release.prepare(self.package, self.candidate)
        self.commit_manifest()
        with (self.package / SBOM).open('a') as stream:
            stream.write(' ')
        with self.assertRaisesRegex(ValueError, 'differs from the build'):
            apple_release.finalize(self.package, self.candidate)
        self.assertFalse((self.candidate / 'Assets').exists())

    def test_refuses_a_replaced_framework_link(self):
        link = self.framework / 'KirinoAppleBridge'
        link.unlink()
        link.symlink_to('../KirinoAppleBridge.framework/Payload')
        with self.assertRaisesRegex(ValueError, 'symlinks have changed'):
            apple_release.prepare(self.package, self.candidate)
        self.assertFalse(self.candidate.exists())


if __name__ == '__main__':
    unittest.main()
