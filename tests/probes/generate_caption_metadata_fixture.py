#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Make a bounded bilingual/two-component metadata regression from the standard base."""
from pathlib import Path
from generate_apple_fixtures import caption_group, caption_packet, checksum


def generate(base, destination):
    output = bytearray()
    inserted = False
    for offset in range(0, len(base), 188):
        packet = bytearray(base[offset:offset + 188])
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x1000 and packet[1] & 0x40:
            start = 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)
            start += packet[start] + 1
            size = ((packet[start + 1] & 15) << 8) | packet[start + 2]
            section = packet[start:start + 3 + size - 4]
            for track in (0x130, 0x132):
                descriptors = bytes([0x52, 1, 0x30 + (track - 0x130), 0xfd, 3, 0, 8, 0x3d])
                section += bytes([6, 0xe0 | (track >> 8), track & 255, 0xf0, len(descriptors)]) + descriptors
            size = len(section) + 1
            section[1] = 0xb0 | (size >> 8); section[2] = size & 255
            section += checksum(section, 32, 0x04c11db7, 0xffffffff)
            packet[start:] = section + bytes([255]) * (188 - start - len(section))
        output += packet
        if pid == 0x1000 and not inserted:
            for track, letters in ((0x130, b'AE'), (0x132, b'CF')):
                management = bytes([0, 2, 0]) + b'jpn' + bytes([0x80, 0x20]) + b'eng' + bytes([0x80, 0, 0, 0])
                output += caption_packet(caption_group(0, management), 1000, 0, track, False)
                for tag, letter in enumerate(letters):
                    text = bytes([0x1c, 0x44, 0x44, 0x0e, letter])
                    body = bytes([0, 0, 0, 5 + len(text), 0x1f, 0x20, 0, 0, len(text)]) + text
                    output += caption_packet(caption_group(tag + 1, body), 1400, tag + 1, track, False)
            inserted = True
    if not inserted:
        raise RuntimeError('base PMT missing')
    destination.write_bytes(output)


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[2]
    generate((root / '.local/fixtures/mpeg2-mono.ts').read_bytes(),
             root / '.local/fixtures/p5-metadata-selection.ts')
