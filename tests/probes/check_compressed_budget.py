#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import argparse
import json
from pathlib import Path
import subprocess
from generate_compressed_budget_fixture import generate


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--probe', required=True, type=Path)
    parser.add_argument('--directory', required=True, type=Path)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    large = args.directory / 'large-fragmented.ts'
    oversize = args.directory / 'oversize-fragmented.ts'
    generate(large, 700000)
    generate(oversize, 4 * 1024 * 1024)
    generate(args.directory / 'all-pictures-fragmented.ts', all_pictures=True)
    small = args.directory / 'small.ts'
    late = args.directory / 'late-unannounced-pid.ts'
    generate(small, 1)
    data = small.read_bytes()
    tail = bytearray()
    pes_length_position = None
    pes_bytes = 0
    for offset in range(0, len(data), 188):
        packet = bytearray(data[offset:offset + 188])
        if ((packet[1] & 31) << 8) | packet[2] != 0x101:
            continue
        packet[1] = (packet[1] & 0xe0) | 0x02
        packet[2] = 0
        start = 4 + (1 + packet[4] if packet[3] & 0x20 else 0)
        if packet[1] & 0x40:
            if pes_length_position is not None:
                tail[pes_length_position:pes_length_position + 2] = (pes_bytes - 6).to_bytes(2, 'big')
            pes_length_position = len(tail) + start + 4
            pes_bytes = 0
        pes_bytes += 188 - start
        tail.extend(packet)
    if pes_length_position is not None:
        tail[pes_length_position:pes_length_position + 2] = (pes_bytes - 6).to_bytes(2, 'big')
    late.write_bytes(small.read_bytes() + tail)
    cases = [
        ('large', large, '9558931'),
        ('near-cap', large, str(8 * 1024 * 1024)),
        ('reclaim', large, '9558931', 'reclaim'),
        ('setter', large, '9558931', 'setter'),
        ('poison', args.directory / 'all-pictures-fragmented.ts', '9558931', 'poison'),
        ('reject', large, '9558931', 'reject'),
        ('late-unknown', late, '9558931', 'late'),
        ('oversize', oversize, '9558931', 'limit-reject'),
        ('tiny-limit', large, '65536', 'limit-reject'),
    ]
    for name, fixture, *options in cases:
        result = subprocess.run([str(args.probe.resolve()), str(fixture), *options],
                                capture_output=True, text=True, timeout=30)
        (args.directory / f'{name}.json').write_text(result.stdout)
        (args.directory / f'{name}.log').write_text(result.stderr)
        if result.returncode:
            raise AssertionError((name, result.returncode, result.stdout, result.stderr))
        report = json.loads(result.stdout)
        if name in ('large', 'near-cap', 'reclaim'):
            assert report['largest'] > 700000 and report['packets'] > 25, report
        print(f'PASS: {name}: {result.stdout.strip()}')


if __name__ == '__main__':
    main()
