#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Measure manual commercial skip against labelled breaks.

Usage:
  measure_commercial_skip.py <corpus.json> --manual --report <dir>
      --driver <playback-probe binary> [--open-delay SECONDS]
      [--efforts economical,thorough] [--parallel N] [--only name,name]
  measure_commercial_skip.py <corpus.json> --manual --report <dir> --rescore

--rescore scores the plan, driver report, and request log already saved in the
report directory, and runs nothing. It cannot see a driver's exit status.

The exit status is non-zero when a run is incomplete or a press was excluded.

The corpus file is not part of the repository. It names, for each recording,
either a local path or a video id expanded through the corpus's URL template,
and the labelled breaks. An access credential, if any, is read from the file
named by the corpus and is sent only to the host of that template.

Each recording is reached through a local forwarding server, which counts
requests and bytes. A probe is a bounded GET. A window is reported without a
PMT when no TS packet in the bytes served carries a PMT section.
"""
import argparse
import collections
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


STALL_TOLERANCE_SECONDS = 1.0
LONG_COMMERCIAL_LEFT_SECONDS = 1.5
ABNORMAL_OUTCOMES = ('cancelled', 'sourceChanged')

FIELD_NOTES = {
    'scope': 'Statistics cover scored presses only. A press is excluded when it failed, stalled, or belongs to an '
             'incomplete run; excluded_by_reason counts them.',
    'failed': 'The driver recorded a failure, reported no outcome, landed with no target, or the skip was cancelled '
              'or saw a changed source although nothing in the run asked for that.',
    'stalled': f'Playback was more than {STALL_TOLERANCE_SECONDS} s from the planned press position when skip was pressed.',
    'landed': 'Denominator of ends_within_one_second, the program_lost fields, the commercial_left fields, '
              'landings_leaving_over_1_5_s, and the first-frame and time-to-first-frame fields.',
    'break_presses_scored': 'Denominator of landed, no_landing, continued_into_program, the reads fields, and the share fields.',
    'program_presses_scored': 'Denominator of program_presses_moved.',
    'windows_total': 'Bounded reads of all scored presses, break and program; denominator of windows_without_pmt.',
    'ends_within_one_second': 'Landings within 1 s of the labelled end minus the 0.5 s landing margin.',
    'landed_after_read_failure': 'Landings with reason readFailed. They stay in landed, because the skip did land.',
    'first_frame_minus_target_signed_median': 'Signed seconds; negative means the frame is before the target.',
    'first_frame_minus_target_absolute_max': 'Largest absolute difference, in seconds.',
    'landed_without_displayed_frame': 'Landings with no displayed frame; they are absent from the first-frame statistics.',
    'p90': 'The value at index int(0.9 * (n - 1)) of the sorted values.',
}


def median(values):
    values = [v for v in values if v is not None]
    return statistics.median(values) if values else None


def largest(values):
    values = [v for v in values if v is not None]
    return max(values) if values else None


def percentile_90(values):
    values = sorted(v for v in values if v is not None)
    return values[int(0.9 * (len(values) - 1))] if values else None


def plan_presses(recording, limit=0):
    presses = []
    for item in recording.get('breaks', []):
        presses.append(dict(id=item['id'], kind='break', playFrom=max(0.0, item['start'] - 12), press=item['start'] + 20))
    for index, press in enumerate(recording.get('program_presses', [])):
        presses.append(dict(id=f'p{index}', kind='program', playFrom=max(0.0, press - 30), press=press))
    return presses[:limit] if limit else presses


def load_report(path):
    try:
        return json.loads(path.read_text())
    except FileNotFoundError:
        return dict(status='no report', presses=[])
    except ValueError:
        return dict(status='invalid report', presses=[])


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
    presses = plan_presses(recording, args.limit)
    plan = dict(url=f'http://127.0.0.1:{server.server_address[1]}/source', effort=effort, window=2.0, presses=presses)
    plan_path = output / f'{recording["name"]}-{effort}.plan.json'
    plan_path.write_text(json.dumps(plan))
    report_path = output / f'{recording["name"]}-{effort}.driver.json'
    report_path.unlink(missing_ok=True)
    driver_exit, timed_out = None, False
    try:
        with (output / f'{recording["name"]}-{effort}.stderr').open('w') as stderr:
            done = subprocess.run([args.driver, '--scenario', 'commercial-skip', '--fixture', str(plan_path),
                                   '--duration', '1', '--report', str(report_path)],
                                  stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=stderr, timeout=args.timeout)
        driver_exit = done.returncode
    except subprocess.TimeoutExpired:
        timed_out = True
    finally:
        server.shutdown()
        server.server_close()
    with server.lock:
        log = list(server.log)
    (output / f'{recording["name"]}-{effort}.requests.json').write_text(json.dumps(log))
    return score_run(recording, effort, load_report(report_path), log, presses, driver_exit, timed_out)


def rescore_recording(recording, effort, output):
    """Score a finished run from its saved plan, driver report, and request log."""
    plan = load_report(output / f'{recording["name"]}-{effort}.plan.json')
    report = load_report(output / f'{recording["name"]}-{effort}.driver.json')
    requests = output / f'{recording["name"]}-{effort}.requests.json'
    log = json.loads(requests.read_text()) if requests.exists() else []
    result = score_run(recording, effort, report, log, plan.get('presses', []), None, False, exit_known=False)
    if not requests.exists():
        result['problems'].append('request log missing')
        exclude_rows(result['rows'])
    return result


def exclude_rows(rows):
    for row in rows:
        row['excluded'] = row['excluded'] or 'incomplete run'


def score_run(recording, effort, report, log, planned, driver_exit, timed_out, exit_known=True):
    status = 'timeout' if timed_out else report.get('status')
    reported = report.get('presses', [])
    problems = []
    if timed_out:
        problems.append('driver timed out')
    elif exit_known and driver_exit != 0:
        problems.append(f'driver exit {driver_exit}')
    if status != 'completed':
        problems.append(f'status {status}')
    missing = [p['id'] for p in planned if p['id'] not in {r['id'] for r in reported}]
    if missing or len(reported) != len(planned):
        problems.append(f'{len(reported)} of {len(planned)} planned presses reported, missing {missing}')
    if not planned:
        problems.append('no presses planned')
    breaks = {item['id']: item for item in recording.get('breaks', [])}
    rate = recording.get('size', 0) / recording['duration'] if recording.get('duration') else None
    rows = [score_press(row, breaks.get(row['id']), rate, log, recording['name'], effort, recording.get('category'))
            for row in reported]
    if problems:
        exclude_rows(rows)
    return dict(driver_exit=driver_exit, status=status, failure=report.get('failure'), planned_presses=len(planned),
                reported_presses=len(reported), problems=problems, rows=rows)


def failure_kind(row, target):
    if row.get('failure'):
        return 'driver error'
    if row['outcome'] == 'none':
        return 'no outcome'
    if row['outcome'] == 'skipped' and target is None:
        return 'landing failed'
    if row['outcome'] in ABNORMAL_OUTCOMES:
        return row['outcome']
    return None


def score_press(row, label, rate, log, name, effort, category=None):
    target = row.get('targetElapsed')
    end_wall = row.get('wallFirstFrame') or row.get('wallResult') or row.get('wallStart')
    probes = [r for r in log if r['body'] and r['bounded'] and row['wallStart'] <= r['t_start'] <= row['wallResult']]
    others = [r for r in log if r['body'] and not r['bounded'] and row['wallStart'] <= r['t_start'] <= end_wall]
    press = row.get('pressElapsed')
    requested = row.get('requestedElapsed')
    failure = failure_kind(row, target)
    stalled = press is None or requested is None or abs(press - requested) > STALL_TOLERANCE_SECONDS
    result = dict(recording=name, category=category, effort=effort, id=row['id'], kind=row['kind'],
                  outcome=row['outcome'], reason=row.get('reason'), press=press, requested_press=requested, target=target,
                  reads=len(probes), probe_bytes=sum(r['bytes'] for r in probes),
                  windows_without_pmt=sum(1 for r in probes if r['has_pmt'] is False),
                  other_requests=len(others), other_bytes=sum(r['bytes'] for r in others),
                  time_to_result=row.get('timeToResult'), time_to_first_frame=row.get('timeToFirstFrame'),
                  first_frame_against_target=row.get('firstDisplayedAgainstTarget'),
                  failure=row.get('failure'), failure_kind=failure, stalled=stalled,
                  excluded='failed' if failure else 'stalled' if stalled else None)
    moved = target is not None
    result['moved'] = moved
    if label is not None:
        start, end = label['start'], label['end']
        result['label_start'] = start
        result['label_end'] = end
        result['continued_into_program'] = bool(moved and target > end + 0.5)
        result['program_lost'] = max(0.0, target - end) if moved else 0.0
        reference = target if moved else (press if press is not None else start + 20)
        result['commercial_left'] = max(0.0, end - reference)
        if rate and press is not None:
            result['continuous_bytes'] = max(0.0, (end - press) * rate)
    else:
        result['program_moved_by'] = (target - (press or 0.0)) if moved else 0.0
    return result


def outcome_name(row):
    return f'{row["outcome"]}/{row["reason"]}' if row.get('reason') else row['outcome']


def walk_entries(rows, *fields):
    return [dict(recording=r['recording'], effort=r['effort'], id=r['id'], **{f: r.get(f) for f in fields}) for r in rows]


def summarize(rows, label, categories=True):
    scored = [r for r in rows if not r['excluded']]
    breaks = [r for r in scored if r['kind'] == 'break']
    program = [r for r in scored if r['kind'] == 'program']
    moved = [r for r in breaks if r['moved']]
    continued = [r for r in breaks if r.get('continued_into_program')]
    long_left = [r for r in moved if r['commercial_left'] > LONG_COMMERCIAL_LEFT_SECONDS]
    no_landing = [r for r in breaks if not r['moved']]
    shares = [r['probe_bytes'] / r['continuous_bytes'] for r in breaks if r.get('continuous_bytes')]
    signed = [r['first_frame_against_target'] for r in moved]
    frames = [r['time_to_first_frame'] for r in moved]
    program_moved = [r for r in program if r['moved']]
    result = dict(label=label, presses_total=len(rows), presses_scored=len(scored),
                  excluded_by_reason=dict(collections.Counter(r['excluded'] for r in rows if r['excluded'])),
                  failures_by_kind=dict(collections.Counter(r['failure_kind'] for r in rows if r['failure_kind'])),
                  stalled_presses=sum(1 for r in rows if r['stalled']),
                  outcomes=dict(collections.Counter(outcome_name(r) for r in rows)),
                  break_presses_scored=len(breaks), landed=len(moved), no_landing=len(no_landing),
                  landed_after_read_failure=sum(1 for r in moved if r['reason'] == 'readFailed'),
                  ends_within_one_second=sum(1 for r in moved if abs(r['target'] - (r['label_end'] - 0.5)) <= 1.0),
                  continued_into_program=len(continued),
                  program_lost_median_landed=median([r['program_lost'] for r in moved]),
                  program_lost_median_when_continued=median([r['program_lost'] for r in continued]),
                  program_lost_max=largest([r['program_lost'] for r in moved]),
                  commercial_left_median=median([r['commercial_left'] for r in moved]),
                  commercial_left_p90=percentile_90([r['commercial_left'] for r in moved]),
                  commercial_left_max=largest([r['commercial_left'] for r in moved]),
                  landings_leaving_over_1_5_s=len(long_left),
                  commercial_left_median_no_landing=median([r['commercial_left'] for r in no_landing]),
                  reads_median=median([r['reads'] for r in breaks]), reads_max=largest([r['reads'] for r in breaks]),
                  probe_bytes_median=median([r['probe_bytes'] for r in breaks]),
                  probe_bytes_total=sum(r['probe_bytes'] for r in breaks),
                  continuous_bytes_total=sum(r.get('continuous_bytes', 0.0) for r in breaks),
                  share_of_continuous_median=median(shares), share_of_continuous_max=largest(shares),
                  other_requests_median=median([r['other_requests'] for r in breaks]),
                  windows_without_pmt=sum(r['windows_without_pmt'] for r in scored),
                  windows_total=sum(r['reads'] for r in scored),
                  first_frame_minus_target_signed_median=median(signed),
                  first_frame_minus_target_absolute_max=largest([abs(v) for v in signed if v is not None]),
                  landed_without_displayed_frame=sum(1 for v in frames if v is None),
                  time_to_first_frame_median=median(frames), time_to_first_frame_p90=percentile_90(frames),
                  time_to_first_frame_max=largest(frames),
                  program_presses_scored=len(program), program_presses_moved=len(program_moved),
                  program_moved_by_median=median([r['program_moved_by'] for r in program_moved]),
                  program_moved_by_max=largest([r['program_moved_by'] for r in program_moved]))
    if categories:
        names = sorted({r['category'] or 'uncategorized' for r in rows})
        result['by_category'] = {name: summarize([r for r in rows if (r['category'] or 'uncategorized') == name], name, False)
                                 for name in names}
        result['walks'] = dict(continued_into_program=walk_entries(continued, 'label_end', 'target', 'program_lost', 'reason'),
                               leaving_over_1_5_s=walk_entries(long_left, 'label_end', 'target', 'commercial_left', 'reason'),
                               no_landing=walk_entries(no_landing, 'label_end', 'press', 'outcome', 'commercial_left'),
                               program_presses_moved=walk_entries(program_moved, 'press', 'target', 'program_moved_by', 'reason'))
    return result


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument('corpus')
    parser.add_argument('--manual', action='store_true', help='measure manual skip, the only mode built so far')
    parser.add_argument('--report', required=True)
    parser.add_argument('--driver')
    parser.add_argument('--rescore', action='store_true', help='score the saved logs in --report; run nothing')
    parser.add_argument('--efforts', default='economical,thorough')
    parser.add_argument('--open-delay', type=float, default=0.0)
    parser.add_argument('--parallel', type=int, default=1)
    parser.add_argument('--only', default='')
    parser.add_argument('--limit', type=int, default=0)
    parser.add_argument('--tag', default='')
    parser.add_argument('--timeout', type=float, default=7200)
    args = parser.parse_args(argv)
    if not args.manual:
        parser.error('only manual skip can be measured so far; pass --manual')
    if not args.rescore and not args.driver:
        parser.error('--driver is required unless --rescore is given')
    corpus = json.loads(pathlib.Path(args.corpus).read_text())
    output = pathlib.Path(args.report)
    output.mkdir(parents=True, exist_ok=True)
    recordings = corpus['recordings']
    if args.only:
        chosen = set(args.only.split(','))
        recordings = [r for r in recordings if r['name'] in chosen]
    efforts = args.efforts.split(',')
    runs = [(r, e) for r in recordings for e in efforts]
    results = {}
    lock = threading.Lock()

    def work():
        while True:
            with lock:
                if not runs:
                    return
                recording, effort = runs.pop(0)
            try:
                if args.rescore:
                    result = rescore_recording(recording, effort, output)
                else:
                    result = run_recording(recording, corpus, args, effort, output)
            except Exception as error:
                result = dict(driver_exit=None, status='error', failure=type(error).__name__,
                              planned_presses=len(plan_presses(recording, args.limit)), reported_presses=0,
                              problems=[f'measurement error {type(error).__name__}'], rows=[])
            with lock:
                results[(recording['name'], effort)] = result

    threads = [threading.Thread(target=work) for _ in range(args.parallel)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    tag = args.tag or ('rescore' if args.rescore else 'open%g' % args.open_delay if args.open_delay else 'direct')
    all_rows = [row for result in results.values() for row in result['rows']]
    summaries = [summarize([r for r in all_rows if r['effort'] == effort], f'{tag} {effort}') for effort in efforts]
    run_fields = ('driver_exit', 'status', 'failure', 'planned_presses', 'reported_presses', 'problems')
    run_reports = {f'{k[0]}/{k[1]}': {field: v[field] for field in run_fields} for k, v in results.items()}
    incomplete = {name: run['problems'] for name, run in run_reports.items() if run['problems']}
    excluded = sum(1 for r in all_rows if r['excluded'])
    summary_path = output / f'summary-{tag}.json'
    summary_path.write_text(json.dumps(dict(mode='manual', field_notes=FIELD_NOTES, summaries=summaries, incomplete_runs=incomplete,
                                            presses_excluded=excluded, runs=run_reports, rows=all_rows), indent=1))
    print(json.dumps(dict(field_notes=FIELD_NOTES, summaries=summaries), indent=1))
    print('details in', summary_path)
    for name, problems in incomplete.items():
        print(f'INCOMPLETE {name}: ' + '; '.join(problems), file=sys.stderr)
    if excluded:
        print(f'EXCLUDED {excluded} presses; see excluded_by_reason', file=sys.stderr)
    return 1 if incomplete or excluded else 0


if __name__ == '__main__':
    sys.exit(main())
