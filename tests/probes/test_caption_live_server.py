#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import unittest

from generate_apple_fixtures import caption_packet
from serve_caption_fixture import payload_start, pcr, shifted


def pts(packet):
    start = payload_start(packet)
    b = packet[start + 9:start + 14]
    return ((b[0] & 14) << 29) | (b[1] << 22) | ((b[2] & 254) << 14) | (b[3] << 7) | (b[4] >> 1)


class CaptionLiveServerTests(unittest.TestCase):
    def test_shift_preserves_pes_payload_and_continues_counters(self):
        original = caption_packet(b'owned-caption-payload', 1500, 11)
        counters = {}
        first = shifted(original, 0, counters)
        second = shifted(original, 1082880, counters)
        self.assertEqual(pts(second) - pts(first), 1082880)
        self.assertEqual(first[3] & 15, 0)
        self.assertEqual(second[3] & 15, 1)
        start = payload_start(original)
        self.assertEqual(second[start + 14:], original[start + 14:])

    def test_pcr_shift_preserves_extension_and_wraps(self):
        original = bytearray(caption_packet(b'caption', 1500, 0))
        base = (1 << 33) - 90
        original[5] = 0x10
        original[6:12] = bytes([base >> 25, (base >> 17) & 255, (base >> 9) & 255,
                                (base >> 1) & 255, ((base & 1) << 7) | 0x7e, 42])
        result = shifted(original, 180, {})
        self.assertEqual(pcr(result), 90)
        self.assertEqual(result[10] & 0x7f, original[10] & 0x7f)
        self.assertEqual(result[11], 42)

    def test_no_pts_superimpose_is_not_given_a_timestamp(self):
        original = caption_packet(b'\x80\xff\xf0management', 0, 4, 0x131, True)
        result = shifted(original, 1082880, {})
        start = payload_start(original)
        self.assertEqual(result[start:], original[start:])
        self.assertEqual(len(result), 188)


if __name__ == '__main__':
    unittest.main()
