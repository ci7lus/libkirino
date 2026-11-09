#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Measure manual commercial skip against labelled breaks.

Usage:
  measure_commercial_skip.py <corpus.json> --manual --report <dir>
      --driver <playback-probe binary> [--open-delay SECONDS]
      [--efforts economical,thorough] [--parallel N] [--only name,name]

The corpus file is not part of the repository. It names, for each recording,
either a local path or a video id expanded through the corpus's URL template,
and the labelled breaks. An access credential, if any, is read from the file
named by the corpus and is sent only to the host of that template.

Each recording is reached through a local forwarding server, which counts
requests and bytes. A probe is a bounded GET. A window is reported without a
PMT when no TS packet in the bytes served carries a PMT section.
"""
import argparse
import http.client
import http.server
import json
import os
import pathlib
import socketserver
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

CHUNK = 256 * 1024
RATE_LIMIT_DEFAULT = 40 * 1024 * 1024


def scan_ts(data):
    """Return (has_pat, has_pmt) for bytes that may start mid-packet."""
    start = -1
    for i in range(min(len(data), 1024)):
        if data[i] == 0x47 and i + 188 < len(data) and data[i + 188] == 0x47:
            start = i
            break
    if start < 0:
        return False, False
    has_pat = has_pmt = False
    for offset in range(start, len(data) - 187, 188):
        packet = data[offset:offset + 188]
        if packet[0] != 0x47 or not packet[1] & 0x40:
            continue
        pid = ((packet[1] & 0x1f) << 8) | packet[2]
        control = (packet[3] >> 4) & 3
        cursor = 4
        if control in (2, 3):
            cursor += 1 + packet[4]
        if control == 2 or cursor >= 188:
            continue
        cursor += 1 + packet[cursor]
        if cursor + 1 >= 188:
            continue
        table = packet[cursor]
        syntax = packet[cursor + 1] & 0x80
        if pid == 0 and table == 0 and syntax:
            has_pat = True
        elif table == 2 and syntax:
            has_pmt = True
    return has_pat, has_pmt


class Forwarder(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def setup(self):
        super().setup()
        self.upstream = None

    def finish(self):
        try:
            if self.upstream:
                self.upstream.close()
        finally:
            super().finish()

    def do_HEAD(self):
        self.forward(False)

    def do_GET(self):
        self.forward(True)

    def upstream_connection(self):
        origin = self.server.origin
        if self.upstream is None:
            kind = http.client.HTTPSConnection if origin.scheme == 'https' else http.client.HTTPConnection
            self.upstream = kind(origin.hostname, origin.port, timeout=60)
        return self.upstream

    def forward(self, body):
        server = self.server
        if server.open_delay:
            time.sleep(server.open_delay)
        started = time.time()
        rng = self.headers.get('Range')
        bounded, begin, end = parse_range(rng)
        if server.local_file:
            status, headers, stream, close = open_file(server.local_file, rng)
            reuse = True
        else:
            connection = self.upstream_connection()
            headers = {'Accept-Encoding': 'identity', 'User-Agent': 'libkirino-measure'}
            if rng:
                headers['Range'] = rng
            if server.token:
                headers['Authorization'] = 'Bearer ' + server.token
            try:
                connection.request('GET' if body else 'HEAD', server.origin_path, headers=headers)
                response = connection.getresponse()
            except (OSError, http.client.HTTPException):
                connection.close()
                self.upstream = None
                connection = self.upstream_connection()
                connection.request('GET' if body else 'HEAD', server.origin_path, headers=headers)
                response = connection.getresponse()
            status, stream, close = response.status, response, response.close
            headers = {k: v for k, v in response.getheaders()
                       if k.lower() in ('content-length', 'content-range', 'accept-ranges', 'etag',
                                        'last-modified', 'content-type')}
            reuse = response.will_close is False
        first = time.time()
        self.send_response(status)
        for key, value in headers.items():
            self.send_header(key, value)
        if not reuse:
            self.send_header('Connection', 'close')
            self.close_connection = True
        self.end_headers()
        sent = 0
        aborted = False
        window = bytearray() if body and bounded else None
        limit = server.rate_limit
        tick = time.time()
        allowance = 0.0
        try:
            while body:
                chunk = stream.read(CHUNK)
                if not chunk:
                    break
                if limit:
                    now = time.time()
                    allowance = min(limit, allowance + (now - tick) * limit)
                    tick = now
                    if allowance < len(chunk):
                        time.sleep((len(chunk) - allowance) / limit)
                        tick = time.time()
                        allowance = 0.0
                    else:
                        allowance -= len(chunk)
                self.wfile.write(chunk)
                sent += len(chunk)
                if window is not None:
                    window.extend(chunk)
        except (BrokenPipeError, ConnectionResetError, OSError):
            aborted = True
            self.close_connection = True
            if not server.local_file:
                connection.close()
                self.upstream = None
        finally:
            close()
        has_pat, has_pmt = scan_ts(bytes(window)) if window is not None else (None, None)
        with server.lock:
            server.log.append(dict(t_start=started, t_first=first, t_end=time.time(), body=body, status=status,
                                   range_begin=begin, range_end=end, bounded=bounded, bytes=sent, aborted=aborted,
                                   has_pat=has_pat, has_pmt=has_pmt))


def parse_range(value):
    if not value or not value.startswith('bytes='):
        return False, None, None
    first, _, last = value[6:].partition('-')
    begin = int(first) if first else None
    end = int(last) if last else None
    return end is not None, begin, end


def open_file(path, rng):
    size = os.path.getsize(path)
    bounded, begin, end = parse_range(rng)
    begin = begin or 0
    end = size - 1 if end is None else min(end, size - 1)
    handle = open(path, 'rb')
    handle.seek(begin)
    remaining = end - begin + 1

    class Reader:
        def read(self, count):
            nonlocal remaining
            chunk = handle.read(min(count, remaining))
            remaining -= len(chunk)
            return chunk

    headers = {'Content-Length': str(remaining), 'Accept-Ranges': 'bytes', 'Content-Type': 'video/mp2t'}
    if rng:
        headers['Content-Range'] = f'bytes {begin}-{end}/{size}'
    return (206 if rng else 200), headers, Reader(), handle.close


class ForwardServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    request_queue_size = 64

    def __init__(self, origin, path, local_file, token, rate_limit, open_delay):
        super().__init__(('127.0.0.1', 0), Forwarder)
        self.origin = origin
        self.origin_path = path
        self.local_file = local_file
        self.token = token
        self.rate_limit = rate_limit
        self.open_delay = open_delay
        self.lock = threading.Lock()
        self.log = []


def median(values):
    values = [v for v in values if v is not None]
    return statistics.median(values) if values else None


def largest(values):
    values = [v for v in values if v is not None]
    return max(values) if values else None


def run_recording(recording, corpus, args, effort, output):
    token = None
    if recording.get('video_id') is not None:
        template = corpus['url_template']
        target = urllib.parse.urlparse(template.format(id=recording['video_id']))
        path = target.path + ('?' + target.query if target.query else '')
        if corpus.get('auth_token_file'):
            token = pathlib.Path(corpus['auth_token_file']).read_text().strip()
            if token.lower().startswith('bearer '):
                token = token[7:].strip()
        origin = target
    else:
        origin, path = None, None
    limit = int(corpus.get('rate_limit_mib', 40)) * 1024 * 1024 if origin else None
    server = ForwardServer(origin, path, recording.get('file'), token, limit, args.open_delay)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    presses = []
    for item in recording.get('breaks', []):
        presses.append(dict(id=item['id'], kind='break', playFrom=max(0.0, item['start'] - 12), press=item['start'] + 20))
    for index, press in enumerate(recording.get('program_presses', [])):
        presses.append(dict(id=f'p{index}', kind='program', playFrom=max(0.0, press - 30), press=press))
    if args.limit:
        presses = presses[:args.limit]
    plan = dict(url=f'http://127.0.0.1:{server.server_address[1]}/source', effort=effort, window=2.0, presses=presses)
    plan_path = output / f'{recording["name"]}-{effort}.plan.json'
    plan_path.write_text(json.dumps(plan))
    report_path = output / f'{recording["name"]}-{effort}.driver.json'
    env = dict(os.environ)
    done = subprocess.run([args.driver, '--scenario', 'commercial-skip', '--fixture', str(plan_path),
                           '--duration', '1', '--report', str(report_path)],
                          stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                          stderr=(output / f'{recording["name"]}-{effort}.stderr').open('w'), env=env, timeout=args.timeout)
    server.shutdown()
    with server.lock:
        log = list(server.log)
    (output / f'{recording["name"]}-{effort}.requests.json').write_text(json.dumps(log))
    report = json.loads(report_path.read_text()) if report_path.exists() else dict(status='no report', presses=[])
    rows = []
    breaks = {item['id']: item for item in recording.get('breaks', [])}
    rate = recording.get('size', 0) / recording.get('duration', 1) if recording.get('duration') else None
    for row in report.get('presses', []):
        rows.append(score_press(row, breaks.get(row['id']), rate, log, recording['name'], effort))
    return dict(driver_exit=done.returncode, status=report.get('status'), failure=report.get('failure'), rows=rows)


def score_press(row, label, rate, log, name, effort):
    target = row.get('targetElapsed')
    end_wall = row.get('wallFirstFrame') or row.get('wallResult') or row.get('wallStart')
    probes = [r for r in log if r['body'] and r['bounded'] and row['wallStart'] <= r['t_start'] <= row['wallResult']]
    others = [r for r in log if r['body'] and not r['bounded'] and row['wallStart'] <= r['t_start'] <= end_wall]
    result = dict(recording=name, effort=effort, id=row['id'], kind=row['kind'], outcome=row['outcome'],
                  reason=row.get('reason'), press=row.get('pressElapsed'), target=target,
                  reads=len(probes), probe_bytes=sum(r['bytes'] for r in probes),
                  windows_without_pmt=sum(1 for r in probes if r['has_pmt'] is False),
                  other_requests=len(others), other_bytes=sum(r['bytes'] for r in others),
                  time_to_result=row.get('timeToResult'), time_to_first_frame=row.get('timeToFirstFrame'),
                  first_frame_against_target=row.get('firstDisplayedAgainstTarget'),
                  failure=row.get('failure'))
    if label is not None:
        start, end = label['start'], label['end']
        result['label_start'] = start
        result['label_end'] = end
        moved = target is not None
        result['moved'] = moved
        result['continued_into_program'] = bool(moved and target > end + 0.5)
        result['program_lost'] = max(0.0, target - end) if moved else 0.0
        reference = target if moved else (row.get('pressElapsed') or start + 20)
        result['commercial_left'] = max(0.0, end - reference)
        press = row.get('pressElapsed')
        if rate and press is not None:
            result['continuous_bytes'] = max(0.0, (end - press) * rate)
    else:
        result['moved'] = target is not None
        result['program_moved_by'] = (target - (row.get('pressElapsed') or 0.0)) if target is not None else 0.0
    return result


def summarize(rows, label):
    breaks = [r for r in rows if r['kind'] == 'break']
    program = [r for r in rows if r['kind'] == 'program']
    moved = [r for r in breaks if r['moved']]
    shares = [r['probe_bytes'] / r['continuous_bytes'] for r in breaks if r.get('continuous_bytes')]
    return dict(label=label, break_presses=len(breaks), moved=len(moved),
                no_landing=len(breaks) - len(moved),
                ends_within_one_second=sum(1 for r in moved if abs(r['target'] - (r['label_end'] - 0.5)) <= 1.0),
                continued_into_program=sum(1 for r in breaks if r.get('continued_into_program')),
                program_lost_median=median([r['program_lost'] for r in moved]),
                program_lost_max=largest([r['program_lost'] for r in moved]),
                commercial_left_median=median([r['commercial_left'] for r in moved]),
                commercial_left_max=largest([r['commercial_left'] for r in moved]),
                reads_median=median([r['reads'] for r in breaks]),
                probe_bytes_median=median([r['probe_bytes'] for r in breaks]),
                probe_bytes_total=sum(r['probe_bytes'] for r in breaks),
                continuous_bytes_total=sum(r.get('continuous_bytes', 0.0) for r in breaks),
                share_median=median(shares), share_max=largest(shares),
                requests_other_median=median([r['other_requests'] for r in breaks]),
                windows_without_pmt=sum(r['windows_without_pmt'] for r in rows),
                windows_total=sum(r['reads'] for r in rows),
                first_frame_against_target_median=median([r['first_frame_against_target'] for r in moved]),
                first_frame_against_target_max=largest([abs(r['first_frame_against_target']) for r in moved
                                                        if r['first_frame_against_target'] is not None]),
                time_to_first_frame_median=median([r['time_to_first_frame'] for r in moved]),
                time_to_first_frame_max=largest([r['time_to_first_frame'] for r in moved]),
                program_presses=len(program),
                program_presses_moved=sum(1 for r in program if r['moved']),
                program_moved_by_median=median([r['program_moved_by'] for r in program if r['moved']]),
                program_moved_by_max=largest([r['program_moved_by'] for r in program if r['moved']]))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('corpus')
    parser.add_argument('--manual', action='store_true')
    parser.add_argument('--report', required=True)
    parser.add_argument('--driver', required=True)
    parser.add_argument('--efforts', default='economical,thorough')
    parser.add_argument('--open-delay', type=float, default=0.0)
    parser.add_argument('--parallel', type=int, default=1)
    parser.add_argument('--only', default='')
    parser.add_argument('--limit', type=int, default=0)
    parser.add_argument('--tag', default='')
    parser.add_argument('--timeout', type=float, default=7200)
    args = parser.parse_args()
    corpus = json.loads(pathlib.Path(args.corpus).read_text())
    output = pathlib.Path(args.report)
    output.mkdir(parents=True, exist_ok=True)
    recordings = corpus['recordings']
    if args.only:
        chosen = set(args.only.split(','))
        recordings = [r for r in recordings if r['name'] in chosen]
    runs = [(r, e) for r in recordings for e in args.efforts.split(',')]
    results = {}
    lock = threading.Lock()

    def work():
        while True:
            with lock:
                if not runs:
                    return
                recording, effort = runs.pop(0)
            result = run_recording(recording, corpus, args, effort, output)
            with lock:
                results[(recording['name'], effort)] = result

    threads = [threading.Thread(target=work) for _ in range(args.parallel)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    tag = args.tag or ('open%g' % args.open_delay if args.open_delay else 'direct')
    all_rows = [row for result in results.values() for row in result['rows']]
    summaries = [summarize([r for r in all_rows if r['effort'] == effort], f'{tag} {effort}')
                 for effort in args.efforts.split(',')]
    summary_path = output / f'summary-{tag}.json'
    summary_path.write_text(json.dumps(dict(summaries=summaries, runs={f'{k[0]}/{k[1]}': {k2: v[k2] for k2 in ('driver_exit', 'status', 'failure')} for k, v in results.items()}, rows=all_rows), indent=1))
    print(json.dumps(summaries, indent=1))
    print('details in', summary_path)
    return 0


if __name__ == '__main__':
    sys.exit(main())
