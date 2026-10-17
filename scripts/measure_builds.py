#!/usr/bin/env python3
"""Measure one development destination, restoring temporary source edits."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import time

from apple_consumer import ROOT, build, verify_prefix
from dependencies import DESTINATIONS, digest


@contextlib.contextmanager
def source_edit(path):
    original = path.read_bytes()
    stat = path.stat()
    try:
        path.write_bytes(original + b'\n// Local incremental-build measurement.\n')
        yield
    finally:
        path.write_bytes(original)
        os.utime(path, ns=(stat.st_atime_ns, stat.st_mtime_ns))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--destination', choices=DESTINATIONS, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--deps-prefix', type=Path)
    parser.add_argument('--build-root', type=Path)
    args = parser.parse_args()
    prefix = (args.deps_prefix or ROOT / '.local/prefix' / args.destination).resolve()
    root = (args.build_root or ROOT / '.local/build/measure' / args.destination).resolve()
    if root.exists():
        parser.error('measurement needs a fresh --build-root for the cold source build')
    manifest = verify_prefix(prefix, args.destination)
    # Existing non-target consumers must not be rebuilt by this single-target loop.
    siblings = {}
    for file in (ROOT / '.local/build/consumer').glob('*/report.json'):
        if file.parent.name == args.destination:
            continue
        record = json.loads(file.read_text())
        app = Path(record['app'])
        for artifact in [file, Path(record['executable']), *app.rglob('*.dylib')]:
            siblings[str(artifact)] = digest(artifact)
    report = {'destination': args.destination, 'os': platform.platform(),
              'dependencyManifestSHA256': manifest, 'dependencyBuildIncluded': False,
              'meaning': 'cold source build uses prebuilt dependencies; assembly is private app embedding/signing',
              'concurrency': 'P6 visible playback acceptance running on same host',
              'initialLoadAverage': os.getloadavg(), 'processors': os.cpu_count(), 'runs': []}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    for label, source in [('cold', None), ('no-change', None),
                          ('swift-change', ROOT / 'examples/apple-player/Shared/PlayerView.swift'),
                          ('shared-change', ROOT / 'core/src/api/decode_api.cpp')]:
        ctx = source_edit(source) if source else contextlib.nullcontext()
        started = time.monotonic()
        with ctx:
            result = build(argparse.Namespace(destination=args.destination, deps_prefix=prefix,
                                              package=None, playback_seconds=None, audible=False,
                                              build_root=root, jobs=4, fixture=None,
                                              development_team=None, device=None))
        log = (root / 'build.log').read_text()
        (root / f'{label}.log').write_text(log)
        if verify_prefix(prefix, args.destination) != manifest:
            raise ValueError('dependency artifacts changed during source-only build')
        for path, expected in siblings.items():
            if digest(Path(path)) != expected:
                raise ValueError('another destination was rebuilt')
        report['runs'].append({'case': label, 'wallSeconds': time.monotonic() - started,
                               'nativeSeconds': result['nativeSeconds'], 'xcodeSeconds': result['xcodeSeconds'],
                               'developmentAssemblySeconds': result['assemblySeconds'],
                               'dependenciesUnchanged': True, 'otherDestinationArtifactsUnchanged': True,
                               'log': str(root / f'{label}.log')})
        args.report.write_text(json.dumps(report, indent=2) + '\n')
        if source:
            # Restore the compiled baseline outside the measured interval, so a
            # subsequent shared-only change does not also recompile Swift back.
            build(argparse.Namespace(destination=args.destination, deps_prefix=prefix,
                                     package=None, playback_seconds=None, audible=False,
                                     build_root=root, jobs=4, fixture=None,
                                     development_team=None, device=None))
            (root / f'{label}-restore.log').write_text((root / 'build.log').read_text())
    print(f'PASS build measurements: {args.report}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'FAIL build measurements: {error}', file=sys.stderr)
        sys.exit(1)
