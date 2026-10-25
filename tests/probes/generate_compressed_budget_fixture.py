#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile



def fragment_video_pes(data):
    packets = [data[i:i + 188] for i in range(0, len(data), 188)]
    pes_packets = []
    pending = bytearray()
    adaptation = b''
    counter = 0

    def flush():
        nonlocal counter
        if not pending:
            return
        header_size = 9 + pending[8]
        payload = pending[header_size:]
        for offset in range(0, len(payload), 49152):
            header = pending[:header_size] if not offset else b'\x00\x00\x01\xe0\x00\x00\x80\x00\x00'
            pes = header + payload[offset:offset + 49152]
            first = True
            while pes:
                prefix = adaptation if first and not offset else b''
                capacity = 184 - len(prefix)
                chunk, pes = pes[:capacity], pes[capacity:]
                padding = 184 - len(chunk) - len(prefix)
                if padding:
                    if prefix:
                        prefix = bytes([prefix[0] + padding]) + prefix[1:] + b'\xff' * padding
                    else:
                        prefix = bytes([padding - 1]) + (b'\x00' + b'\xff' * (padding - 2) if padding > 1 else b'')
                flags = 0x30 if prefix else 0x10
                pes_packets.append(bytes([0x47, 0x41 if first else 0x01, 0x00, flags | counter]) + prefix + chunk)
                counter = (counter + 1) & 15
                first = False
        pending.clear()

    for packet in packets:
        if ((packet[1] & 31) << 8) | packet[2] != 0x100:
            continue
        start = 4 + (1 + packet[4] if packet[3] & 0x20 else 0)
        if packet[1] & 0x40:
            flush()
            adaptation = packet[4:start]
        pending.extend(packet[start:])
    flush()
    video = iter(pes_packets)
    output = bytearray()
    for packet in packets:
        if ((packet[1] & 31) << 8) | packet[2] == 0x100:
            output.extend(next(video, b''))
        else:
            output.extend(packet)
    for packet in video:
        output.extend(packet)
    return output


def generate(destination, user_bytes=700000, all_pictures=False):
    destination = Path(destination)
    encoder = shutil.which('ffmpeg')
    if not encoder:
        raise RuntimeError('UNPERFORMED: ffmpeg fixture encoder unavailable')
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
        base = Path(temporary) / 'base.m2v'
        large = Path(temporary) / 'large.m2v'
        subprocess.run([encoder, '-v', 'error', '-nostdin', '-y', '-f', 'lavfi',
                        '-i', 'testsrc2=size=320x240:rate=25', '-t', '1',
                        '-c:v', 'mpeg2video', '-q:v', '5', '-g', '12',
                        '-f', 'mpeg2video', str(base)], check=True, timeout=30)
        data = base.read_bytes()
        user_data = b'\x00\x00\x01\xb2' + b'U' * user_bytes
        insertions = []
        if all_pictures:
            position = 0
            picture_header = False
            while (position := data.find(b'\x00\x00\x01', position)) >= 0:
                code = data[position + 3]
                if code == 0:
                    picture_header = True
                elif picture_header and 1 <= code <= 0xaf:
                    # ISO/IEC 13818-2 picture user_data follows the picture
                    # header/extensions and precedes its first slice.
                    insertions.append(position)
                    picture_header = False
                position += 4
        else:
            # Sequence user_data follows sequence headers/extensions.
            insertions.append(data.index(b'\x00\x00\x01\x00'))
        expanded = bytearray()
        previous = 0
        for position in insertions:
            expanded.extend(data[previous:position])
            expanded.extend(user_data)
            previous = position
        expanded.extend(data[previous:])
        large.write_bytes(expanded)
        subprocess.run([encoder, '-v', 'error', '-nostdin', '-y', '-fflags', '+genpts',
                        '-r', '25', '-f', 'mpegvideo', '-probesize', '16777216', '-i', str(large), '-f', 'lavfi',
                        '-i', 'sine=sample_rate=48000', '-t', '1', '-c:v', 'copy',
                        '-c:a', 'aac', '-f', 'mpegts', str(destination)], check=True, timeout=30)
        destination.write_bytes(fragment_video_pes(destination.read_bytes()))
        subprocess.run([encoder, '-v', 'error', '-nostdin', '-i', str(destination),
                        '-map', '0:v', '-f', 'null', '-'], check=True, timeout=30)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('destination', type=Path)
    parser.add_argument('--user-bytes', type=int, default=700000)
    parser.add_argument('--all-pictures', action='store_true')
    args = parser.parse_args()
    if not 1 <= args.user_bytes <= 16 * 1024 * 1024:
        parser.error('user-data size must be positive and bounded to 16 MiB')
    generate(args.destination, args.user_bytes, args.all_pictures)


if __name__ == '__main__':
    main()
