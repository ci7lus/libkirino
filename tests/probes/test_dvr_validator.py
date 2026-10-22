# SPDX-License-Identifier: MPL-2.0
import copy
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('check_dvr', Path(__file__).with_name('check_dvr.py'))
validator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(validator)


class DVRValidatorTests(unittest.TestCase):
    def test_corrupt_artifacts_and_false_reports_are_rejected(self):
        original = b''.join(bytes([0x47, 0, n, 0x10]) + bytes([n]) * 184 for n in range(4))
        report = dict(status='completed', job_end=0, source=1, request_source=1, result_source=1,
                      dvr_id=1, saved_begin=0, saved_end=len(original), packet_count=4,
                      complete_packet_bytes=len(original), file_size=len(original),
                      peak_bytes=4000, max_total_bytes=8000, bootstrap_reason=0,
                      flush_completed=True, close_completed=True, partial_file=False,
                      io_errno=0, flush_errno=0, close_errno=0, sync_errno=0,
                      packet_hash_fnv1a64=validator.packet_hash(original), ts_service_id=100)
        for bad in [original[188:], original[:188] + original[376:], original[:-1]]:
            with self.assertRaises(ValueError):
                validator.validate(report, original, bad, require_bootstrap=False)
        for changes in [dict(job_end=7), dict(packet_count=0), dict(peak_bytes=9000),
                        dict(io_errno=5), dict(result_source=2), dict(close_completed=False)]:
            bad_report = copy.deepcopy(report)
            bad_report.update(changes)
            with self.assertRaises(ValueError):
                validator.validate(bad_report, original, original, require_bootstrap=False)
        validator.validate(report, original, original, require_bootstrap=False)


if __name__ == '__main__':
    unittest.main()
