#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Run the generated-input CI suite on an arm64 Mac."""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

from apple_consumer import verify_prefix

ROOT = Path(__file__).resolve().parents[1]
ACCEPTANCE = '^acceptance$'
SWIFT_SUITES = (
    'HTTPInputTests', 'InformationTests', 'InputTests', 'PlaybackControlsTests',
    'PlaybackDiagnosticTests', 'PublicDVRConsumerTests',
)


def run(command, log, env=None):
    with log.open('w') as stream:
        result = subprocess.run(command, cwd=ROOT, stdout=stream,
                                stderr=subprocess.STDOUT, env=env)
    return result.returncode


def require(command, log, env=None):
    if run(command, log, env):
        print(log.read_text(errors='replace')[-8000:], file=sys.stderr)
        raise RuntimeError(f'command failed: {log}')


def strict_headers(report):
    public = ROOT / 'core/include'
    deinterlace = ROOT / 'deinterlace/include'
    headers = sorted([*(public / 'kirino').glob('*.h'), *deinterlace.glob('*.h')])
    if not headers:
        raise RuntimeError('no public headers found')
    log = report / 'headers.log'
    with log.open('w') as stream:
        for header in headers:
            for language, standard in (('c', 'c11'), ('c++', 'c++20')):
                subprocess.run(['xcrun', 'clang', '-x', language, f'-std={standard}',
                                '-pedantic-errors', '-fsyntax-only', '-I', public,
                                '-include', header, os.devnull],
                               stdout=stream, stderr=subprocess.STDOUT, check=True)
    print(f'headers: {len(headers)} standalone headers passed strict C11 and C++20')


def ctest_names(build, *filter_args):
    result = subprocess.check_output(
        ['ctest', '--test-dir', build, '--show-only=json-v1', *filter_args], cwd=ROOT, text=True)
    return {case['name'] for case in json.loads(result)['tests']}


def native(build, report, jobs):
    selected = ctest_names(build, '-LE', ACCEPTANCE)
    excluded = ctest_names(build) - selected
    xml = report / f'{build.name}.xml'
    xml.unlink(missing_ok=True)
    log = report / f'{build.name}.log'
    status = run(['ctest', '--test-dir', build, '-LE', ACCEPTANCE, '--no-tests=error',
                  '-j', str(jobs), '--output-on-failure', '--output-junit', xml], log)
    cases = list(ET.parse(xml).iter('testcase')) if xml.is_file() else []
    skipped = sum(c.find('skipped') is not None or c.get('status') == 'notrun' for c in cases)
    failed = sum(c.find('failure') is not None or c.find('error') is not None for c in cases)
    passed = len(cases) - skipped - failed
    print(f'{build.name}: passed={passed} failed={failed} skipped={skipped} excluded={len(excluded)}')
    if excluded:
        print(f'{build.name} acceptance only: {", ".join(sorted(excluded))}')
    if status != 0 or skipped or failed or not passed or {c.get('name') for c in cases} != selected:
        print(log.read_text(errors='replace')[-8000:], file=sys.stderr)
        return False
    return True


def missing_swift_suites(output):
    suites = set(re.findall(r"^Test Case '-\[KirinoPlayerTests\.(\w+) \w+\]' started", output, re.MULTILINE))
    return set(SWIFT_SUITES) - suites


def swift(build, report, prefix, jobs):
    env = {**os.environ, 'KIRINO_DEPS_PREFIX': str(prefix),
           'KIRINO_CORE_BUILD': str(build / 'core'),
           'KIRINO_DEINTERLACE_BUILD': str(build / 'deinterlace'),
           'CLANG_MODULE_CACHE_PATH': str(build / 'apple' / 'ModuleCache')}
    log = report / 'swift.log'
    tests = '|'.join(SWIFT_SUITES)
    status = run(['swift', 'test', '--package-path', ROOT / 'apple',
                  '--scratch-path', build / 'apple', '--jobs', str(jobs),
                  '--filter', rf'\.({tests})/'], log, env)
    output = log.read_text(errors='replace')
    counts = re.findall(r'Executed (\d+) tests?, with (?:(\d+) tests? skipped and )?(\d+) failures?', output)
    total, skipped, failed = (int(n or 0) for n in counts[-1]) if counts else (0, 0, 0)
    print(f'swift: passed={total - skipped - failed} failed={failed} skipped={skipped}')
    print(f'swift selected suites: {", ".join(SWIFT_SUITES)}')
    missing = missing_swift_suites(output)
    if missing:
        print(f'swift suites with no executed tests: {", ".join(sorted(missing))}', file=sys.stderr)
    if status != 0 or skipped or failed or not total or missing or 'SWIFT TASK CONTINUATION MISUSE:' in output:
        print(output[-8000:], file=sys.stderr)
        return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deps-prefix', type=Path,
                        default=ROOT / '.local/prefix/video-owned/macos-arm64')
    parser.add_argument('--jobs', type=int, default=3)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if sys.platform != 'darwin' or platform.machine() != 'arm64':
        parser.error('an arm64 Mac with the Xcode and Metal toolchain is required')
    if (ROOT / '.local/fixtures').is_symlink() or (ROOT / '.local/acceptance').is_symlink():
        parser.error('run from a checkout with its own generated fixtures')

    prefix = args.deps_prefix.resolve()
    build = ROOT / '.local/build'
    report = ROOT / '.local/reports/public-tests'
    report.mkdir(parents=True, exist_ok=True)
    strict_headers(report)
    if not prefix.exists():
        require([sys.executable, 'scripts/dependencies.py', 'build', '--destination', 'macos-arm64',
                 '--prefix', prefix, '--jobs', str(args.jobs), '--verify'], report / 'dependencies.log')
    verify_prefix(prefix, 'macos-arm64')
    require([sys.executable, 'tests/probes/generate_apple_fixtures.py'], report / 'fixtures.log')
    require([sys.executable, 'tests/integration/generate_cases.py'], report / 'acceptance-fixtures.log')
    for target, source, key in (
        ('core', ROOT, 'KIRINO_DEPS_PREFIX'),
        ('deinterlace', ROOT / 'deinterlace', 'KD_FFMPEG_PREFIX'),
    ):
        require(['cmake', '-S', source, '-B', build / target, '-G', 'Ninja',
                 '-DBUILD_TESTING=ON', f'-D{key}={prefix}'], report / f'{target}-configure.log')
        require(['cmake', '--build', build / target, '--parallel', str(args.jobs)],
                report / f'{target}-build.log')
    require([build / 'core/mmt_analysis_tests', '--write-fixture', ROOT / '.local/fixtures/mmt-information.mmts'],
            report / 'mmt-fixture.log')
    results = [native(build / target, report, args.jobs) for target in ('core', 'deinterlace')]
    results.append(swift(build, report, prefix, args.jobs))
    return 0 if all(results) else 1


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f'public tests: {error}')
