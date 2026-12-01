#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Prepare the KirinoPlayer SDK and SwiftPM artifacts for a GitHub Release."""
import argparse
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from apple_package import (BRIDGE, PACKAGE_LOCAL_STATE, ROOT, package_inventory,
                           package_manifest, read_sdk_version)
from dependencies import DESTINATIONS, digest
import source_archive

REPOSITORY = 'https://github.com/ci7lus/libkirino'
SOURCE_ARCHIVE = 'CorrespondingSource.tar.xz'
MANIFEST = 'Package.swift'


def clean_snapshot():
    if not (ROOT / '.git').exists():
        raise ValueError('release preparation requires a Git checkout')
    state = source_archive.snapshot(ROOT)
    if state['dirty']:
        raise ValueError('release preparation requires a clean checkout')
    return state


def verify_inventory(package, provenance):
    recorded = {key: provenance[key] for key in ('files', 'symlinks')}
    if package_inventory(package) != recorded:
        raise ValueError('SDK package files or symlinks have changed')


def built_package(package, version):
    record = package / 'Provenance.json'
    if record.is_symlink():
        raise ValueError('SDK provenance must be a regular file')
    provenance = json.loads(record.read_text())
    if (provenance.get('packageVersion') != asdict(version)
            or provenance['dirty'] or provenance['destinations'].keys() != DESTINATIONS.keys()):
        raise ValueError('build a clean SDK for macOS, iOS devices and iOS Simulator at the current SDK version')
    verify_inventory(package, provenance)
    source = provenance['correspondingSource']
    if (source['path'] != SOURCE_ARCHIVE or source['sha256'] != provenance['files'][SOURCE_ARCHIVE]):
        raise ValueError('SDK package source archive does not match its provenance')
    with tarfile.open(package / SOURCE_ARCHIVE, 'r:xz') as archive:
        state = json.load(archive.extractfile(f'{source_archive.PREFIX}/{source_archive.MANIFEST}'))
    if state['dirty'] or state['revision'] != provenance['revision']:
        raise ValueError('SDK package source archive was built at a different revision')
    return provenance, state


def zip_bundle(bundle, output, *, keep_parent=True):
    command = ['/usr/bin/ditto', '-c', '-k', '--norsrc']
    if keep_parent:
        command.append('--keepParent')
    subprocess.run([*command, bundle, output], check=True)


def artifact_name(target):
    return f'{target}.xcframework.zip'


def swiftpm_manifest(version, native_targets, checksums):
    base = f'{REPOSITORY}/releases/download/{version.tag}'
    remote = {target: (f'{base}/{artifact_name(target)}', checksum)
              for target, checksum in checksums.items()}
    return package_manifest(native_targets, remote_artifacts=remote)


def prepare(package, candidate):
    state = clean_snapshot()
    version = read_sdk_version(ROOT)
    provenance, built_from = built_package(package, version)
    if state != {key: built_from[key] for key in state}:
        raise ValueError('SDK package must be built from the current clean commit')
    if candidate.exists() or candidate.is_symlink():
        raise ValueError('candidate directory already exists')
    if candidate.is_relative_to(package):
        raise ValueError('candidate directory must be outside the SDK package')
    targets = [BRIDGE, *sorted(provenance['nativeTargets'])]
    if any(not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', target) for target in targets):
        raise ValueError('invalid SDK framework name')
    artifacts = package / 'Artifacts'
    if {path.name for path in artifacts.iterdir()} != {f'{target}.xcframework' for target in targets}:
        raise ValueError('XCFrameworks do not match the SDK package inventory')

    candidate.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='sdk-', dir=candidate.parent) as temp:
        stage = Path(temp) / 'candidate'
        binaries = stage / 'Binaries'
        binaries.mkdir(parents=True)
        payload = Path(temp) / 'payload'
        payload.mkdir()
        shutil.copyfile(package / 'LICENSE', payload / 'LICENSE')
        shutil.copytree(package / 'Licenses', payload / 'Licenses', symlinks=True)
        notice = 'NOTICE-arib-tables.md'
        shutil.copyfile(package / 'Provenance/dependencies' / notice, payload / notice)
        (payload / 'README.md').write_text(f'''# KirinoPlayer {version.tag}

`LICENSE`、`Licenses/`、`{notice}` にライセンス本文と告知を収録しています。
依存ライブラリへのパッチと再ビルド手順を含む対応ソースは、次のURLから取得できます。

{REPOSITORY}/releases/download/{version.tag}/KirinoPlayer-{version.tag}-Source.tar.xz
''')
        checksums = {}
        for target in targets:
            framework = f'{target}.xcframework'
            shutil.copytree(artifacts / framework, payload / framework, symlinks=True)
            output = binaries / artifact_name(target)
            zip_bundle(payload, output, keep_parent=False)
            checksums[target] = digest(output)
            shutil.rmtree(payload / framework)
        verify_inventory(package, provenance)
        (stage / MANIFEST).write_text(swiftpm_manifest(version, targets[1:], checksums))
        (stage / 'Prepared.json').write_text(json.dumps({
            'buildProvenanceSHA256': digest(package / 'Provenance.json'),
            'binaryChecksums': checksums,
        }, indent=2) + '\n')
        stage.rename(candidate)
    print(f'PREPARED {version.tag} from {state["revision"]}: {len(targets)} XCFramework ZIPs')


def without_manifest(files):
    return {path: entry for path, entry in files.items() if path != MANIFEST}


def finalize(package, candidate):
    state = clean_snapshot()
    version = read_sdk_version(ROOT)
    provenance, built_from = built_package(package, version)
    prepared = json.loads((candidate / 'Prepared.json').read_text())
    if prepared['buildProvenanceSHA256'] != digest(package / 'Provenance.json'):
        raise ValueError('SDK package differs from the build used to prepare the manifest')
    if without_manifest(state['files']) != without_manifest(built_from['files']):
        raise ValueError('release commit differs from the SDK build outside Package.swift')
    native_targets = sorted(provenance['nativeTargets'])
    checksums = prepared['binaryChecksums']
    if set(checksums) != {BRIDGE, *native_targets}:
        raise ValueError('candidate checksum list does not match the SDK targets')
    manifest = swiftpm_manifest(version, native_targets, checksums)
    committed_manifest = state['files'].get(MANIFEST, {})
    if committed_manifest.get('sha256') != hashlib.sha256(manifest.encode()).hexdigest():
        raise ValueError('commit the generated root Package.swift before finalizing')
    output = candidate / 'Assets'
    if output.exists() or output.is_symlink():
        raise ValueError('release assets already exist')
    name = f'KirinoPlayer-{version.tag}'
    with tempfile.TemporaryDirectory(prefix='sdk-', dir=candidate) as temp:
        stage = Path(temp) / 'Assets'
        stage.mkdir()
        for target, checksum in checksums.items():
            filename = artifact_name(target)
            asset = Path(shutil.copyfile(candidate / 'Binaries' / filename, stage / filename))
            if digest(asset) != checksum:
                raise ValueError(f'candidate binary ZIP changed: {filename}')
        source = source_archive.write_archive(
            ROOT, ROOT / '.local/cache', stage / f'{name}-Source.tar.xz', state)
        sdk = Path(temp) / 'KirinoPlayer'

        def ignore_local_state(directory, names):
            return PACKAGE_LOCAL_STATE.intersection(names) if Path(directory) == package else ()

        shutil.copytree(package, sdk, symlinks=True, ignore=ignore_local_state)
        verify_inventory(sdk, provenance)
        shutil.copyfile(stage / source['path'], sdk / SOURCE_ARCHIVE)
        (sdk / 'README.md').write_text(f'''# KirinoPlayer {version.tag}

XcodeでこのディレクトリをローカルのSwiftパッケージとして追加し、`KirinoPlayer` 製品を選択してください。
パッケージにはmacOS 15.4以降のarm64・x86_64、iOS 18.4以降の実機とApple Silicon上のSimulator向けのarm64スライスが入っています。

`Provenance.json` にビルド時とリリース時のコミットを記録しています。
`CorrespondingSource.tar.xz` にソースと再ビルド手順を収録しています。
ライセンスと依存ライブラリへの変更は、`LICENSE`、`Licenses/`、`Provenance/dependencies/NOTICE.md` を参照してください。
リリースのチェックサムは次のページで確認できます。

{REPOSITORY}/releases/tag/{version.tag}.
''')
        provenance.update(revision=state['revision'], buildRevision=built_from['revision'],
                          releaseTag=version.tag, privateDevelopmentOnly=False,
                          correspondingSource={**source, 'path': SOURCE_ARCHIVE},
                          **package_inventory(sdk))
        (sdk / 'Provenance.json').write_text(json.dumps(provenance, indent=2) + '\n')
        zip_bundle(sdk, stage / f'{name}.zip')
        assets = sorted(stage.iterdir())
        (stage / 'SHA256SUMS').write_text(''.join(f'{digest(asset)}  {asset.name}\n' for asset in assets))
        stage.rename(output)
    print(f'FINALIZED {version.tag} from {state["revision"]}: {len(assets)} assets and SHA256SUMS')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['prepare', 'finalize'])
    parser.add_argument('--package', type=Path, default=ROOT / '.local/packages/KirinoPlayer')
    parser.add_argument('--candidate', type=Path, help='defaults to .local/releases/<SDK tag>')
    args = parser.parse_args()
    try:
        candidate = args.candidate or ROOT / '.local/releases' / read_sdk_version(ROOT).tag
        command = prepare if args.command == 'prepare' else finalize
        command(args.package.resolve(), candidate.parent.resolve() / candidate.name)
    except (OSError, ValueError, KeyError, tarfile.TarError, subprocess.SubprocessError) as error:
        print(f'FAIL release: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
