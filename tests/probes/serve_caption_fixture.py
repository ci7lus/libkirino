#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Pace a synthetic TS fixture as live HTTP, advancing PCR/PES time on each loop."""
import argparse
import http.server
import json
from pathlib import Path
import threading
import time


def payload_start(packet):
    return 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)


def pcr(packet):
    if not (packet[3] & 0x20 and packet[4] >= 7 and packet[5] & 0x10):
        return None
    b = packet[6:12]
    return (b[0] << 25) | (b[1] << 17) | (b[2] << 9) | (b[3] << 1) | (b[4] >> 7)


def shifted(original, ticks, counters):
    packet = bytearray(original)
    pid = ((packet[1] & 31) << 8) | packet[2]
    count = counters.get(pid, 0)
    if packet[3] & 0x10:
        packet[3] = (packet[3] & 0xf0) | count
        counters[pid] = (count + 1) & 15
    else:
        packet[3] = (packet[3] & 0xf0) | ((count - 1) & 15)
    clock = pcr(packet)
    if clock is not None:
        base = (clock + ticks) & ((1 << 33) - 1)
        packet[6:11] = bytes([base >> 25, (base >> 17) & 255,
                              (base >> 9) & 255, (base >> 1) & 255,
                              ((base & 1) << 7) | (packet[10] & 0x7f)])
    start = payload_start(packet)
    if (packet[1] & 0x40 and start + 14 <= 188
            and packet[start:start + 3] == b'\x00\x00\x01'
            and packet[start + 3] != 0xbf and packet[start + 7] & 0x80):
        for offset in [start + 9] + ([start + 14] if packet[start + 7] & 0x40 else []):
            b = packet[offset:offset + 5]
            if len(b) != 5:
                raise ValueError('split PES timestamp is unsupported in this synthetic server')
            value = (((b[0] & 14) << 29) | (b[1] << 22) | ((b[2] & 254) << 14)
                     | (b[3] << 7) | (b[4] >> 1))
            value = (value + ticks) & ((1 << 33) - 1)
            packet[offset:offset + 5] = bytes([
                (b[0] & 0xf0) | ((value >> 29) & 14) | 1, (value >> 22) & 255,
                ((value >> 14) & 254) | 1, (value >> 7) & 255, ((value << 1) & 254) | 1])
    return packet


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fixture', required=True, type=Path)
    parser.add_argument('--report', required=True, type=Path)
    parser.add_argument('--port', type=int, default=0)
    parser.add_argument('--loop-seconds', type=float, default=12.032)
    args = parser.parse_args()
    data = args.fixture.read_bytes()
    if not data or len(data) % 188 or not 0 < args.loop_seconds <= 86400:
        raise ValueError('complete synthetic TS packets and a finite positive loop duration required')
    packets = [data[n:n + 188] for n in range(0, len(data), 188)]
    clocks = [value for packet in packets if (value := pcr(packet)) is not None]
    if not clocks or (clocks[-1] - clocks[0]) / 90000 >= args.loop_seconds:
        raise ValueError('loop duration must exceed the fixture PCR span')
    lock = threading.Lock()
    state = {'connections': 0, 'active': 0, 'peerCloses': 0, 'loops': 0, 'bytes': 0,
             'loopSeconds': args.loop_seconds, 'timestampMode': 'continuous-PCR-PES'}

    def save():
        args.report.parent.mkdir(parents=True, exist_ok=True)
        temporary = args.report.with_suffix('.tmp')
        temporary.write_text(json.dumps(state, indent=2) + '\n')
        temporary.replace(args.report)

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            with lock:
                state['connections'] += 1; state['active'] += 1; save()
            self.send_response(200)
            self.send_header('Content-Type', 'video/mp2t')
            self.send_header('Connection', 'close')
            self.end_headers()
            counters, cycle = {}, 0
            started = time.monotonic()
            try:
                while True:
                    ticks = round(cycle * args.loop_seconds * 90000)
                    for packet in packets:
                        clock = pcr(packet)
                        if clock is not None:
                            delay = started + (clock - clocks[0] + ticks) / 90000 - time.monotonic()
                            if delay > 0:
                                time.sleep(delay)
                            self.wfile.flush()
                        self.wfile.write(shifted(packet, ticks, counters))
                    cycle += 1
                    with lock:
                        state['loops'] += 1; state['bytes'] += len(data); save()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                with lock:
                    state['active'] -= 1; state['peerCloses'] += 1; save()

        def log_message(self, *_):
            pass

    server = http.server.ThreadingHTTPServer(('127.0.0.1', args.port), Handler)
    print(server.server_port, flush=True)
    server.serve_forever()


if __name__ == '__main__':
    main()
