#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from sdk_inventory import verify_inventory, write_inventory


class SDKInventoryTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.package = Path(self.temporary.name) / 'package'
        self.package.mkdir()
        (self.package / 'SBOM.spdx.jsonld').write_text('{}')
        (self.package / 'source.swift').write_text('source')

    def test_round_trip_and_local_state(self):
        expected = write_inventory(self.package)
        (self.package / '.build').mkdir()
        (self.package / '.build' / 'cache').write_text('cache')
        (self.package / '.swiftpm').mkdir()
        self.assertEqual(verify_inventory(self.package, expected), 1)
        (self.package / 'SBOM.spdx.jsonld').write_text('{"release": true}')
        self.assertEqual(verify_inventory(self.package, expected), 1)

    def test_changed_file_and_added_file(self):
        expected = write_inventory(self.package)
        (self.package / 'source.swift').write_text('changed')
        with self.assertRaisesRegex(ValueError, 'files or symlinks have changed'):
            verify_inventory(self.package, expected)
        (self.package / 'source.swift').write_text('source')
        (self.package / 'extra').write_text('extra')
        with self.assertRaisesRegex(ValueError, 'files or symlinks have changed'):
            verify_inventory(self.package, expected)

    def test_changed_link_text(self):
        link = self.package / 'alias'
        link.symlink_to('source.swift')
        expected = write_inventory(self.package)
        link.unlink()
        link.symlink_to('./source.swift')
        with self.assertRaisesRegex(ValueError, 'files or symlinks have changed'):
            verify_inventory(self.package, expected)

    def test_inventory_digest_and_removed_file(self):
        expected = write_inventory(self.package)
        with self.assertRaisesRegex(ValueError, 'SHA256'):
            verify_inventory(self.package, '0' * 64)
        (self.package / 'source.swift').unlink()
        with self.assertRaisesRegex(ValueError, 'files or symlinks have changed'):
            verify_inventory(self.package, expected)

    def test_unsafe_links(self):
        for target in ('../outside', 'missing', '/etc/hosts', '.build/cache', 'SBOM.spdx.jsonld'):
            with self.subTest(target=target):
                link = self.package / 'alias'
                link.symlink_to(target)
                with self.assertRaises(ValueError):
                    write_inventory(self.package)
                link.unlink()

    def test_excluded_intermediate_link(self):
        (self.package / '.build').mkdir()
        (self.package / '.build' / 'back').symlink_to('../source.swift')
        (self.package / 'alias').symlink_to('.build/back')
        with self.assertRaisesRegex(ValueError, 'excluded content'):
            write_inventory(self.package)

    def test_metadata_must_be_regular(self):
        expected = write_inventory(self.package)
        for name in ('SBOM.spdx.jsonld', 'Package.mtree'):
            path = self.package / name
            original = path.read_bytes()
            path.unlink()
            path.symlink_to('source.swift')
            with self.assertRaisesRegex(ValueError, 'regular file'):
                write_inventory(self.package)
            with self.assertRaisesRegex(ValueError, 'regular file'):
                verify_inventory(self.package, expected)
            path.unlink()
            os.mkfifo(path)
            with self.assertRaisesRegex(ValueError, 'regular file'):
                write_inventory(self.package)
            path.unlink()
            path.write_bytes(original)

    @unittest.skipUnless(shutil.which('bsdtar'), 'bsdtar is unavailable')
    def test_mtree_escaping_with_libarchive(self):
        name = '日本語 space\tline\n#=\\.swift'
        (self.package / name).write_text('payload')
        (self.package / 'link space').symlink_to(name)
        expected = write_inventory(self.package)
        self.assertEqual(verify_inventory(self.package, expected), 2)
        destination = Path(self.temporary.name) / 'extracted'
        destination.mkdir()
        # libarchive reads file content relative to the mtree working directory.
        subprocess.run(['bsdtar', '-cf', str(destination / 'archive.tar'),
                        '@Package.mtree'], cwd=self.package, check=True,
                       capture_output=True)
        subprocess.run(['bsdtar', '-xf', 'archive.tar'], cwd=destination,
                       check=True, capture_output=True)
        self.assertEqual((destination / name).read_text(), 'payload')
        self.assertEqual(os.readlink(destination / 'link space'), name)


if __name__ == '__main__':
    unittest.main()
