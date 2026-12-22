#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Run the pinned clang-tidy on the native compilation database."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from apple_consumer import verify_prefix
from dependencies import DESTINATIONS

ROOT = Path(__file__).resolve().parents[1]
VERSION = '21.1.6'
ATTEMPTS = 5


def bridge_commands(manifest):
    bridge = ROOT / 'apple/Sources/KirinoAppleBridge'
    sources = {p for p in bridge.rglob('*') if p.suffix in {'.c', '.cpp', '.m', '.mm'}}
    commands = []
    # SwiftPM's native build manifest serializes each command's argv as a JSON array.
    for line in manifest.read_text().splitlines():
        if not line.startswith('    args: ['):
            continue
        argv = json.loads(line.removeprefix('    args: '))
        if '-c' not in argv or Path(argv[0]).name not in {'clang', 'clang++'}:
            continue
        source = argv[argv.index('-c') + 1]
        if Path(source) in sources:
            commands.append({'file': source, 'arguments': argv, 'directory': str(ROOT / 'apple')})
    missing = sources - {Path(row['file']) for row in commands}
    if not commands or missing:
        raise ValueError(f'incomplete SwiftPM bridge manifest: {manifest}; missing {sorted(missing)}')
    return commands


def probe_commands(prefix):
    """Compile-only inputs for the standalone macOS probes and dependency layout checks."""
    prefix = prefix.resolve()
    destination = 'macos-arm64'
    verify_prefix(prefix, destination)
    sdk, target, _ = DESTINATIONS[destination]
    sdk_path = subprocess.check_output(['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
    clang = subprocess.check_output(['xcrun', '-f', 'clang'], text=True).strip()
    build = ROOT / '.local/build/dependencies' / destination / prefix.name
    ffmpeg = build / 'ffmpeg'
    includes = ['-I', str(prefix / 'include')]
    ffmpeg_includes = ['-I', str(ffmpeg), '-I', str(ffmpeg / 'src')]
    sources = json.loads((ROOT / 'dependencies/lock.json').read_text())['dependencies']
    locked = ROOT / '.local/src/locked'
    tlv = locked / sources['libaribtlv']['source_dir']
    caption = locked / sources['libaribcaption']['source_dir']
    rows = []

    def add(path, *flags, host_target=False):
        source = ROOT / path
        cxx = source.suffix in {'.cpp', '.mm'}
        argv = [clang + '++', '-std=c++20'] if cxx else [clang]
        argv += ['-isysroot', sdk_path]
        if not host_target:
            argv += ['-target', target]
        rows.append({'file': str(source), 'directory': str(ROOT),
                     'arguments': [*argv, *flags, '-c', str(source)]})

    deps = Path('dependencies/tests')
    add(deps / 'hevc_initialization_bounds.c', '-std=c17', '-DHAVE_AV_CONFIG_H', *ffmpeg_includes)
    add(deps / 'yadif_autorelease.m')
    add(deps / 'yadif_coordinates.m', '-fobjc-arc')
    for name in ('yadif_native_errors.c', 'yadif_shipping_surface.c'):
        add(deps / name, *includes, *ffmpeg_includes)

    probes = Path('tests/probes')
    add(probes / 'caption_metadata_bridge.mm', '-fobjc-arc', '-Iapple/Sources/KirinoAppleBridge/include',
        '-Itests/support', '-Icore/include', '-Icore/src', f'-DKIRINO_TEST_ROOT="{ROOT}"', *includes)
    for name, macro in [('compressed_budget_probe.cpp', 'KIRINO_COMPRESSED_ADMISSION'),
                        ('stream_retirement_probe.cpp', 'KIRINO_RETIREMENT_API')]:
        for enabled in (0, 1):
            add(probes / name, f'-D{macro}={enabled}', *includes)

    broadcast = probes / 'bs4k8k'
    add(broadcast / 'audio_probe.mm', '-fobjc-arc', *includes)
    add(broadcast / 'video_probe.mm', '-fobjc-arc', '-O1', host_target=True)
    for flags in ([], ['-DKIRINO_PROBE_MAIN']):
        add(broadcast / 'media_extension_probe.mm', '-fobjc-arc', '-fblocks', '-Wall', '-Wextra',
            '-Werror', *flags)
    for kind in ('allocation', 'evidence', 'information', 'package'):
        add(broadcast / f'mmt_{kind}_probe.cpp', '-Wall', '-Wextra', '-Werror', '-Icore/include', *includes)
    add(broadcast / 'mmt_probe.cpp', '-g', '-UNDEBUG', '-I', str(tlv / 'include'),
        f'-DKIRINO_MMT_FIXTURE_SOURCE="{tlv / "tests/demuxer_tests.cpp"}"')
    add(broadcast / 'mmt_probe.cpp', '-g', '-UNDEBUG', '-DARIBCC_NO_RENDERER', '-DKIRINO_B62_PROBE',
        '-I', str(caption / 'include'), '-I', str(build / 'libaribcaption/include'),
        f'-DKIRINO_B62_FIXTURE_SOURCE="{caption / "test/b62/test.cpp"}"')
    add(broadcast / 'video_storage_probe.c', '-std=c17', '-g', '-fsanitize=address',
        '-DHAVE_AV_CONFIG_H', *ffmpeg_includes)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-p', '--build-dir', type=Path, default=ROOT / '.local/build/core')
    parser.add_argument('--swift-manifest', type=Path, help='include KirinoAppleBridge from debug.yaml')
    parser.add_argument('--probe-prefix', type=Path, help='include standalone probes using a macos-arm64 dependency prefix')
    parser.add_argument('--clang-tidy', default='clang-tidy')
    parser.add_argument('-j', '--jobs', type=int, default=4)
    args = parser.parse_args()
    version = subprocess.check_output([args.clang_tidy, '--version'], text=True)
    if not re.search(rf'^\s*LLVM version {re.escape(VERSION)}\s*$', version, re.MULTILINE):
        parser.error(f'clang-tidy requires LLVM {VERSION}, got {version.strip()}')
    config = f'--config-file={ROOT / ".clang-tidy"}'
    subprocess.run([args.clang_tidy, '--verify-config', config], check=True)
    rows = json.loads((args.build_dir / 'compile_commands.json').read_text())
    if not rows:
        parser.error(f'empty compilation database in {args.build_dir}')
    if args.swift_manifest:
        rows.extend(bridge_commands(args.swift_manifest))
    if args.probe_prefix:
        rows.extend(probe_commands(args.probe_prefix))
    files = sorted({(Path(row['directory']) / row['file']).resolve() for row in rows})
    resource = subprocess.check_output(['xcrun', 'clang', '-print-resource-dir'], text=True).strip()
    with tempfile.TemporaryDirectory() as database:
        (Path(database) / 'compile_commands.json').write_text(json.dumps(rows))
        command = [args.clang_tidy, '-p', database, config, f'--extra-arg=-resource-dir={resource}']

        def check(source):
            # The analyzer sometimes crashes on valid input. Findings and compile errors exit with 1
            # and are never retried.
            for attempt in range(1, ATTEMPTS + 1):
                result = subprocess.run([*command, source], capture_output=True, text=True)
                if result.returncode in (0, 1):
                    break
                print(f'{source}: clang-tidy crashed (exit {result.returncode}), '
                      f'attempt {attempt}/{ATTEMPTS}', file=sys.stderr, flush=True)
            if result.returncode:
                print(f'{source} (exit {result.returncode})\n{result.stdout}{result.stderr}',
                      file=sys.stderr, flush=True)
            return result.returncode == 0

        with ThreadPoolExecutor(args.jobs) as pool:
            passed = sum(pool.map(check, files))
    print(f'clang-tidy {VERSION}: {passed}/{len(files)} files passed ({len(rows)} compile commands)')
    return int(passed != len(files))


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
