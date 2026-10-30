#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check MMT information publication against the installed parser."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import apple_consumer


class InformationContracts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        prefix = Path(os.environ.get('KIRINO_DEPS_PREFIX', ROOT / '.local/prefix/mmt/macos-arm64')).resolve()
        apple_consumer.verify_prefix(prefix, 'macos-arm64')
        cls.folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.folder.cleanup)
        cls.binary = Path(cls.folder.name) / 'mmt-information'
        result = subprocess.run(['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        ROOT / 'tests/probes/bs4k8k/mmt_information_probe.cpp', '-o', cls.binary,
                        '-I', prefix / 'include', '-L', prefix / 'lib', '-laribtlv',
                        f'-Wl,-rpath,{prefix / "lib"}'], capture_output=True, text=True, timeout=60)
        if result.returncode:
            raise RuntimeError(result.stderr)

    def contract(self, name):
        result = subprocess.run([self.binary, name], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_checksum_only_corruption(self):
        self.contract('crc')

    def test_section_publication_is_atomic(self):
        self.contract('atomic')

    def test_healthy_event_replacement_reclaims_storage(self):
        self.contract('retention')

    def test_empty_section_replaces_events(self):
        self.contract('empty')

    def test_information_mode_skips_media_assembly(self):
        self.contract('collection')

    def test_unwanted_messages_do_not_use_signalling_slots(self):
        self.contract('unwanted')

    def test_unwanted_aggregates_do_not_use_signalling_slots(self):
        self.contract('aggregated')

    def test_unrequested_schedule_does_not_use_signalling_slots(self):
        self.contract('schedule')

    def test_fragmented_schedule_does_not_use_signalling_slots(self):
        self.contract('schedule-fragmented')

    def test_repeated_event_sections_reach_information_consumer(self):
        self.contract('repeat-eit')

    def test_repeated_service_tables_reach_information_consumer(self):
        self.contract('repeat-sdt')

    def test_repeated_time_tables_reach_information_consumer(self):
        self.contract('repeat-tot')

    def test_later_pf_sections_do_not_retain_product_state(self):
        self.contract('pf-later')

    def test_product_information_has_one_retention_owner(self):
        self.contract('single-owner')


if __name__ == '__main__':
    unittest.main()
