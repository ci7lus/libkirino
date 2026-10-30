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
        cls.package_binary = Path(cls.folder.name) / 'mmt-package'
        cls.evidence_binary = Path(cls.folder.name) / 'mmt-evidence'
        for binary, source in [(cls.binary, 'mmt_information_probe.cpp'),
                               (cls.package_binary, 'mmt_package_probe.cpp'),
                               (cls.evidence_binary, 'mmt_evidence_probe.cpp')]:
            result = subprocess.run(['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        ROOT / 'tests/probes/bs4k8k' / source, '-o', binary,
                        '-I', prefix / 'include', '-I', ROOT / 'core/include', '-L', prefix / 'lib', '-laribtlv',
                        f'-Wl,-rpath,{prefix / "lib"}'], capture_output=True, text=True, timeout=60)
            if result.returncode:
                raise RuntimeError(result.stderr)

    def contract(self, name, *, package=False):
        binary = self.package_binary if package else self.binary
        result = subprocess.run([binary, name], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def evidence(self, name):
        result = subprocess.run([self.evidence_binary, name], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_component_tag_zero_has_presence_and_precedence(self):
        self.evidence('tag')

    def test_full_ip_headers_expose_actual_routes(self):
        self.evidence('route')

    def test_ordinary_udp_extracts_from_the_actual_flow(self):
        self.evidence('ordinary')

    def test_raw_mpu_timing_precedes_media_assembly(self):
        self.evidence('timing')

    def test_ntp_receipt_does_not_require_media(self):
        self.evidence('ntp')

    def test_replaced_route_discards_partial_signalling(self):
        self.evidence('rebind')

    def test_route_capacity_recovers_after_reset(self):
        self.evidence('capacity')

    def test_route_and_payload_use_one_context_cap(self):
        self.evidence('capacity-union')

    def test_retained_timing_owns_nested_resource(self):
        self.evidence('lifetime')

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

    def test_package_rosters_are_scoped_empty_and_versioned(self):
        self.contract('roster', package=True)

    def test_partial_package_list_has_no_effects(self):
        self.contract('atomic', package=True)

    def test_shared_asset_keeps_package_timing(self):
        self.contract('sharing', package=True)

    def test_roster_retirement_and_location_reacquisition(self):
        self.contract('retirement', package=True)

    def test_ignored_delivery_loop_preserves_roster(self):
        self.contract('delivery', package=True)

    def test_ambiguous_locations_preserve_live_package(self):
        self.contract('locations', package=True)

    def test_repeated_rosters_and_empty_packages_are_bounded(self):
        self.contract('bounded', package=True)

    def test_package_and_track_caps_span_contexts(self):
        self.contract('global', package=True)

    def test_ignored_identifiers_preserve_provenance_and_identity(self):
        self.contract('identifiers', package=True)

    def test_route_change_requires_fresh_acquisition(self):
        self.contract('route', package=True)

    def test_configuration_change_discards_partial_media(self):
        self.contract('configuration', package=True)


if __name__ == '__main__':
    unittest.main()
