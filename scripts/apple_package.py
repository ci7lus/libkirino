#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Generate a private, relocatable Swift package with shared native dependencies."""
import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

from apple_consumer import ROOT, build_native, linked, run, verify_prefix
from dependencies import DESTINATIONS, architecture, digest, ensure_archive
import source_archive

BRIDGE = 'KirinoAppleBridge'
SDK_VERSION_FILE = 'SDKVersion.json'
PACKAGE_LOCAL_STATE = frozenset({'.build', '.swiftpm'})


@dataclass(frozen=True)
class SDKVersion:
    version: str
    build: int

    def __post_init__(self):
        number = r'(?:0|[1-9][0-9]*)'
        if not isinstance(self.version, str) or not re.fullmatch(rf'{number}\.{number}\.{number}', self.version):
            raise ValueError('SDK version must use MAJOR.MINOR.PATCH')
        if type(self.build) is not int or self.build < 1:
            raise ValueError('SDK build must be a positive integer')

    @property
    def tag(self):
        return 'v' + self.version


def read_sdk_version(root):
    value = json.loads((root / SDK_VERSION_FILE).read_text())
    return SDKVersion(value['version'], value['build'])


def runtime_closure(entry, directories):
    candidates = {}
    for directory in directories:
        for file in directory.glob('*.dylib'):
            name = subprocess.check_output(['otool', '-D', file], text=True).splitlines()[-1].strip()
            key = Path(name).name
            if key in candidates and digest(candidates[key]) != digest(file):
                raise ValueError(f'ambiguous library: {key}')
            candidates[key] = file.resolve()
    closure, pending = {}, [entry]
    while pending:
        for name in linked(pending.pop()):
            if name.startswith(('/System/Library/', '/usr/lib/')):
                continue
            key = Path(name).name
            if key == entry.name:
                continue
            if not name.startswith('@rpath/') or key not in candidates:
                raise ValueError(f'missing or nonportable library: {name}')
            if key not in closure:
                closure[key] = candidates[key]
                pending.append(candidates[key])
    return closure


def bridge_headers(framework):
    headers = framework / 'Headers'
    headers.mkdir(parents=True)
    source = ROOT / 'apple/Sources/KirinoAppleBridge/include'
    for file in [*source.glob('*.h'), *(ROOT / 'core/include/kirino').glob('*.h')]:
        content = re.sub(r'(["<])kirino/', r'\1KirinoAppleBridge/', file.read_text())
        (headers / file.name).write_text(content)
    for required in ['broadcast.h', 'broadcast_events.h', 'analysis.h', 'dvr.h',
                     'mmt_application_data.h', 'mmt_application_presentation.h']:
        if not (headers / required).is_file():
            raise ValueError(f'missing public header: {required}')
    modules = framework / 'Modules'
    modules.mkdir()
    (modules / 'module.modulemap').write_text(
        'framework ' + (source / 'module.modulemap').read_text())


def rpaths(binary):
    lines = subprocess.check_output(['otool', '-l', binary], text=True).splitlines()
    return [lines[i + 2].strip().split(' ')[1] for i, line in enumerate(lines)
            if line.strip() == 'cmd LC_RPATH']


def prepare_binary(binary, relative_rpath, log):
    for path in rpaths(binary):
        run(['install_name_tool', '-delete_rpath', path, binary], log)
    run(['install_name_tool', '-add_rpath', relative_rpath, binary], log)
    run(['codesign', '--force', '--sign', '-', '--timestamp=none', binary], log)


def validate_binary(binary, destination):
    platform = {'macosx': 'MACOS', 'iphoneos': 'IOS',
                'iphonesimulator': 'IOSSIMULATOR'}[DESTINATIONS[destination][0]]
    minimum = DESTINATIONS[destination][2]
    version = subprocess.check_output(['xcrun', 'vtool', '-show-build', binary], text=True)
    if not re.search(rf'platform {platform}\s', version) or not re.search(
            rf'minos {re.escape(minimum)}(?:\s|\.0\s)', version):
        raise ValueError(f'wrong platform or minimum OS: {binary.name}')
    if subprocess.check_output(['lipo', '-archs', binary], text=True).strip() != architecture(destination):
        raise ValueError(f'wrong architecture: {binary.name}')
    if any(path.startswith('/') for path in rpaths(binary)):
        raise ValueError(f'absolute runtime search path: {binary.name}')
    data = binary.read_bytes()
    if any(marker in data for marker in (os.fsencode(ROOT) + b'/', b'/Users/', b'/home/',
                                         b'/private/var/folders/', b'/.local/')):
        raise ValueError(f'private build path in {binary.name}')


def validate_exports(binary, prefix, headers):
    pattern = re.compile(r'\b(' + re.escape(prefix) + r'\w+)\s*\(')
    declared = {'_' + name for header in headers for name in pattern.findall(header.read_text())}
    symbols = subprocess.check_output(['xcrun', 'nm', '-gUj', binary], text=True).splitlines()
    unexpected = sorted(set(symbols) - declared)
    if not symbols or unexpected:
        raise ValueError(f'expected only public C exports in {binary.name}; unexpected: {unexpected}')


def framework_name(library):
    return 'KirinoNative_' + re.sub(r'[^A-Za-z0-9_]', '_',
                                   library.removeprefix('lib').removesuffix('.dylib'))


def framework_install_name(name, destination):
    version = 'Versions/A/' if DESTINATIONS[destination][0] == 'macosx' else ''
    return f'@rpath/{name}.framework/{version}{name}'


def finish_framework(framework, destination, install_names, log, sdk_version):
    name = framework.stem
    binary = framework / name
    install_name = framework_install_name(name, destination)
    run(['install_name_tool', '-id', install_name, binary], log)
    for dependency in linked(binary):
        if dependency in install_names:
            run(['install_name_tool', '-change', dependency, install_names[dependency], binary], log)
    allowed = {*install_names.values(), install_name}
    for dependency in linked(binary):
        if dependency not in allowed and not dependency.startswith(('/System/Library/', '/usr/lib/')):
            raise ValueError(f'unmapped framework dependency: {dependency}')
    metadata = {'CFBundleExecutable': name,
                'CFBundleIdentifier': 'io.github.ci7lus.libkirino.framework.' + name.replace('_', '-').lower(),
                'CFBundleName': name, 'CFBundlePackageType': 'FMWK',
                'CFBundleInfoDictionaryVersion': '6.0', 'CFBundleVersion': str(sdk_version.build),
                'CFBundleShortVersionString': sdk_version.version}
    macos = DESTINATIONS[destination][0] == 'macosx'
    if macos:
        metadata['LSMinimumSystemVersion'] = DESTINATIONS[destination][2]
        metadata['CFBundleSupportedPlatforms'] = ['MacOSX']
        version = framework / 'Versions/A'
        (version / 'Resources').mkdir(parents=True)
        for child in list(framework.iterdir()):
            if child.name != 'Versions':
                child.rename(version / child.name)
                child.symlink_to(f'Versions/Current/{child.name}')
        (framework / 'Versions/Current').symlink_to('A')
        (framework / 'Resources').symlink_to('Versions/Current/Resources')
        info = version / 'Resources/Info.plist'
        binary = version / name
    else:
        metadata['MinimumOSVersion'] = DESTINATIONS[destination][2]
        metadata['CFBundleSupportedPlatforms'] = ['iPhoneOS' if destination == 'ios-arm64' else 'iPhoneSimulator']
        info = framework / 'Info.plist'
    info.write_bytes(plistlib.dumps(metadata))
    symbols = {line.split()[-1].split('$')[0]
               for line in subprocess.check_output(['xcrun', 'nm', '-u', binary], text=True).splitlines()
               if line.split()}
    if symbols & {'_stat', '_fstat', '_lstat', '_fstatat'}:
        shutil.copy2(ROOT / 'apple/Sources/KirinoPlayer/PrivacyInfo.xcprivacy',
                     info.parent / 'PrivacyInfo.xcprivacy')
    prepare_binary(binary, '@loader_path/../../..' if macos
                   else '@loader_path/..', log)
    validate_binary(binary, destination)
    run(['codesign', '--force', '--sign', '-', '--timestamp=none', framework], log)


def native_frameworks(closure, destination, root, log, sdk_version):
    names = {name: framework_name(name) for name in closure}
    if len({name.lower() for name in names.values()}) != len(names):
        raise ValueError('native framework name collision')
    install_names = {
        subprocess.check_output(['otool', '-D', source], text=True).splitlines()[-1].strip():
        framework_install_name(names[name], destination)
        for name, source in closure.items()
    }
    frameworks = {}
    for name, source in closure.items():
        framework = root / f'{names[name]}.framework'
        framework.mkdir()
        shutil.copy2(source, framework / names[name])
        finish_framework(framework, destination, install_names, log, sdk_version)
        frameworks[name] = framework
    return frameworks


def build_slice(destination, prefix, root, log, jobs, sdk_version):
    root.mkdir(parents=True, exist_ok=True)
    build_native(destination, prefix, root, log, jobs, 'Release', package_archives=True)
    sdk, triple, _ = DESTINATIONS[destination]
    sdk_path = subprocess.check_output(['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
    framework = root / f'{BRIDGE}.framework'
    if framework.exists():
        shutil.rmtree(framework)
    bridge_headers(framework)
    binary = framework / BRIDGE
    source = ROOT / 'apple/Sources/KirinoAppleBridge'
    run(['xcrun', '--sdk', sdk, 'clang++', '-dynamiclib', '-std=c++20', '-fobjc-arc', '-O2',
         '-target', triple, '-isysroot', sdk_path, '-Wl,-headerpad_max_install_names',
         '-install_name', f'@rpath/{BRIDGE}.framework/{BRIDGE}',
         '-Wl,-exported_symbol,_kirino_*',
         '-I', source / 'include', '-I', ROOT / 'core/src',
         '-I', prefix / 'include', *sorted(source.rglob('*.mm')),
         '-Xlinker', '-force_load', '-Xlinker', root / 'core/libkirino_core.a',
         '-Xlinker', '-force_load', '-Xlinker', root / 'core/libkirino_analysis.a',
         '-L', prefix / 'lib', '-lavformat', '-lavcodec', '-lavfilter', '-lavutil', '-lswscale', '-lswresample',
         '-laribcaption', '-laribtlv', '-liconv', '-lz',
         '-framework', 'Foundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
         '-framework', 'AudioToolbox', '-framework', 'CoreGraphics', '-framework', 'IOSurface',
         '-framework', 'Metal', '-o', binary], log)
    validate_exports(binary, 'kirino_', (framework / 'Headers').glob('*.h'))
    closure = runtime_closure(binary, [prefix / 'lib'])
    libraries = root / 'libraries'
    if libraries.exists():
        shutil.rmtree(libraries)
    libraries.mkdir()
    frameworks = native_frameworks(closure, destination, libraries, log, sdk_version)
    install_names = {
        subprocess.check_output(['otool', '-D', source], text=True).splitlines()[-1].strip():
        framework_install_name(frameworks[name].stem, destination)
        for name, source in closure.items()
    }
    finish_framework(framework, destination, install_names, log, sdk_version)
    return framework, frameworks


def merge_macos_frameworks(frameworks, root, log):
    if len(frameworks) == 1:
        return frameworks[0]
    name = frameworks[0].stem
    binary_path = Path('Versions/A') / name

    def contents(framework):
        return {str(file.relative_to(framework)): digest(file)
                for file in (framework / 'Versions/A').rglob('*')
                if file.is_file() and file.relative_to(framework) != binary_path
                and '_CodeSignature' not in file.parts}

    expected = contents(frameworks[0])
    if any(framework.stem != name or contents(framework) != expected for framework in frameworks[1:]):
        raise ValueError(f'macOS framework resources or headers differ: {name}')
    merged = root / frameworks[0].name
    if merged.exists():
        shutil.rmtree(merged)
    shutil.copytree(frameworks[0], merged, symlinks=True)
    run(['lipo', '-create', *(framework / binary_path for framework in frameworks),
         '-output', merged / binary_path], log)
    run(['codesign', '--force', '--sign', '-', '--timestamp=none', merged], log)
    return merged


def package_manifest(native_targets, *, remote_artifacts=None):
    targets = [BRIDGE, *native_targets]
    dependencies = json.dumps(targets)
    if len(targets) > 1:
        dependencies = '[\n' + ''.join(f'        "{name}",\n' for name in targets) + '      ]'
    if remote_artifacts is None:
        binaries = '\n'.join(f'    .binaryTarget(\n'
                             f'      name: "{name}",\n'
                             f'      path: "Artifacts/{name}.xcframework"),'
                             for name in targets)
        source_path = ''
    else:
        binaries = '\n'.join(f'    .binaryTarget(\n'
                             f'      name: "{name}",\n'
                             f'      url:\n'
                             f'        "{remote_artifacts[name][0]}",\n'
                             f'      checksum: "{remote_artifacts[name][1]}"),'
                             for name in targets)
        source_path = '\n      path: "apple/Sources/KirinoPlayer",'
    return f'''// swift-tools-version: 6.0
// SPDX-License-Identifier: MPL-2.0
import PackageDescription

let package = Package(
  name: "KirinoPlayer",
  platforms: [.macOS("15.4"), .iOS("18.4")],
  products: [.library(name: "KirinoPlayer", targets: ["KirinoPlayer"])],
  targets: [
{binaries}
    .target(
      name: "KirinoPlayer",
      dependencies: {dependencies},{source_path}
      resources: [.copy("Output/Shaders"), .copy("PrivacyInfo.xcprivacy")]),
  ]
)
'''


def package_inventory(root):
    root = root.resolve()
    files, symlinks = {}, {}
    paths = []
    for entry in root.iterdir():
        if entry.name in PACKAGE_LOCAL_STATE:
            continue
        paths.append(entry)
        if entry.is_dir() and not entry.is_symlink():
            paths.extend(entry.rglob('*'))
    for path in sorted(paths):
        name = path.relative_to(root).as_posix()
        if path.is_symlink():
            link = os.readlink(path)
            if Path(link).is_absolute() or not path.resolve(strict=True).is_relative_to(root):
                raise ValueError(f'unsafe package symlink: {name}')
            symlinks[name] = link
        if path.is_file() and name != 'Provenance.json':
            files[name] = digest(path)
    return {'files': files, 'symlinks': symlinks}


def generate(args):
    bindings = {}
    lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
    for binding in args.prefix:
        destination, path = binding.split('=', 1)
        if destination not in DESTINATIONS or destination in bindings:
            raise ValueError(f'unknown or repeated destination: {destination}')
        prefix = Path(path).resolve()
        manifest_hash = verify_prefix(prefix, destination)
        identity = json.loads((prefix / 'manifest.json').read_text())['identity']
        if identity['lock']['dependencies'] != lock['dependencies']:
            raise ValueError(f'dependency lock mismatch: {destination}')
        if 'work_source_hashes' in identity:
            raise ValueError('modified-source prefixes need a separate provenance workflow')
        bindings[destination] = (prefix, manifest_hash, identity)
    output = args.output.resolve()
    if output.exists():
        raise ValueError('output already exists; choose a new output directory')
    root = args.build_root.resolve()
    if root == output or root in output.parents or output in root.parents:
        raise ValueError('output and build root must not overlap')
    state = source_archive.snapshot(ROOT)
    input_paths = {str(file.relative_to(ROOT))
                   for folder in ['core', 'apple/Sources', 'dependencies', 'docs']
                   for file in (ROOT / folder).rglob('*')
                   if (file.is_file() or file.is_symlink()) and '__pycache__' not in file.parts}
    input_paths.update([SDK_VERSION_FILE, 'scripts/apple_package.py', 'scripts/apple_consumer.py',
                        'scripts/dependencies.py', 'scripts/source_archive.py'])
    missing = input_paths - state['files'].keys()
    if missing:
        raise ValueError(f'build source paths absent from snapshot; stage new inputs first: {sorted(missing)}')
    sdk_version = read_sdk_version(ROOT)
    for name, dependency in lock['dependencies'].items():
        ensure_archive(name, dependency)
    root.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    log = root / 'build.log'
    log.write_text('')
    stage = Path(tempfile.mkdtemp(prefix='package-', dir=root))
    artifacts = stage / 'Artifacts'
    artifacts.mkdir()
    slices, library_names = {}, None
    try:
        for destination, (prefix, _, _) in bindings.items():
            framework, libraries = build_slice(destination, prefix, root / destination, log,
                                               args.jobs, sdk_version)
            names = sorted(libraries)
            if library_names is not None and names != library_names:
                raise ValueError('destinations have different native runtime closures')
            library_names = names
            slices[destination] = (framework, libraries)
        native_targets = {framework_name(name): name for name in library_names}
        for target, name in {BRIDGE: None, **native_targets}.items():
            command = ['xcodebuild', '-create-xcframework']
            macos_frameworks = []
            for destination, (framework, libraries) in slices.items():
                selected = framework if name is None else libraries[name]
                if DESTINATIONS[destination][0] == 'macosx':
                    macos_frameworks.append(selected)
                else:
                    command += ['-framework', selected]
            if macos_frameworks:
                command += ['-framework', merge_macos_frameworks(
                    macos_frameworks, root / 'macos-universal', log)]
            run([*command, '-output', artifacts / f'{target}.xcframework'], log)
        for framework in artifacts.rglob('*.framework'):
            run(['codesign', '--force', '--sign', '-', '--timestamp=none', framework], log)
        shutil.copytree(ROOT / 'apple/Sources/KirinoPlayer', stage / 'Sources/KirinoPlayer')
        (stage / 'Package.swift').write_text(package_manifest(native_targets))
        shutil.copy2(ROOT / 'LICENSE', stage / 'LICENSE')
        shutil.copytree(ROOT / 'dependencies', stage / 'Provenance/dependencies')
        shutil.copytree(ROOT / 'docs', stage / 'Provenance/docs')
        (stage / 'README.md').write_text('''# KirinoPlayerのローカル開発用パッケージ

このディレクトリをローカルのSwiftパッケージとして追加し、`KirinoPlayer` 製品を選択してください。
Xcodeがブリッジとネイティブ依存ライブラリのフレームワークを自動で組み込みます。
`KIRINO_*` 環境変数やリンカーの検索パスの設定、手動のコピーフェーズは不要です。
`Provenance.json` に記載したビルド先だけを収録しています。

パッケージ内のSwiftソースは編集できます。ネイティブコードやブリッジを変更したら、
対応するソースツリーで `scripts/apple_package.py` を実行し、ネイティブ成果物を再生成してください。
`Provenance.json` には、リビジョン、未コミットの変更の有無、ソースのハッシュ、
依存ライブラリの元のインストール先にあるマニフェストのハッシュ、依存関係の固定情報を記録しています。
対応するソースチェックアウトとツールチェーンを使ってください。
`CorrespondingSource.tar.xz` には、Gitインデックスに基づくソース一式と、依存ライブラリのアーカイブ、
ライセンス、ロックファイル、パッチ、再ビルド用スクリプトを収録しています。
`SOURCE-MANIFEST.json` の一覧を使用するため、Gitなしで再ビルドできます。必要なツールは `REBUILD.md` を参照してください。
ソースアーカイブのハッシュは `Provenance.json` に記録しています。
`scripts/dependencies.py` で依存ライブラリをビルドし、ビルド先ごとに `--prefix DESTINATION=PATH` を1つ指定してください。
`--output` には新しい出力先を指定し、ネイティブビルドの `--build-root` キャッシュを再利用してください。
ソースURL、ライセンス、パッチ、依存ライブラリの再ビルド、検証範囲は
`Provenance/docs/development.md` と `Provenance/dependencies/NOTICE.md` を参照してください。

libkirinoには `LICENSE` が適用されます。
`Licenses/` には、ビルド先ごとに依存ライブラリのライセンス本文とファイルの告知を収録しています。
ネイティブライブラリは動的リンクです。
この成果物は非公開の開発用です。一般配布やストアの要件への適合は、この成果物が示す範囲に含まれません。
''')
        records = {}
        for destination, (prefix, manifest_hash, identity) in bindings.items():
            shutil.copytree(prefix / 'share/licenses', stage / 'Licenses' / destination)
            records[destination] = {'prefixManifestSHA256': manifest_hash,
                                    'target': identity['target'], 'minimumOS': identity['minimum_os'],
                                    'dependencyLock': identity['lock'], 'sdkVersion': identity['sdk_version']}
            if verify_prefix(prefix, destination) != manifest_hash:
                raise ValueError(f'dependency manifest changed during packaging: {destination}')
        corresponding_source = source_archive.write_archive(
            ROOT, ROOT / '.local/cache', stage / 'CorrespondingSource.tar.xz', state)
        record = {'schema': 1, 'privateDevelopmentOnly': True,
                  'revision': state['revision'], 'dirty': state['dirty'],
                  'packageVersion': asdict(sdk_version),
                  'correspondingSource': corresponding_source,
                  'generatorSHA256': digest(Path(__file__)), 'destinations': records,
                  'nativeTargets': native_targets,
                  'sourceHashes': {name: entry['sha256'] for name, entry in state['files'].items()
                                   if name.startswith(('core/', 'apple/Sources/'))
                                   and 'sha256' in entry},
                  **package_inventory(stage)}
        (stage / 'Provenance.json').write_text(json.dumps(record, indent=2) + '\n')
        shutil.move(stage, output)
        (root / 'report.json').write_text(json.dumps(
            {'package': str(output), 'destinations': list(bindings), 'log': str(log)}, indent=2) + '\n')
        print(f'GENERATED {output}; native closure {len(native_targets)} libraries')
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--prefix', action='append', required=True, metavar='DESTINATION=PATH')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--build-root', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    try:
        generate(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f'FAIL package: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
