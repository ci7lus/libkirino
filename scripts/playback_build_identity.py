#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Create path-free Debug evidence for actual selected consumer inputs."""
import hashlib
import json
from pathlib import Path
import re
import subprocess


def hash_files(root, files):
    digest = hashlib.sha256()
    for file in sorted(files, key=lambda p: p.relative_to(root).as_posix()):
        digest.update(file.relative_to(root).as_posix().encode() + b'\0')
        with file.open('rb') as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                digest.update(chunk)
        digest.update(b'\0')
    return digest.hexdigest()


def input_files(folders):
    files = []
    for folder in folders:
        if folder.is_file():
            files.append(folder)
        elif folder.is_dir():
            files.extend(path for path in folder.rglob('*') if path.is_file()
                         and not any(part.startswith('.') or part.endswith('.xcodeproj')
                                     for part in path.relative_to(folder).parts)
                         and path.name != 'BuildIdentity.json')
    return files


def source_identity(root, folders):
    files = input_files(folders)
    revision, dirty = None, None
    try:
        value = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, stderr=subprocess.DEVNULL, text=True).strip()
        tracked = subprocess.check_output(['git', 'ls-files', '--', *folders], cwd=root, stderr=subprocess.DEVNULL)
        if tracked and re.fullmatch(r'[0-9a-f]{40,64}', value):
            revision = value
            dirty = bool(subprocess.check_output(['git', 'status', '--porcelain', '--', *folders],
                                                 cwd=root, stderr=subprocess.DEVNULL))
    except (OSError, subprocess.CalledProcessError):
        pass
    return {'revision': revision, 'dirty': dirty, 'inputsSHA256': hash_files(root, files)}


def generate(root, sample, library, native_files, dependency, configuration, *, sample_inputs=None,
             reader_extensions=None):
    if configuration != 'Debug':
        return None
    sample_identity = source_identity(root, [sample])
    if sample_inputs is not None:
        sample_identity['inputsSHA256'] = hash_files(sample_inputs, input_files([sample_inputs]))
    if reader_extensions is not None:
        # XcodeGen creates the registration plists after this resource is written.
        digest = hashlib.sha256(bytes.fromhex(sample_identity['inputsSHA256']))
        digest.update(b'\0reader-extensions\0')
        digest.update(b'\0'.join(name.encode() for name in sorted(set(reader_extensions))))
        sample_identity['inputsSHA256'] = digest.hexdigest()
    # A selected editable package is hashed as it is, without changing provenance.
    library_root = root if library.is_relative_to(root) else library
    library_identity = source_identity(library_root, [library / 'Sources', library / 'Package.swift'])
    native = hashlib.sha256()
    for file in sorted(native_files, key=lambda p: p.name):
        native.update(file.name.encode() + b'\0')
        with file.open('rb') as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                native.update(chunk)
    return {'schemaVersion': 1, 'sample': sample_identity, 'library': library_identity,
            'nativeSHA256': native.hexdigest(),
            'dependencySHA256': hashlib.sha256(dependency.read_bytes()).hexdigest()}
