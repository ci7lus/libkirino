#!/usr/bin/env python3
"""Build a private source consumer and embed its exact shared-library closure."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from dependencies import DESTINATIONS, digest  # noqa: E402


def run(command, log, env=None):
    with log.open('a') as stream:
        stream.write(repr([str(v) for v in command]) + '\n')
        stream.flush()
        subprocess.run([str(v) for v in command], cwd=ROOT, env=env, stdout=stream,
                       stderr=subprocess.STDOUT, check=True)


def verify_prefix(prefix, destination):
    record = json.loads((prefix / 'manifest.json').read_text())
    if record['identity']['destination'] != destination:
        raise ValueError('dependency destination mismatch')
    for item in record['files']:
        file = prefix / item['path']
        if not file.is_file() or digest(file) != item['sha256']:
            raise ValueError(f'changed dependency artifact: {item["path"]}')
    return digest(prefix / 'manifest.json')


def linked(file):
    output = subprocess.check_output(['otool', '-L', file], text=True)
    return [line.strip().split(' (')[0] for line in output.splitlines()[1:]]


def embed(app, executable, libraries, macos, identity):
    frameworks = app / ('Contents/Frameworks' if macos else 'Frameworks')
    frameworks.mkdir(exist_ok=True, parents=True)
    candidates = {}
    for folder in libraries:
        for file in folder.glob('*.dylib'):
            name = subprocess.check_output(['otool', '-D', file], text=True).splitlines()[-1].strip()
            if name.startswith('@rpath/'):
                key = Path(name).name
                if key in candidates and digest(candidates[key]) != digest(file):
                    raise ValueError(f'ambiguous dylib: {key}')
                candidates[key] = file.resolve()
    # Follow only the actual load closure. Disabled avdevice, for example, is
    # installed upstream but has no role in playback and must not be required.
    for file in frameworks.glob('*.dylib'):
        file.unlink()
    pending = [executable, *executable.parent.glob('*.dylib')]
    copied = set()
    while pending:
        binary = pending.pop()
        for name in linked(binary):
            key = Path(name).name
            if not name.startswith('@rpath/') or key in copied:
                continue
            if (executable.parent / key).is_file():
                continue
            if key not in candidates:
                raise ValueError(f'missing shared dependency: {key}')
            target = frameworks / key
            shutil.copy2(candidates[key], target)
            copied.add(key)
            pending.append(target)
    # Remove development absolute rpaths from copied libraries. This makes the
    # embedded closure, not another checkout's libraries, satisfy every load.
    for file in frameworks.glob('*.dylib'):
        output = subprocess.check_output(['otool', '-l', file], text=True).splitlines()
        paths = [output[i + 2].strip().split(' ')[1] for i, line in enumerate(output)
                 if line.strip() == 'cmd LC_RPATH']
        for path in paths:
            if path.startswith('/'):
                subprocess.run(['install_name_tool', '-delete_rpath', path, file], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        subprocess.run(['codesign', '--force', '--sign', identity, file], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    return frameworks


def build(args):
    started = time.monotonic()
    destination = args.destination
    prefix = args.deps_prefix.resolve()
    manifest_hash = verify_prefix(prefix, destination)
    root = args.build_root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    log = root / 'build.log'
    log.write_text('')
    sdk, _, minimum = DESTINATIONS[destination]
    macos = destination == 'macos-arm64'
    env = os.environ.copy()
    env.update(KIRINO_DEPS_PREFIX=str(prefix), KIRINO_CORE_BUILD=str(root / 'core'),
               KIRINO_DEINTERLACE_BUILD=str(root / 'deinterlace'))
    configure = ['-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Debug', '-DBUILD_TESTING=OFF',
                 '-DCMAKE_OSX_ARCHITECTURES=arm64', f'-DCMAKE_OSX_DEPLOYMENT_TARGET={minimum}']
    if not macos:
        sdk_path = subprocess.check_output(['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
        configure += ['-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
                      f'-DCMAKE_OSX_SYSROOT={sdk_path}']
    cmake = shutil.which('cmake')
    if not cmake:
        raise ValueError('CMake >=3.28 required')
    for source, subdir, key, targets in [
        (ROOT, 'core', 'KIRINO_DEPS_PREFIX', ['kirino_core']),
        (ROOT / 'deinterlace', 'deinterlace', 'KD_FFMPEG_PREFIX', ['KirinoDeinterlace']),
    ]:
        run([cmake, '-S', source, '-B', root / subdir, *configure, f'-D{key}={prefix}'], log, env)
        run([cmake, '--build', root / subdir, '--target', *targets, '--parallel', str(args.jobs)], log, env)
    native_seconds = time.monotonic() - started
    tool = shutil.which('xcodegen')
    required = json.loads((ROOT / 'dependencies/lock.json').read_text())['tools']['xcodegen']['version']
    if not tool or subprocess.check_output([tool, '--version'], text=True).strip() != f'Version: {required}':
        raise ValueError(f'XcodeGen {required} required')
    project = ROOT / 'examples/apple-player/KirinoExample.xcodeproj'
    run([tool, 'generate', '--spec', ROOT / 'examples/apple-player/project.yml'], log, env)
    scheme = 'KirinoMac' if macos else 'KirinoIOS'
    generic = {'macos-arm64': 'macOS', 'ios-arm64': 'iOS', 'ios-simulator-arm64': 'iOS Simulator'}[destination]
    xcode_started = time.monotonic()
    signing = (['CODE_SIGNING_ALLOWED=YES', f'DEVELOPMENT_TEAM={args.development_team}',
                'CODE_SIGN_STYLE=Automatic'] if args.development_team else ['CODE_SIGNING_ALLOWED=NO'])
    run(['xcodebuild', '-project', project, '-scheme', scheme, '-configuration', 'Debug',
         '-destination', f'generic/platform={generic}', '-derivedDataPath', root / 'xcode',
         '-jobs', str(args.jobs), 'ARCHS=arm64', *signing, 'build'], log, env)
    xcode_seconds = time.monotonic() - xcode_started
    product_dir = 'Debug' if macos else f'Debug-{sdk}'
    app = root / f'xcode/Build/Products/{product_dir}/{scheme}.app'
    info = app / ('Contents/Info.plist' if macos else 'Info.plist')
    metadata = plistlib.loads(info.read_bytes())
    executable = app / ('Contents/MacOS' if macos else '') / metadata['CFBundleExecutable']
    assembly_started = time.monotonic()
    identity = '-'
    entitlements = []
    if args.development_team:
        certificate = root / 'signer-'
        Path(str(certificate) + '0').unlink(missing_ok=True)
        subprocess.run(['codesign', '-d', f'--extract-certificates={certificate}', app], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        # Select the exact leaf certificate already chosen by Xcode. Display
        # names can be shared by multiple valid development certificates.
        identity = hashlib.sha1(Path(str(certificate) + '0').read_bytes()).hexdigest()
        file = root / 'entitlements.plist'
        file.write_bytes(subprocess.check_output(['codesign', '-d', '--entitlements', ':-', app],
                                                stderr=subprocess.DEVNULL))
        entitlements = ['--entitlements', file]
    frameworks = embed(app, executable, [root / 'core', root / 'deinterlace', prefix / 'lib'], macos, identity)
    binaries = [executable, *executable.parent.glob('*.dylib'), *frameworks.glob('*.dylib')]
    for binary in binaries:
        for name in linked(binary):
            if name.startswith('@rpath/'):
                if not any((folder / Path(name).name).is_file()
                           for folder in (frameworks, executable.parent)):
                    raise ValueError(f'unembedded runtime dependency: {name}')
            elif not name.startswith(('/System/Library/', '/usr/lib/')):
                raise ValueError(f'nonportable dependency: {name}')
    for name in ['libkirino_core.dylib', 'libKirinoDeinterlace.dylib']:
        if not (frameworks / name).is_file():
            raise ValueError(f'missing {name}')
    for binary in binaries:
        version = subprocess.check_output(['xcrun', 'vtool', '-show-build', binary], text=True)
        platform = {'macos-arm64': 'MACOS', 'ios-arm64': 'IOS', 'ios-simulator-arm64': 'IOSSIMULATOR'}[destination]
        if not re.search(rf'platform {platform}\s', version) or not re.search(rf'minos {re.escape(minimum)}(?:\s|\.0\s)', version):
            raise ValueError(f'wrong target/minimum OS: {binary.name}')
    subprocess.run(['codesign', '--force', '--sign', identity, *entitlements, app], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    record = {'destination': destination, 'app': str(app), 'executable': str(executable),
              'dependencyManifestSHA256': manifest_hash, 'nativeSeconds': native_seconds,
              'xcodeSeconds': xcode_seconds, 'assemblySeconds': time.monotonic() - assembly_started,
              'elapsedSeconds': time.monotonic() - started,
              'embedded': {f.name: digest(f) for f in frameworks.glob('*.dylib')},
              'runtime': 'unperformed', 'log': str(log)}
    if args.fixture and macos:
        env['KIRINO_CONSUMER_CHECK'] = str(args.fixture.resolve())
        env['DYLD_PRINT_LIBRARIES'] = '1'
        result = subprocess.run([executable], env=env, capture_output=True, text=True, timeout=30)
        (root / 'runtime.log').write_text(result.stdout + result.stderr)
        if result.returncode or 'consumer tracks=' not in result.stdout:
            raise ValueError('consumer runtime failed; see runtime.log')
        for binary in frameworks.glob('*.dylib'):
            if str(binary) not in result.stderr:
                raise ValueError(f'runtime did not load embedded {binary.name}')
        record['runtime'] = result.stdout.strip()
    if args.device:
        bundle = metadata['CFBundleIdentifier']
        run(['xcrun', 'devicectl', 'device', 'install', 'app', '--device', args.device, app,
             '--json-output', root / 'device-install.json'], log)
        run(['xcrun', 'devicectl', 'device', 'copy', 'to', '--device', args.device,
             '--source', args.fixture.resolve(), '--destination', 'Documents/validation.ts',
             '--domain-type', 'appDataContainer', '--domain-identifier', bundle,
             '--json-output', root / 'device-copy.json'], log)
        runtime_log = root / 'runtime.log'
        run(['xcrun', 'devicectl', 'device', 'process', 'launch', '--device', args.device,
             '--console', '--terminate-existing', '--timeout', '60',
             '--json-output', root / 'device-launch.json', bundle, '--dependency-check'], runtime_log)
        result = runtime_log.read_text()
        lines = [line for line in result.splitlines() if line.startswith('consumer ')]
        if not any(re.match(r'consumer tracks=[1-9][0-9]* ffmpeg=', line) for line in lines):
            raise ValueError('device native prepare/version check failed; see runtime.log')
        for binary in frameworks.glob('*.dylib'):
            if f'consumer embedded={binary.name}' not in lines:
                raise ValueError(f'device did not load embedded {binary.name}')
        record['runtime'] = '\n'.join(lines)
        record['deviceRuntime'] = True
    (root / 'report.json').write_text(json.dumps(record, indent=2) + '\n')
    print(f'PASS consumer {destination}; report {root / "report.json"}')
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['build'])
    parser.add_argument('--destination', choices=DESTINATIONS, required=True)
    parser.add_argument('--deps-prefix', type=Path, required=True)
    parser.add_argument('--build-root', type=Path)
    parser.add_argument('--fixture', type=Path)
    parser.add_argument('--development-team')
    parser.add_argument('--device', help='install and execute the development check on this physical device')
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    if args.device and (args.destination != 'ios-arm64' or not args.development_team or not args.fixture):
        parser.error('--device requires ios-arm64, --development-team and --fixture')
    if args.fixture and args.destination != 'macos-arm64' and not args.device:
        parser.error('iOS runtime --fixture requires --device')
    if args.jobs < 1:
        parser.error('jobs must be positive')
    args.build_root = args.build_root or ROOT / '.local/build/consumer' / args.destination
    try:
        build(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f'FAIL consumer: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
