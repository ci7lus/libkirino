# SPDX-License-Identifier: MPL-2.0
import io
import json
import os
from pathlib import Path, PurePosixPath
import stat
import subprocess
import tarfile

from dependencies import archive_name, digest

MANIFEST = 'SOURCE-MANIFEST.json'
PREFIX = 'libkirino-source'
REBUILD = (
    '# ソースパッケージの再ビルド\n\n'
    '開発手順に記載したXcode/Metalツールチェーン、Python、CMake、Ninja、make、patchをインストールしてください。  \n'
    '依存ライブラリの元のアーカイブは `upstream/` にあります。  \n'
    '`scripts/dependencies.py` がアーカイブを検証し、ソースをダウンロードせずに通常のキャッシュにコピーします。  \n'
    'macOSとiOS向けのパッケージを再ビルドするには `./scripts/build_package.sh` を実行してください。  \n'
    '個々のターゲットの手順は `docs/development.md` を参照してください。  \n'
    '`SOURCE-MANIFEST.json` にはGitを使わずに参照できる出力ツリーの一覧と、元のリビジョン、未コミットの変更の有無、ソースのハッシュ、安全なリンクを記録しています。  \n'
    '依存ライブラリには元のライセンスが適用され、適用した変更は `lock.json` とパッチで確認できます。  \n'
    '変更と差し替えの手順は `dependencies/NOTICE.md` と `packaging/REBUILD.md` を参照してください。  \n'
    'SDKとビルドツールは収録していません。  \n'
    'ソースを再構成できることは、バイナリがバイト単位で一致することやストアに受け入れられることを保証しません。\n'
)


def validate_source_name(name):
    if not isinstance(name, str) or not name:
        raise ValueError('invalid source path')
    parts = PurePosixPath(name).parts
    if (not parts or PurePosixPath(name).as_posix() != name or PurePosixPath(name).is_absolute() or '..' in parts
            or any(part in {'.git', '.local', '.superpowers'} for part in parts)
            or parts[0] in {MANIFEST, 'REBUILD.md', 'upstream'}):
        raise ValueError(f'unsafe source path: {name}')


def source_path(root, name):
    validate_source_name(name)
    path = root / name
    resolved = path.resolve()
    if not resolved.is_relative_to(root):
        raise ValueError(f'escaping source path: {name}')
    validate_source_name(resolved.relative_to(root).as_posix())
    return path


def describe(root, name):
    path = source_path(root, name)
    if path.is_symlink():
        target = os.readlink(path)
        if Path(target).is_absolute():
            raise ValueError(f'absolute source path link: {name}')
        relative = Path(os.path.normpath(path.parent / target)).relative_to(root).as_posix()
        source_path(root, relative)
        return {'symlink': target, 'mode': 0o777}
    if not path.is_file():
        raise ValueError(f'missing source path: {name}')
    return {'sha256': digest(path), 'mode': stat.S_IMODE(path.stat().st_mode) & 0o777}


def snapshot(root):
    root = root.resolve()
    if (root / '.git').exists():
        names = subprocess.check_output(['git', 'ls-files', '-z'], cwd=root, text=True).split('\0')[:-1]
        if len(names) != len(set(names)):
            raise ValueError('unmerged source paths')
        revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, text=True).strip()
        dirty = bool(subprocess.check_output(['git', 'status', '--porcelain'], cwd=root))
        baseline = None
    else:
        baseline = json.loads((root / MANIFEST).read_text())
        if baseline.get('schema') != 1 or not isinstance(baseline.get('files'), dict):
            raise ValueError('unsupported source manifest')
        names = baseline['files']
        revision, dirty = baseline['revision'], baseline['dirty']
    files = {name: describe(root, name) for name in sorted(names)}
    for name, record in files.items():
        if 'symlink' in record:
            target = Path(os.path.normpath((root / name).parent / record['symlink'])).relative_to(root).as_posix()
            if target not in files and not any(key.startswith(target + '/') for key in files):
                raise ValueError(f'unlisted source path link target: {name}')
    return {'schema': 1, 'revision': revision,
            'dirty': bool(dirty or baseline and files != baseline['files']), 'files': files}


def add_bytes(archive, name, data, mode=0o644):
    info = tarfile.TarInfo(f'{PREFIX}/{name}')
    info.mode, info.size = mode, len(data)
    archive.addfile(info, io.BytesIO(data))


def write_archive(root, cache, output, state):
    root = root.resolve()
    if snapshot(root)['files'] != state['files']:
        raise ValueError('source changed during package build')
    if output.exists():
        raise ValueError('source archive output already exists')
    lock = json.loads((root / 'dependencies/lock.json').read_text())
    upstream = {}
    for name, dependency in lock['dependencies'].items():
        filename = archive_name(name, dependency)
        path = cache / filename
        if not path.is_file() or digest(path) != dependency['sha256']:
            raise ValueError(f'upstream source checksum mismatch: {name}')
        upstream[filename] = {'sha256': dependency['sha256'], 'dependency': name}
        for patch in dependency['patches']:
            if (patch['path'] not in state['files']
                    or state['files'][patch['path']].get('sha256') != patch['sha256']):
                raise ValueError(f'patch source checksum mismatch: {patch["path"]}')
    manifest = {**state, 'upstream': upstream}
    output.parent.mkdir(parents=True, exist_ok=True)
    try:
        with tarfile.open(output, 'w:xz') as archive:
            for name, record in state['files'].items():
                if 'symlink' in record:
                    info = tarfile.TarInfo(f'{PREFIX}/{name}')
                    info.type, info.mode, info.linkname = tarfile.SYMTYPE, record['mode'], record['symlink']
                    archive.addfile(info)
                else:
                    info = tarfile.TarInfo(f'{PREFIX}/{name}')
                    info.mode, info.size = record['mode'], (root / name).stat().st_size
                    with (root / name).open('rb') as source:
                        archive.addfile(info, source)
            for filename in sorted(upstream):
                path = cache / filename
                info = tarfile.TarInfo(f'{PREFIX}/upstream/{filename}')
                info.mode, info.size = 0o644, path.stat().st_size
                with path.open('rb') as source:
                    archive.addfile(info, source)
            add_bytes(archive, MANIFEST, (json.dumps(manifest, indent=2, sort_keys=True) + '\n').encode())
            add_bytes(archive, 'REBUILD.md', REBUILD.encode())
        if (snapshot(root)['files'] != state['files']
                or any(digest(cache / name) != record['sha256'] for name, record in upstream.items())):
            raise ValueError('source changed during archive creation')
    except Exception:
        output.unlink(missing_ok=True)
        raise
    return {'path': output.name, 'sha256': digest(output), 'revision': state['revision'],
            'dirty': state['dirty'], 'sourceFiles': len(state['files']), 'upstreamArchives': len(upstream)}
