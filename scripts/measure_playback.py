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


def validate_run(data, returncode, *, seconds, warmup):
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
                or not row.get('videoDisplayed') or not row.get('audioCoversClock')):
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
    return result


def summarize(runs):
    values = [run['cpuPercent'] for run in runs]
    return {'runs': len(values), 'medianCPUPercent': statistics.median(values),
            'minCPUPercent': min(values), 'maxCPUPercent': max(values)}


def digest(file):
    with file.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def artifact_hashes(app):
    return {str(p.relative_to(app)): digest(p) for p in sorted(app.rglob('*')) if p.is_file()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline-app', type=Path, required=True)
    parser.add_argument('--candidate-app', type=Path, required=True)
    parser.add_argument('--fixture', type=Path, required=True)
    parser.add_argument('--runs', type=int, default=5)
    parser.add_argument('--seconds', type=int, default=30)
    parser.add_argument('--warmup', type=int, default=5)
    parser.add_argument('--report', type=Path, required=True)
    args = parser.parse_args()
    if args.runs < 1 or not 0 <= args.warmup < args.seconds <= 86400:
        parser.error('require positive runs and 0 <= warmup < seconds <= 86400')
    apps = {'baseline': args.baseline_app.resolve(), 'candidate': args.candidate_app.resolve()}
    fixture = args.fixture.resolve()
    args.report.parent.mkdir(parents=True, exist_ok=True)
    logs = args.report.parent / (args.report.stem + '-runs')
    logs.mkdir(exist_ok=True)
    hashes = {key: artifact_hashes(app) for key, app in apps.items()}
    if any(not files for files in hashes.values()):
        raise ValueError('missing app artifact')
    record = {'cpuUnit': '100 percent = one CPU core; process user plus system CPU',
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
                    run = subprocess.run([str(binary)], env=env, stdout=log, stderr=subprocess.STDOUT,
                                         timeout=args.seconds + 120)
                data = json.loads(output.read_text())
                measurement = validate_run(data, run.returncode, seconds=args.seconds, warmup=args.warmup)
                if artifact_hashes(app) != hashes[name] or digest(fixture) != record['fixtureSHA256']:
                    raise ValueError('artifact or fixture changed')
                record['runs'].append({'side': name, 'iteration': index + 1, **measurement})
                args.report.write_text(json.dumps(record, indent=2) + '\n')
                print(f'{name} {index + 1}: CPU {measurement["cpuPercent"]:.2f}%', flush=True)
        record['summary'] = {name: summarize([r for r in record['runs'] if r['side'] == name])
                             for name in apps}
        record['status'] = 'completed'
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        record['status'] = 'failed'
        record['failure'] = str(error)
        raise
    finally:
        args.report.write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record['summary']), flush=True)


if __name__ == '__main__':
    main()
