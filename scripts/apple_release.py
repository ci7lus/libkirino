#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Prepare the KirinoPlayer SDK and SwiftPM artifacts for a GitHub Release."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from apple_package import ROOT, READER, package_manifest, read_sdk_version, validate_xcframework_symbols
from sdk_inventory import PACKAGE_LOCAL_STATE, verify_inventory, write_inventory
from sdk_sbom import first_party_targets, REPOSITORY, SBOM, SOURCE_ARCHIVE, read_sbom, write_sbom
from dependencies import DESTINATIONS, digest
import source_archive

MANIFEST = 'Package.swift'


def clean_snapshot():
    if not (ROOT / '.git').exists():
        raise ValueError('release preparation requires a Git checkout')
    state = source_archive.snapshot(ROOT)
    if state['dirty']:
        raise ValueError('release preparation requires a clean checkout')
    return state


def built_package(package, version):
    sbom = read_sbom(package)
    if (sbom.release_tag is not None or sbom.version != version.version or sbom.build != version.build
            or sbom.dirty or sbom.destinations.keys() != DESTINATIONS.keys()):
        raise ValueError('build a clean SDK for macOS, iOS devices and iOS Simulator at the current SDK version')
    verify_inventory(package, sbom.mtree_sha256)
    for target in [*first_party_targets(sbom.destinations), *sbom.native_targets]:
        if target != READER:
            validate_xcframework_symbols(package / 'Artifacts' / f'{target}.xcframework')
    archive_path = package / SOURCE_ARCHIVE
    if archive_path.is_symlink() or digest(archive_path) != sbom.source_sha256:
        raise ValueError('SDK package source archive does not match its SBOM')
    with tarfile.open(archive_path, 'r:xz') as archive:
        state = json.load(archive.extractfile(f'{source_archive.PREFIX}/{source_archive.MANIFEST}'))
    if state['dirty'] or state['revision'] != sbom.revision or state['revision'] != sbom.build_revision:
        raise ValueError('SDK package source archive was built at a different revision')
    return sbom, state


def zip_bundle(bundle, output, *, keep_parent=True):
    command = ['/usr/bin/ditto', '-c', '-k', '--norsrc']
    if keep_parent:
        command.append('--keepParent')
    subprocess.run([*command, bundle, output], check=True)


def release_readme(template_name, tag):
    template = (ROOT / 'packaging' / template_name).read_text(encoding='utf-8')
    source_url = f'{REPOSITORY}/releases/download/{tag}/KirinoPlayer-{tag}-Source.tar.xz'
    return template.replace('{{tag}}', tag).replace('{{source_url}}', source_url)


def artifact_name(target):
    return f'{target}.xcframework.zip'


def swiftpm_manifest(version, native_targets, checksums):
    base = f'{REPOSITORY}/releases/download/{version.tag}'
    remote = {target: (f'{base}/{artifact_name(target)}', checksum)
              for target, checksum in checksums.items()}
    return package_manifest(native_targets, remote_artifacts=remote, include_reader=True)


def prepare(package, candidate):
    state = clean_snapshot()
    version = read_sdk_version(ROOT)
    sbom, built_from = built_package(package, version)
    if state != {key: built_from[key] for key in state}:
        raise ValueError('SDK package must be built from the current clean commit')
    if candidate.exists() or candidate.is_symlink():
        raise ValueError('candidate directory already exists')
    if candidate.is_relative_to(package):
        raise ValueError('candidate directory must be outside the SDK package')
    targets = [*first_party_targets(sbom.destinations), *sorted(sbom.native_targets)]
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
        (payload / 'README.md').write_text(
            release_readme('xcframework.md.in', version.tag), encoding='utf-8')
        checksums = {}
        for target in targets:
            framework = f'{target}.xcframework'
            shutil.copytree(artifacts / framework, payload / framework, symlinks=True)
            output = binaries / artifact_name(target)
            zip_bundle(payload, output, keep_parent=False)
            checksums[target] = digest(output)
            shutil.rmtree(payload / framework)
        verify_inventory(package, sbom.mtree_sha256)
        if digest(package / SBOM) != sbom.document_sha256:
            raise ValueError('SDK SBOM changed during release preparation')
        (stage / MANIFEST).write_text(swiftpm_manifest(version, sbom.native_targets, checksums))
        (stage / 'Prepared.json').write_text(json.dumps({
            'buildSbomSHA256': sbom.document_sha256,
            'binaryChecksums': checksums,
        }, indent=2) + '\n')
        stage.rename(candidate)
    print(f'PREPARED {version.tag} from {state["revision"]}: {len(targets)} XCFramework ZIPs')


def without_manifest(files):
    return {path: entry for path, entry in files.items() if path != MANIFEST}


def finalize(package, candidate, *, expected_build_revision=None):
    state = clean_snapshot()
    version = read_sdk_version(ROOT)
    sbom, built_from = built_package(package, version)
    if expected_build_revision is not None and sbom.build_revision != expected_build_revision:
        raise ValueError('SDK SBOM build revision does not match the expected build revision')
    prepared = json.loads((candidate / 'Prepared.json').read_text())
    if prepared['buildSbomSHA256'] != sbom.document_sha256:
        raise ValueError('SDK package differs from the build used to prepare the manifest')
    if without_manifest(state['files']) != without_manifest(built_from['files']):
        raise ValueError('release commit differs from the SDK build outside Package.swift')
    native_targets = sbom.native_targets
    checksums = prepared['binaryChecksums']
    if set(checksums) != {*first_party_targets(sbom.destinations), *native_targets}:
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
        verify_inventory(sdk, sbom.mtree_sha256)
        if digest(sdk / SBOM) != sbom.document_sha256:
            raise ValueError('SDK SBOM changed during release finalization')
        shutil.copyfile(stage / source['path'], sdk / SOURCE_ARCHIVE)
        (sdk / 'README.md').write_text(
            release_readme('sdk.md.in', version.tag), encoding='utf-8')
        write_inventory(sdk)
        write_sbom(sdk, version, sbom.build_revision, source, sbom.destinations, sbom.native_targets,
                   checksums=checksums)
        shutil.copyfile(sdk / SBOM, stage / f'{name}.spdx.jsonld')
        zip_bundle(sdk, stage / f'{name}.zip')
        assets = sorted(stage.iterdir())
        (stage / 'SHA256SUMS').write_text(''.join(f'{digest(asset)}  {asset.name}\n' for asset in assets))
        stage.rename(output)
    print(f'FINALIZED {version.tag} from {state["revision"]}: {len(assets)} assets and SHA256SUMS')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['prepare', 'finalize'])
    parser.add_argument('--package', type=Path, default=ROOT / '.local/packages/KirinoPlayer')
    parser.add_argument('--candidate', type=Path, help='defaults to .local/releases/<SDK tag>')
    parser.add_argument('--expected-build-revision', help='require this SDK build commit when finalizing')
    args = parser.parse_args(argv)
    if args.command == 'prepare' and args.expected_build_revision is not None:
        parser.error('--expected-build-revision requires finalize')
    try:
        candidate = args.candidate or ROOT / '.local/releases' / read_sdk_version(ROOT).tag
        package = args.package.resolve()
        candidate = candidate.parent.resolve() / candidate.name
        if args.command == 'prepare':
            prepare(package, candidate)
        else:
            finalize(package, candidate, expected_build_revision=args.expected_build_revision)
    except (OSError, ValueError, KeyError, tarfile.TarError, subprocess.SubprocessError) as error:
        print(f'FAIL release: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
