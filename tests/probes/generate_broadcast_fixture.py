#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Add bounded, deterministic data carousel sections to a synthetic 188-byte TS."""
import argparse
import hashlib
import json
from pathlib import Path
from generate_apple_fixtures import checksum


def section(table, extension, payload, version=0, private=False, number=0, last=0):
    result = bytearray([table, 0xf0 if private else 0xb0, 0])
    result += extension.to_bytes(2, 'big') + bytes([0xc1 | ((version & 31) << 1), number, last]) + payload
    length = len(result) + 1
    if length > 4093:
        raise ValueError('section exceeds the DSM-CC section limit')
    result[1] |= length >> 8
    result[2] = length & 255
    return bytes(result) + checksum(result, 32, 0x04c11db7, 0xffffffff)


def message(table, identifier, transaction, body, extension, version=0, number=0, last=0):
    payload = b'\x11\x03' + identifier.to_bytes(2, 'big') + transaction.to_bytes(4, 'big')
    payload += b'\0\0' + len(body).to_bytes(2, 'big') + body
    return section(table, extension, payload, version, number=number, last=last)


def module_bytes(module, files, body_bytes, minimal=False):
    result = bytearray(b'Content-Type: multipart/mixed; boundary="kirino"\r\n\r\n')
    bodies = []
    for ordinal in range(files):
        if minimal:
            name, mime, body = [('startup.bml', 'application/x-arib-bml', b'<bml/>'),
                                ('info.bin', 'application/octet-stream', bytes([0, 1, 2, 3]))][ordinal]
        else:
            name, mime = f'file-{ordinal:03}.bin', 'application/octet-stream'
            body = bytes([(module + ordinal) & 255]) * body_bytes
        result += f'--kirino\r\nContent-Type: {mime}\r\nContent-Location: {name}\r\n\r\n'.encode() + body + b'\r\n'
        bodies.append(dict(name=name, byteCount=len(body), sha256=hashlib.sha256(body).hexdigest()))
    result += b'--kirino--\r\n'
    if len(result) > 4 * 1024 * 1024:
        raise ValueError('module exceeds the default wire budget')
    return bytes(result), bodies


class Packetizer:
    def __init__(self):
        self.cc = {}

    def packets(self, pid, value):
        result = []
        first = True
        while value:
            prefix = b'\0' if first else b''
            count = min(184 - len(prefix), len(value))
            cc = self.cc.get(pid, 0)
            result.append(bytes([0x47, (0x40 if first else 0) | (pid >> 8), pid & 255, 0x10 | cc])
                          + prefix + value[:count] + b'\xff' * (184 - len(prefix) - count))
            self.cc[pid] = (cc + 1) & 15
            value = value[count:]
            first = False
        return b''.join(result)


def psi(packet):
    if not packet[1] & 0x40 or not packet[3] & 0x10:
        return None
    start = 4 + (1 + packet[4] if packet[3] & 0x20 else 0)
    if start >= 188:
        return None
    start += 1 + packet[start]
    if start + 3 > 188:
        return None
    size = 3 + ((packet[start + 1] & 15) << 8) + packet[start + 2]
    return packet[start:start + size] if start + size <= 188 else None


def generate(base, output, modules, files, body_bytes, minimal=False):
    if base.resolve() == output.resolve():
        raise ValueError('input and output must differ')
    data = base.read_bytes()
    if not data or len(data) % 188 or any(data[i] != 0x47 for i in range(0, len(data), 188)):
        raise ValueError('base must be a complete 188-byte TS')
    packets = [data[i:i + 188] for i in range(0, len(data), 188)]
    pmt_pid = None
    onid = 7
    for packet in packets:
        value = psi(packet)
        if value and value[0] == 2:
            pmt_pid = ((packet[1] & 31) << 8) | packet[2]
            service = int.from_bytes(value[3:5], 'big')
            break
    if pmt_pid is None:
        raise ValueError('base has no complete single-packet PMT')
    for packet in packets:
        if ((packet[1] & 31) << 8) | packet[2] == 0x11:
            value = psi(packet)
            if value and value[0] == 0x42:
                onid = int.from_bytes(value[8:10], 'big')
                break
    if minimal:
        modules, files = 1, 2
    roster = bytearray((0x20000001).to_bytes(4, 'big') + (2048).to_bytes(2, 'big')
                       + b'\0\0' + (0).to_bytes(4, 'big') + (1000000).to_bytes(4, 'big')
                       + b'\0\2\0\0' + modules.to_bytes(2, 'big'))
    values, expected = [], []
    for index in range(modules):
        value, bodies = module_bytes(index, files, body_bytes, minimal)
        module_id = index + 7
        roster += module_id.to_bytes(2, 'big') + len(value).to_bytes(4, 'big') + b'\1\0'
        values.append((module_id, value))
        expected.append(dict(moduleID=module_id, resources=bodies))
    roster += b'\0\0'
    carousel = [message(0x3b, 0x1002, 0x80000005, roster, 5)]
    for module_id, value in values:
        for block, start in enumerate(range(0, len(value), 2048)):
            body = module_id.to_bytes(2, 'big') + b'\1\0' + block.to_bytes(2, 'big') + value[start:start + 2048]
            carousel.append(message(0x3c, 0x1003, 0x20000001, body, module_id, 1, block & 255, min((len(value) + 2047) // 2048 - 1, 255)))
    bit = section(0xc4, onid, bytes([0xe0, 0, 1, 0xf0, 8, 0xd8, 0, 0xce, 4, 0x2f, 0, 2, 0]), private=True)
    semantic = bytes([0x40, 12, 0x12, 0x30, 0, 0, 0, 0, 0, 0, 7, 0, 9, 0xaa])
    npt = bytes([0x17, 18, 1]) + (900000).to_bytes(5, 'big') + (900000).to_bytes(8, 'big') + b'\0\1\0\1'
    event = section(0x3d, 0x2123, semantic + npt, 1)
    packetizer = Packetizer()
    result = bytearray()
    inserted = False
    next_section = 0
    interval = max(1, len(packets) // 2)
    sections_per_packet = max(1, (len(carousel) + interval - 1) // interval)
    event_inserted = False
    for packet in packets:
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == pmt_pid:
            value = psi(packet)
            if not value or value[0] != 2:
                raise ValueError('multi-packet PMT bases are not supported by this generator')
            value = bytearray(value[:-4])
            if b'\x52\x01\x40' in value:
                raise ValueError('base already contains the fixture component')
            value += bytes([0x0d, 0xe1, 0x50, 0xf0, 10, 0x52, 1, 0x40, 0xfd, 5, 0, 7, 0x1f, 0xf8, 0])
            size = len(value) + 1
            value[1:3] = bytes([0xb0 | (size >> 8), size & 255])
            value += checksum(value, 32, 0x04c11db7, 0xffffffff)
            result += packetizer.packets(pmt_pid, value)
            if not inserted:
                result += packetizer.packets(0x24, bit)
                inserted = True
        else:
            result += packet
        if inserted:
            for _ in range(sections_per_packet):
                if next_section == len(carousel):
                    break
                result += packetizer.packets(0x150, carousel[next_section])
                next_section += 1
            if next_section == len(carousel) and not event_inserted:
                result += packetizer.packets(0x150, event)
                event_inserted = True
    if next_section != len(carousel):
        raise ValueError('base does not have enough packets after its PMT')
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(result)
    report = dict(schema=1, sourceSHA256=hashlib.sha256(data).hexdigest(),
                  inputSHA256=hashlib.sha256(result).hexdigest(), serviceID=service,
                  moduleCount=modules, resourceCount=modules * files, expected=expected,
                  semanticEvents=1, nptReferences=1, preservesOriginalAVPackets=True)
    output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--modules', type=int, default=128)
    parser.add_argument('--files', type=int, default=16)
    parser.add_argument('--body-bytes', type=int, default=1024)
    parser.add_argument('--minimal', action='store_true')
    args = parser.parse_args()
    if not 1 <= args.modules <= 256 or not 1 <= args.files <= 1024 or not 1 <= args.body_bytes <= 4 * 1024 * 1024:
        parser.error('module/file/body limits exceeded')
    try:
        report = generate(args.base, args.output, args.modules, args.files, args.body_bytes, args.minimal)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(json.dumps({key: report[key] for key in ['moduleCount', 'resourceCount', 'inputSHA256']}))


if __name__ == '__main__':
    main()
