#!/usr/bin/env python3
"""One validation entry point; absent fixtures and zero/skip-only suites fail closed."""
import argparse
import importlib.util
import json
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
    if args.suite == 'apple':
        package = ROOT / 'apple/Package.swift'
        if not package.exists():
            raise RuntimeError('UNPERFORMED: Apple package does not exist')
        if args.case in {'FrameBridgeTests', 'PlaybackCoordinatorTests', 'RecoveryTests', 'PlaybackControlsTests'}:
            logged([sys.executable, ROOT / 'tests/probes/generate_apple_fixtures.py'], report / 'fixtures.log')
        if args.case == 'PlaybackAcceptanceTests':
            logged([sys.executable, ROOT / 'tests/integration/generate_cases.py'], report / 'fixtures.log')
        text = logged(['swift', 'test', '--package-path', package.parent, '--scratch-path', ROOT / '.local/build/apple', '--filter', rf'\.{re.escape(args.case)}/'], report / 'swift.log')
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


def probe(args, report):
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
    parser.add_argument('suite', choices=['core', 'deinterlace', 'apple', 'probe'])
    parser.add_argument('--case', required=True)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--fixtures', type=Path)
    args = parser.parse_args()
    if not re.fullmatch(r'[a-zA-Z0-9_-]+', args.case):
        parser.error('--case must be a plain identifier')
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
