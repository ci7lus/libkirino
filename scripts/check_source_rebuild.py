#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Rebuild the macOS and iOS package from a clean corresponding-source export."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

from dependencies import DESTINATIONS, digest
import source_archive


def rebuild(root, report, xcode_build):
    toolchain = subprocess.check_output(['xcodebuild', '-version'], text=True).strip()
    if f'Build version {xcode_build}' not in toolchain.splitlines():
        raise ValueError(f'expected Xcode build {xcode_build}; found {toolchain}')
    if not shutil.which('sandbox-exec'):
        raise ValueError('sandbox-exec is required to isolate the rebuild')
    state = source_archive.snapshot(root)
    if state['dirty']:
        raise ValueError('source revision must be clean')
    report.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix='kirino-source-rebuild-', dir='/private/tmp') as scratch:
        temporary = Path(scratch)
        archive = temporary / 'CorrespondingSource.tar.xz'
        source = source_archive.write_archive(root, root / '.local/cache', archive, state)
        with tarfile.open(archive) as bundle:
            bundle.extractall(temporary, filter='data')
        tree = temporary / source_archive.PREFIX
        profile = '(version 1)(allow default)(deny network-outbound (remote ip "*:*"))' + (
            f'(deny file-read-data (subpath {json.dumps(str(root), ensure_ascii=False)}))')
        env = os.environ.copy()
        for key in ('PYTHONPATH', 'KIRINO_DEPS_PREFIX', 'KIRINO_CORE_BUILD',
                    'KIRINO_DEINTERLACE_BUILD', 'DYLD_LIBRARY_PATH', 'DYLD_FRAMEWORK_PATH'):
            env.pop(key, None)
        env['PWD'] = str(tree)
        with (report / 'rebuild.log').open('w') as log:
            subprocess.run(['sandbox-exec', '-p', profile, '/bin/sh', './scripts/build_package.sh'],
                           cwd=tree, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
        package = tree / '.local/packages/KirinoPlayer'
        provenance = json.loads((package / 'Provenance.json').read_text())
        if provenance['revision'] != state['revision'] or provenance['dirty']:
            raise ValueError('rebuilt package does not identify the exported revision')
        expected = set(DESTINATIONS) - {'ios-simulator-arm64'}
        if set(provenance['destinations']) != expected:
            raise ValueError('rebuilt package has unexpected destinations')
        for file, sha256 in provenance['files'].items():
            if digest(package / file) != sha256:
                raise ValueError(f'rebuilt package checksum mismatch: {file}')
        result = {'revision': state['revision'], 'xcode': toolchain, 'source': source,
                  'destinations': {name: value['sdkVersion']
                                   for name, value in provenance['destinations'].items()},
                  'filesVerified': len(provenance['files']),
                  'isolatedFromCheckout': True, 'networkDenied': True}
        (report / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        print(f'PASS clean source rebuild {state["revision"]}: {result["filesVerified"]} files verified')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xcode-build', required=True, help='exact Xcode build version')
    parser.add_argument('--report', required=True, type=Path, help='new directory for verification results')
    args = parser.parse_args()
    rebuild(Path(__file__).resolve().parents[1], args.report.resolve(), args.xcode_build)


if __name__ == '__main__':
    main()
