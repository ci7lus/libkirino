#!/usr/bin/env python3
"""One validation entry point; absent fixtures and zero/skip-only suites fail closed."""
import argparse
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]


def logged(command, log, timeout=180):
    with log.open('w') as stream:
        with subprocess.Popen([str(x) for x in command], cwd=ROOT, stdout=stream,
                              stderr=subprocess.STDOUT, start_new_session=True) as result:
            try:
                result.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(result.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                result.wait()
                raise
    if result.returncode:
        raise RuntimeError(f'native command failed ({result.returncode}); log: {log}')
    return log.read_text(errors='replace')


def native(args, report):
    if args.suite == 'consumer':
        if args.case != 'build' or not args.destination or not args.deps_prefix:
            raise RuntimeError('consumer requires --case build, --destination and --deps-prefix')
        command = [sys.executable, ROOT / 'scripts/apple_consumer.py', 'build',
                   '--destination', args.destination, '--deps-prefix', args.deps_prefix]
        if args.build_dir:
            command += ['--build-root', args.build_dir]
        text = logged(command, report / 'consumer.log', timeout=1200)
        if f'PASS consumer {args.destination};' not in text:
            raise RuntimeError('UNPERFORMED consumer build')
        return 1
    if args.suite == 'apple':
        package = ROOT / 'apple/Package.swift'
        if not package.exists():
            raise RuntimeError('UNPERFORMED: Apple package does not exist')
        if args.case in {'FrameBridgeTests', 'AudioDeliveryTests', 'PlaybackCoordinatorTests', 'RecoveryTests', 'PlaybackControlsTests', 'FrozenPresentationTests', 'LivePauseTests', 'NativeClockTests', 'InformationTests'}:
            logged([sys.executable, ROOT / 'tests/probes/generate_apple_fixtures.py'], report / 'fixtures.log')
        if args.case in {'PlaybackAcceptanceTests', 'LivePauseTests', 'AnalysisRunnerTests'}:
            logged([sys.executable, ROOT / 'tests/integration/generate_cases.py'], report / 'fixtures.log')
        text = logged(['swift', 'test', '--package-path', package.parent, '--scratch-path', ROOT / '.local/build/apple', '--filter', rf'\.{re.escape(args.case)}/'], report / 'swift.log')
        if 'SWIFT TASK CONTINUATION MISUSE:' in text:
            raise RuntimeError('Swift continuation misuse; see swift.log')
        matches = re.findall(r'Executed (\d+) tests?, with (\d+) tests? skipped and (\d+) failures?', text)
        if matches:
            count, skipped, failed = map(int, matches[-1])
            if failed or count <= skipped:
                raise RuntimeError('UNPERFORMED or failed Swift tests')
            return count - skipped
        matches = re.findall(r'Executed (\d+) tests?, with (\d+) failures?', text)
        if not matches or int(matches[-1][0]) == 0 or int(matches[-1][1]) != 0:
            raise RuntimeError('UNPERFORMED: no successful XCTest suite observed')
        return int(matches[-1][0])
    build = args.build_dir or ROOT / '.local/build' / args.suite
    selection = subprocess.run(['ctest', '--test-dir', str(build), '--show-only=json-v1',
                                '-R', f'^{re.escape(args.case)}$'], capture_output=True, text=True)
    (report / 'discovery.log').write_text(selection.stdout + selection.stderr)
    if selection.returncode or not json.loads(selection.stdout).get('tests'):
        raise RuntimeError('UNPERFORMED: no selected native tests')
    xml = report / 'ctest.xml'
    logged(['ctest', '--test-dir', build, '--output-on-failure', '--output-junit', xml,
            '-R', f'^{re.escape(args.case)}$'], report / 'ctest.log')
    root = ET.parse(xml).getroot()
    cases = list(root.iter('testcase'))
    executed = [case for case in cases if case.find('skipped') is None and case.get('status') != 'notrun']
    if not executed or any(case.find('failure') is not None or case.find('error') is not None for case in executed):
        raise RuntimeError('UNPERFORMED: all selected tests skipped or failed')
    return len(executed)


def validate_playback_report(data, duration):
    completed = (data.get('status') == 'completed'
                 and math.isfinite(data.get('activeSeconds', 0))
                 and data.get('activeSeconds', 0) >= duration
                 and data.get('timingStatus') == 'pass'
                 and data.get('runtimeUnchanged') is True
                 and data.get('sourceUnchanged') is True)
    work = all(data.get(key, 0) > 0 for key in
               ('suppliedVideoFrames', 'suppliedAudioSamples', 'displayedSamples', 'clockAdvanceSamples'))
    observation = data.get('lastObservation') or {}
    storage = observation.get('storage') or {}

    def within(peak, limit):
        return type(peak) is int and type(limit) is int and limit > 0 and 0 <= peak <= limit

    bounds = (data.get('stalePresentationSamples', -1) == 0
              and data.get('limitsReached', -1) == 0
              and within(data.get('peakPendingBytes'), storage.get('pendingBytesLimit'))
              and within(data.get('peakRetainedOutputBytes'), storage.get('retainedOutputBytesLimit'))
              and within(storage.get('peakSharedVideoBytes'), storage.get('sharedVideoBytesLimit')))
    if not completed or not work or not bounds or data.get('histogram', {}).get('samples', 0) < 100:
        raise RuntimeError('UNPERFORMED or failed playback: duration, timing, work, identity or bounds')
    return 1


def playback_probe(args, report):
    fixtures = args.fixtures or ROOT / '.local/fixtures.json'
    registry = json.loads(fixtures.read_text()).get('fixtures', [])
    fixture = next((entry for entry in registry if entry['id'] == args.fixture_id), None)
    if fixture is None or not Path(fixture.get('path', '')).is_file():
        raise RuntimeError('UNPERFORMED: requested playback fixture missing')
    build = args.build_dir or ROOT / '.local/build/playback-probe-acceptance'
    executable = build / 'release/playback-probe'
    if not executable.is_file():
        raise RuntimeError('UNPERFORMED: release playback-probe is not built')
    file = report / 'report.json'
    logged([executable, '--fixture', fixture['path'], '--duration', str(args.duration), '--report', file],
           report / 'playback.log', timeout=max(180, args.duration * 1.5 + 600))
    return validate_playback_report(json.loads(file.read_text()), args.duration)


def probe(args, report):
    if args.case == 'playback':
        return playback_probe(args, report)
    if args.case != 'decode':
        raise RuntimeError('UNPERFORMED: unknown probe case')
    fixtures_path = args.fixtures or ROOT / '.local/fixtures.json'
    if not fixtures_path.is_file():
        raise RuntimeError('UNPERFORMED: missing .local/fixtures.json')
    fixtures = json.loads(fixtures_path.read_text()).get('fixtures', [])
    if not fixtures:
        raise RuntimeError('UNPERFORMED: empty fixture registry')
    spec = importlib.util.spec_from_file_location('probe_assertions', ROOT / 'tests/probes/check_media_probe.py')
    checks = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checks)
    executable = (args.build_dir or ROOT / '.local/build/core') / 'media_probe'
    passed, missing = 0, []
    for fixture in fixtures:
        name = fixture['id']
        if not re.fullmatch(r'[a-zA-Z0-9_-]+', name):
            raise ValueError('fixture IDs must be plain identifiers')
        path = Path(fixture['path']) if fixture.get('path') else None
        if not path or not path.is_file():
            missing.append(name)
            continue
        mode = fixture.get('decode_path', 'software')
        def run_probe(selection):
            file = report / f'{name}-{selection}.json'
            logged([executable, '--input', path, '--output', file,
                    '--video-path', mode, '--audio-mode', selection], report / f'{name}-{selection}.log')
            return json.loads(file.read_text())
        result = run_probe('both' if fixture.get('dual_mono') else 'auto')
        if fixture.get('dual_mono'):
            main, sub = run_probe('main'), run_probe('sub')
            for selected in (main, sub):
                checks.check_result(selected)
            both_frames = result['audio_frame_hashes']
            main_frames, sub_frames = main['audio_frame_hashes'], sub['audio_frame_hashes']
            assert len(both_frames) == len(main_frames) == len(sub_frames)
            selected_frames = 0
            for both_frame, main_frame, sub_frame in zip(both_frames, main_frames, sub_frames):
                left, right = both_frame
                if main_frame == both_frame and sub_frame == both_frame:
                    continue  # ordinary stereo segments and identical/silent SCEs
                assert main_frame == [left, left], 'MAIN did not select the first SCE'
                assert sub_frame == [right, right], 'SUB did not select the second SCE'
                selected_frames += 1
            assert selected_frames > 0, 'no distinguishable dual-mono frames verified'
            assert main['audio_samples'] == sub['audio_samples'] == result['audio_samples']
            result['dual_mono_selected_frames'] = selected_frames
            result['dual_mono_selection_verified'] = True
        checks.check_result(result, fixture)
        (report / f'{name}-checked.json').write_text(json.dumps(result, indent=2) + '\n')
        passed += 1
        print(f'checked fixture {name}')
    if missing:
        raise RuntimeError(f'UNPERFORMED fixtures: {", ".join(missing)}; verified {passed}')
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('suite', choices=['core', 'deinterlace', 'apple', 'probe', 'consumer'])
    parser.add_argument('--case', required=True)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--destination', choices=['macos-arm64', 'ios-arm64', 'ios-simulator-arm64'])
    parser.add_argument('--deps-prefix', type=Path)
    parser.add_argument('--fixtures', type=Path)
    parser.add_argument('--fixture-id', default='broadcast_surround')
    parser.add_argument('--duration', type=float, default=10)
    args = parser.parse_args()
    if not re.fullmatch(r'[a-zA-Z0-9_-]+', args.case):
        parser.error('--case must be a plain identifier')
    if not math.isfinite(args.duration) or not 0 < args.duration <= 86400:
        parser.error('--duration must be finite and within (0, 86400]')
    report = ROOT / '.local/reports' / args.suite / args.case
    report.mkdir(parents=True, exist_ok=True)
    try:
        count = probe(args, report) if args.suite == 'probe' else native(args, report)
    except (AssertionError, RuntimeError, OSError, ValueError, KeyError, ET.ParseError,
            subprocess.SubprocessError) as error:
        print(f'FAIL {args.case}: {error}', file=sys.stderr)
        return 1
    print(f'PASS {args.case} {count}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
