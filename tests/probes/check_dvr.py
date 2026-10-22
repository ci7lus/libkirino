#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Validate stored original TS packets independently of the writer."""
import argparse
import json
from pathlib import Path
from collections import Counter


def packet_hash(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f'{value:016x}'


def normalize(data):
    for stride, prefix in [(188, 0), (192, 4), (204, 0)]:
        if len(data) >= stride * 3 and all(data[prefix + n * stride] == 0x47 for n in range(3)):
            packets = [data[at + prefix:at + prefix + 188] for at in range(0, len(data) - stride + 1, stride)]
            if all(len(packet) == 188 and packet[0] == 0x47 for packet in packets):
                return b''.join(packets)
    raise ValueError('unrecognized original transport framing')


def sections(data, pid):
    pending = bytearray()
    for at in range(0, len(data), 188):
        packet = data[at:at + 188]
        if ((packet[1] & 31) << 8 | packet[2]) != pid or not packet[3] & 16:
            continue
        start = 5 + packet[4] if packet[3] & 32 else 4
        if start >= 188:
            continue
        payload = packet[start:]
        if packet[1] & 64:
            pointer = payload[0]
            if pending:
                pending.extend(payload[1:1 + pointer])
                if len(pending) >= 3:
                    size = 3 + ((pending[1] & 15) << 8 | pending[2])
                    if len(pending) >= size:
                        yield bytes(pending[:size])
            pending.clear()
            payload = payload[1 + pointer:]
        pending.extend(payload)
        while len(pending) >= 3 and pending[0] != 255:
            size = 3 + ((pending[1] & 15) << 8 | pending[2])
            if size > 4096:
                raise ValueError('invalid PSI section length')
            if len(pending) < size:
                break
            yield bytes(pending[:size])
            del pending[:size]
        if pending and pending[0] == 255:
            pending.clear()


def check_bootstrap(data, service):
    pmt_pids = set()
    for pat in sections(data, 0):
        if pat[0] != 0 or len(pat) < 12:
            continue
        for at in range(8, len(pat) - 4, 4):
            if int.from_bytes(pat[at:at + 2], 'big') == service:
                pmt_pids.add((pat[at + 2] & 31) << 8 | pat[at + 3])
    if not pmt_pids:
        raise ValueError('saved bootstrap lacks target PAT')
    packet_pids = Counter((data[at + 1] & 31) << 8 | data[at + 2] for at in range(0, len(data), 188))
    for pid in pmt_pids:
        for pmt in sections(data, pid):
            if pmt[0] != 2 or len(pmt) < 16 or int.from_bytes(pmt[3:5], 'big') != service:
                continue
            pcr = (pmt[8] & 31) << 8 | pmt[9]
            at = 12 + ((pmt[10] & 15) << 8 | pmt[11])
            streams = []
            while at + 5 <= len(pmt) - 4:
                streams.append((pmt[at + 1] & 31) << 8 | pmt[at + 2])
                at += 5 + ((pmt[at + 3] & 15) << 8 | pmt[at + 4])
            if pcr in packet_pids and streams and any(track in packet_pids for track in streams):
                return
    raise ValueError('saved bootstrap lacks target PMT/PCR/media packets')


def validate(report, original, saved, require_bootstrap=True):
    def require(condition, message):
        if not condition:
            raise ValueError(message)
    require(report.get('status') == 'completed' and report.get('job_end') in (0, 1), 'job did not complete')
    require(not report.get('partial_file') and report.get('flush_completed') and report.get('close_completed'), 'incomplete file finalization')
    require(all(report.get(key) == 0 for key in ['io_errno', 'flush_errno', 'close_errno', 'sync_errno']), 'I/O failure reported')
    require(report.get('bootstrap_reason') == 0 and report.get('dvr_id', 0) > 0, 'unproven archive bootstrap')
    require(report.get('source', 0) > 0 and report.get('source') == report.get('request_source') == report.get('result_source'), 'source identity mismatch')
    require(0 < report.get('peak_bytes', 0) <= report.get('max_total_bytes', 0), 'budget exceeded or zero work')
    require(len(saved) > 0 and len(saved) % 188 == 0, 'saved file is empty or unaligned')
    require(all(saved[at] == 0x47 for at in range(0, len(saved), 188)), 'invalid TS sync')
    require(report.get('file_size') == len(saved) == report.get('complete_packet_bytes'), 'file size mismatch')
    require(report.get('packet_count') == len(saved) // 188, 'packet count mismatch')
    begin, end = report.get('saved_begin', -1), report.get('saved_end', -1)
    require(isinstance(begin, int) and isinstance(end, int) and begin >= 0 and begin % 188 == 0 and end % 188 == 0, 'invalid packet interval')
    normalized = normalize(original)
    require(end <= len(normalized) and end - begin == len(saved), 'invalid saved interval')
    require(saved == normalized[begin:end], 'original packet sequence differs')
    require(report.get('packet_hash_fnv1a64') == packet_hash(saved), 'packet hash mismatch')
    expected = Counter((normalized[at + 1] & 31) << 8 | normalized[at + 2] for at in range(begin, end, 188))
    actual = Counter((saved[at + 1] & 31) << 8 | saved[at + 2] for at in range(0, len(saved), 188))
    require(expected == actual, 'per-PID packet counts differ')
    if require_bootstrap:
        check_bootstrap(saved, report['ts_service_id'])
    return {'packets': len(saved) // 188, 'pids': dict(actual), 'original_sequence_equal': True,
            'sha256': __import__('hashlib').sha256(saved).hexdigest()}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--original', type=Path, required=True)
    parser.add_argument('--saved', type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(validate(json.loads(args.report.read_text()), args.original.read_bytes(), args.saved.read_bytes()), sort_keys=True))
    except (ValueError, KeyError, OSError) as error:
        parser.exit(1, f'DVR validation failed: {error}\n')


if __name__ == '__main__':
    main()
