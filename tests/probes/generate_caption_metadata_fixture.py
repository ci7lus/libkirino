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


def generate_oneseg(base, destination, transition=False, overlap=False):
    output = bytearray()
    emitted = set()
    counter = 0
    for offset in range(0, len(base), 188):
        packet = bytearray(base[offset:offset + 188])
        pid = ((packet[1] & 31) << 8) | packet[2]
        mobile = not transition or offset >= len(base) // 2
        if pid == 0x1000 and packet[1] & 0x40:
            start = 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)
            start += packet[start] + 1
            size = ((packet[start + 1] & 15) << 8) | packet[start + 2]
            section = packet[start:start + 3 + size - 4]
            section[5] = 0xc1 | (2 if mobile and transition else 0)
            descriptors = bytes([0x52, 1, 0x87 if mobile else 0x30,
                                 0xfd, 3, 0, 0x12 if mobile else 8, 0xad if mobile else 0x3d])
            section += bytes([6, 0xe1, 0x30, 0xf0, len(descriptors)]) + descriptors
            size = len(section) + 1
            section[1] = 0xb0 | (size >> 8)
            section[2] = size & 255
            section += checksum(section, 32, 0x04c11db7, 0xffffffff)
            packet[start:] = section + bytes([255]) * (188 - start - len(section))
        output += packet
        if pid == 0x1000 and mobile not in emitted:
            emitted.add(mobile)
            management = bytes([0, 1, 0x0a if mobile else 0]) + b'jpn' + bytes([0xf0 if mobile else 0x80, 0, 0, 0])
            timestamp = 2000 if transition and mobile and not overlap else 1000
            output += caption_packet(caption_group(0, management), timestamp, counter)
            counter += 1
            if mobile:
                text = bytes([0xb0, 0xa1])
                units = bytes([0x1f, 0x20, 0, 0, len(text)]) + text
            else:
                drcs = bytes([1, 0x41, 0x21, 1, 0, 0, 8, 8]) + bytes([255]) * 8
                text = bytes([0x1b, 0x28, 0x20, 0x41, 0x21])
                units = bytes([0x1f, 0x30, 0, 0, len(drcs)]) + drcs + bytes([0x1f, 0x20, 0, 0, len(text)]) + text
            body = bytes([0]) + len(units).to_bytes(3, 'big') + units
            output += caption_packet(caption_group(1, body), timestamp + 400, counter)
            counter += 1
            if not transition:
                output += caption_packet(caption_group(1, bytes([0,0,0,6,0x1f,0x20,0,0,1,0x0c])), 2600, counter)
                counter += 1
    if not emitted or (transition and len(emitted) != 2):
        raise RuntimeError('base did not contain the required PMTs')
    destination.write_bytes(output)


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[2]
    generate((root / '.local/fixtures/mpeg2-mono.ts').read_bytes(),
             root / '.local/fixtures/p5-metadata-selection.ts')
