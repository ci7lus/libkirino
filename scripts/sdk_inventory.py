# SPDX-License-Identifier: MPL-2.0
"""Canonical mtree inventories for release SDK packages."""
import hashlib
import os
from pathlib import Path
import stat

from dependencies import digest


PACKAGE_LOCAL_STATE = frozenset({'.build', '.swiftpm'})
PACKAGE_METADATA = frozenset({'SBOM.spdx.jsonld', 'Package.mtree'})


def _escape(value):
    # mtree uses octal escapes for whitespace, backslashes and non-ASCII bytes.
    return ''.join(chr(byte) if 33 <= byte <= 126 and byte not in (35, 61, 92)
                   else f'\\{byte:03o}' for byte in os.fsencode(value))


def _metadata(package, required):
    for name in PACKAGE_METADATA:
        path = package / name
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            if required:
                raise ValueError(f'missing package metadata: {name}') from None
            continue
        if not stat.S_ISREG(mode):
            raise ValueError(f'package metadata must be a regular file: {name}')


def _inventory(package):
    package = package.resolve(strict=True)
    lines = ['#mtree', '. type=dir']
    count = 0

    def walk(directory):
        nonlocal count
        for path in sorted(directory.iterdir(), key=lambda p: os.fsencode(p.name)):
            relative = path.relative_to(package)
            if relative.parts[0] in PACKAGE_LOCAL_STATE | PACKAGE_METADATA:
                continue
            info = path.lstat()
            entry = _escape('./' + relative.as_posix())
            if stat.S_ISLNK(info.st_mode):
                target = os.readlink(path)
                try:
                    resolved = path.resolve(strict=True)
                    resolved_relative = resolved.relative_to(package)
                except (OSError, RuntimeError, ValueError):
                    raise ValueError(f'unsafe or dangling package symlink: {relative}') from None
                if not resolved_relative.parts or resolved_relative.parts[0] in PACKAGE_LOCAL_STATE | PACKAGE_METADATA:
                    raise ValueError(f'package symlink targets excluded content: {relative}')
                # Check every lexical hop too: an excluded directory may contain
                # a link back into the inventory, hiding changes in local state.
                pending = list(relative.parts)
                current = package
                hops = 0
                while pending:
                    part = pending.pop(0)
                    current = current / part
                    normalized = Path(os.path.abspath(current))
                    try:
                        inside = normalized.relative_to(package)
                    except ValueError:
                        raise ValueError(f'unsafe package symlink: {relative}') from None
                    if inside.parts and inside.parts[0] in PACKAGE_LOCAL_STATE | PACKAGE_METADATA:
                        raise ValueError(f'package symlink targets excluded content: {relative}')
                    if current.is_symlink():
                        hops += 1
                        if hops > 40:
                            raise ValueError(f'cyclic package symlink: {relative}')
                        link = Path(os.readlink(current))
                        if link.is_absolute():
                            raise ValueError(f'absolute package symlink: {relative}')
                        pending = list(link.parts) + pending
                        current = current.parent
                lines.append(f'{entry} type=link link={_escape(target)}')
            elif stat.S_ISDIR(info.st_mode):
                lines.append(f'{entry} type=dir')
                walk(path)
            elif stat.S_ISREG(info.st_mode):
                lines.append(f'{entry} type=file size={info.st_size} sha256digest={digest(path)}')
                count += 1
            else:
                raise ValueError(f'unsupported package file type: {relative}')

    walk(package)
    return ('\n'.join(lines) + '\n').encode('ascii'), count


def write_inventory(package):
    package = Path(package)
    _metadata(package, required=False)
    content, _ = _inventory(package)
    path = package / 'Package.mtree'
    path.write_bytes(content)
    return digest(path)


def verify_inventory(package, expected_mtree_sha256):
    package = Path(package)
    _metadata(package, required=True)
    actual = (package / 'Package.mtree').read_bytes()
    if hashlib.sha256(actual).hexdigest() != expected_mtree_sha256:
        raise ValueError('Package.mtree SHA256 does not match')
    expected, count = _inventory(package)
    if actual != expected:
        raise ValueError('package files or symlinks have changed')
    return count
