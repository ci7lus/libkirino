#!/usr/bin/env python3
"""Alternate normal-UI playback runs and reject measurements without media work."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import select
import signal
import time


def validate_run(data, returncode, *, seconds, warmup, require_presentation=True):
    if returncode or data.get('status') != 'completed' or not data.get('sourceUnchanged'):
        raise ValueError('playback failed or source changed')
    rows = data.get('samples', [])
    if len(rows) < int(seconds) + 1:
        raise ValueError('insufficient measurement rows')
    for row in rows:
        if not all(isinstance(row.get(k), (int, float)) and math.isfinite(row[k])
                   for k in ('wall', 'cpuSeconds')):
            raise ValueError('nonfinite measurement')
    if any(b['wall'] <= a['wall'] or b['cpuSeconds'] < a['cpuSeconds']
           for a, b in zip(rows, rows[1:])):
        raise ValueError('measurement time reversed')
    steady = [r for r in rows if r['wall'] >= warmup]
    if len(steady) < 2 or steady[-1]['wall'] < seconds - 0.25:
        raise ValueError('short measurement')
    for row in steady:
        if (row.get('state') != 'playing' or row.get('diagnostics') != 0
                or row.get('limits') != 0 or row.get('rendererFailed')
                or (require_presentation and not row.get('videoDisplayed')) or not row.get('audioCoversClock')):
            raise ValueError('failed or unverified playback work')
        if not isinstance(row.get('clockSeconds'), (int, float)) or not math.isfinite(row['clockSeconds']):
            raise ValueError('clock unavailable')
    for before, after in zip(steady, steady[1:]):
        if any(after[k] <= before[k] for k in ('clockSeconds', 'videoFrames', 'audioSamples')):
            raise ValueError('media did not progress')
    first, last = steady[0], steady[-1]
    wall = last['wall'] - first['wall']
    if wall < seconds - warmup - 1.25:
        raise ValueError('insufficient steady duration')
    result = {'cpuPercent': (last['cpuSeconds'] - first['cpuSeconds']) / wall * 100,
            'steadySeconds': wall, 'videoFrames': last['videoFrames'] - first['videoFrames'],
            'audioSamples': last['audioSamples'] - first['audioSamples'],
            'clockAdvance': last['clockSeconds'] - first['clockSeconds'],
            'samples': len(steady), 'uiUpdates': last.get('uiUpdates'),
            'informationUpdates': last.get('informationUpdates'),
            'positionUpdates': last.get('positionUpdates')}
    for key in ('uiUpdates', 'informationUpdates', 'positionUpdates'):
        if key in first and key in last:
            result[key + 'PerSecond'] = (last[key] - first[key]) / wall
    if 'informationWork' in first and 'informationWork' in last:
        result['informationWorkPerSecond'] = {
            key: (last['informationWork'][key] - value) / wall
            for key, value in first['informationWork'].items()}
    result['presentationVerified'] = all(row.get('videoDisplayed') is True for row in steady)
    for key in ('droppedVideoFrames', 'loggerDroppedRecords', 'loggerTruncatedSamples'):
        result[key] = last[key] - first[key] if key in first and key in last else None
    return result


def summarize_pairs(runs):
    grouped = {}
    for run in runs:
        pair = grouped.setdefault(run['iteration'], {})
        if run['side'] in pair:
            raise ValueError('duplicate pair member')
        pair[run['side']] = run['cpuPercent']
    if not grouped or any(set(pair) != {'baseline', 'candidate'} for pair in grouped.values()):
        raise ValueError('incomplete paired measurements')
    differences = [pair['candidate'] - pair['baseline'] for _, pair in sorted(grouped.items())]
    median = statistics.median(differences)
    return {'pairs': len(differences), 'differencesPercentagePoints': differences,
            'medianCPUIncreasePercentagePoints': median,
            'withinTwoPercentagePoints': median <= 2}


def summarize(runs):
    values = [run['cpuPercent'] for run in runs]
    return {'runs': len(values), 'medianCPUPercent': statistics.median(values),
            'minCPUPercent': min(values), 'maxCPUPercent': max(values)}


def presentation_verified(data, warmup):
    steady = [row for row in data.get('samples', [])
              if isinstance(row.get('wall'), (int, float)) and row['wall'] >= warmup]
    return bool(steady) and all(row.get('videoDisplayed') is True for row in steady)


def summarize_comparison(runs, expected_pairs):
    valid = [run for run in runs if 'validationFailure' not in run]
    summary = {}
    for side in ('baseline', 'candidate'):
        values = [run for run in valid if run['side'] == side]
        summary[side] = summarize(values) if values else None
    complete = len(runs) == expected_pairs * 2 and len(valid) == len(runs)
    return {'summary': summary, 'status': 'completed' if complete else 'inconclusive',
            'paired': summarize_pairs(valid) if complete else None}


def digest(file):
    with file.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def artifact_hashes(app):
    return {str(p.relative_to(app)): digest(p) for p in sorted(app.rglob('*')) if p.is_file()}


def prepare_reopen_helper():
    source = Path(__file__).with_name('reopen_macos_playback.swift')
    output = source.parent.parent / '.local/build/playback-tools/reopen-playback'
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.stat().st_mtime_ns < source.stat().st_mtime_ns:
        subprocess.run(['xcrun', 'swiftc', '-swift-version', '6', '-parse-as-library', source, '-o', output], check=True)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline-app', type=Path, required=True)
    parser.add_argument('--candidate-app', type=Path, required=True)
    parser.add_argument('--fixture', type=Path, required=True)
    parser.add_argument('--runs', type=int, default=5)
    parser.add_argument('--seconds', type=int, default=30)
    parser.add_argument('--warmup', type=int, default=5)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--telemetry-only', action='store_true',
                        help='Keep missing displayed pixels unverified while measuring media telemetry')
    parser.add_argument('--diagnostic-comparison', action='store_true',
                        help='Require Debug apps with matching core image UUIDs and deinterlacer build inputs')
    args = parser.parse_args()
    if args.runs < 1 or not 0 <= args.warmup < args.seconds <= 86400:
        parser.error('require positive runs and 0 <= warmup < seconds <= 86400')
    reopen = prepare_reopen_helper()
    apps = {'baseline': args.baseline_app.resolve(), 'candidate': args.candidate_app.resolve()}
    fixture = args.fixture.resolve()
    args.report.parent.mkdir(parents=True, exist_ok=True)
    logs = args.report.parent / (args.report.stem + '-runs')
    logs.mkdir(exist_ok=True)
    hashes = {key: artifact_hashes(app) for key, app in apps.items()}
    if any(not files for files in hashes.values()):
        raise ValueError('missing app artifact')
    shared_core = {'libkirino_core.dylib', 'libkirino_analysis.dylib'}
    native_uuids = {}
    native_inputs = {}
    if args.diagnostic_comparison:
        for side, app in apps.items():
            if not (app / 'Contents/MacOS/KirinoTest.debug.dylib').is_file():
                raise ValueError('diagnostic comparison requires two Debug apps')
            native_uuids[side] = {}
            for name in sorted(shared_core):
                value = subprocess.check_output(['xcrun', 'dwarfdump', '--uuid', app / 'Contents/Frameworks' / name], text=True)
                native_uuids[side][name] = value.split()[1]
            identity = json.loads((app / 'Contents/Resources/BuildIdentity.json').read_text())
            native_inputs[side] = identity['nativeSHA256']
        if native_uuids['baseline'] != native_uuids['candidate']:
            raise ValueError('native image identities differ')
        if native_inputs['baseline'] != native_inputs['candidate']:
            raise ValueError('native build inputs differ')
    record = {'diagnosticComparison': args.diagnostic_comparison, 'nativeImageUUIDs': native_uuids,
              'nativeInputsSHA256': native_inputs,
              'telemetryOnly': args.telemetry_only,
              'exitEvidence': 'NSWorkspace launcher termination; app exit code unavailable; report and media work validated', 'cpuUnit': '100 percent = one CPU core; process user plus system CPU',
              'seconds': args.seconds, 'warmup': args.warmup,
              'fixtureSHA256': digest(fixture), 'artifactSHA256': hashes,
              'os': subprocess.check_output(['sw_vers'], text=True),
              'load': subprocess.check_output(['uptime'], text=True).strip(), 'runs': []}
    try:
        for index in range(args.runs):
            for name, app in apps.items():
                output = logs / f'{name}-{index + 1}.json'
                if output.exists():
                    raise ValueError(f'run output already exists: {output}')
                env = os.environ.copy()
                env.update(KIRINO_PERFORMANCE_FIXTURE=str(fixture),
                           KIRINO_PERFORMANCE_REPORT=str(output.resolve()),
                           KIRINO_PERFORMANCE_SECONDS=str(args.seconds))
                binary = app / 'Contents/MacOS/KirinoTest'
                with (logs / f'{name}-{index + 1}.log').open('w') as log:
                    launch_environment = {key: env[key] for key in (
                        'KIRINO_PERFORMANCE_FIXTURE', 'KIRINO_PERFORMANCE_REPORT', 'KIRINO_PERFORMANCE_SECONDS')}
                    run = subprocess.Popen([reopen, app, json.dumps(launch_environment)], stdout=subprocess.PIPE,
                                           stderr=log, text=True)
                    rss = []
                    started = time.monotonic()
                    app_pid = None
                    try:
                        if not select.select([run.stdout], [], [], 15)[0]:
                            raise subprocess.TimeoutExpired(['launch playback'], 15)
                        app_pid = json.loads(run.stdout.readline())['pid']
                        wanted = {p.name for p in (app / 'Contents/Frameworks').glob('*.dylib')}
                        loaded = {}
                        mappings = subprocess.check_output(['lsof', '-p', str(app_pid), '-Fn'], text=True)
                        for line in mappings.splitlines():
                            if line.startswith('n') and Path(line[1:]).name in wanted:
                                file = Path(line[1:]).resolve()
                                if not file.is_relative_to(app):
                                    raise ValueError('native image loaded outside selected app closure')
                                loaded[file.name] = str(file)
                        if not shared_core <= loaded.keys():
                            raise ValueError('loaded native closure unavailable')
                        while run.poll() is None:
                            try:
                                value = subprocess.check_output(['ps', '-o', 'rss=', '-p', str(app_pid)], text=True).strip()
                                if value:
                                    rss.append({'elapsed': time.monotonic() - started, 'bytes': int(value) * 1024})
                            except (subprocess.CalledProcessError, ValueError):
                                pass
                            if time.monotonic() - started > args.seconds + 150:
                                raise subprocess.TimeoutExpired(['playback'], args.seconds + 150)
                            try:
                                run.wait(timeout=1)
                            except subprocess.TimeoutExpired:
                                pass
                    finally:
                        if run.poll() is None:
                            if app_pid is not None:
                                try:
                                    command = subprocess.check_output(['ps', '-o', 'comm=', '-p', str(app_pid)], text=True).strip()
                                    if command == str(binary):
                                        os.kill(app_pid, signal.SIGTERM)
                                except (ProcessLookupError, subprocess.CalledProcessError):
                                    pass
                            run.terminate()
                            try:
                                run.wait(timeout=5)
                            except subprocess.TimeoutExpired:
                                run.kill(); run.wait()
                (logs / f'{name}-{index + 1}-rss.json').write_text(json.dumps(rss) + '\n')
                data = json.loads(output.read_text())
                try:
                    measurement = validate_run(data, run.returncode, seconds=args.seconds, warmup=args.warmup,
                                               require_presentation=not args.telemetry_only)
                except ValueError as error:
                    measurement = {'validationFailure': str(error),
                        'presentationVerified': presentation_verified(data, args.warmup)}
                measurement['loadedNativeFiles'] = loaded
                measurement['applicationPID'] = app_pid
                measurement['applicationExitCode'] = None
                measurement['launcherReturnCode'] = run.returncode
                measurement['peakRSSBytes'] = max((row['bytes'] for row in rss), default=None)
                if artifact_hashes(app) != hashes[name] or digest(fixture) != record['fixtureSHA256']:
                    raise ValueError('artifact or fixture changed')
                record['runs'].append({'side': name, 'iteration': index + 1, **measurement})
                args.report.write_text(json.dumps(record, indent=2) + '\n')
                if 'validationFailure' in measurement:
                    print(f'{name} {index + 1}: INVALID {measurement["validationFailure"]}', flush=True)
                else:
                    print(f'{name} {index + 1}: CPU {measurement["cpuPercent"]:.2f}%', flush=True)
        record.update(summarize_comparison(record['runs'], args.runs))
        if args.telemetry_only and record['status'] == 'completed':
            record['status'] = 'telemetry-completed'
        record['presentationVerified'] = all(run['presentationVerified'] for run in record['runs'])
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        record['status'] = 'failed'
        record['failure'] = str(error)
        raise
    finally:
        args.report.write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record['summary']), flush=True)
    if record['status'] == 'inconclusive':
        raise SystemExit(1)


if __name__ == '__main__':
    main()
