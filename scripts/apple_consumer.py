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
    if record['identity'].get('lock') != json.loads((ROOT / 'dependencies/lock.json').read_text()):
        raise ValueError('dependency lock mismatch')
    for dependency in record['identity']['lock']['dependencies'].values():
        for patch in dependency['patches']:
            if digest(ROOT / patch['path']) != patch['sha256']:
                raise ValueError(f'changed dependency patch: {patch["path"]}')
    for item in record['files']:
        file = prefix / item['path']
        if not file.is_file() or digest(file) != item['sha256']:
            raise ValueError(f'changed dependency artifact: {item["path"]}')
    return digest(prefix / 'manifest.json')


def linked(file):
    output = subprocess.check_output(['otool', '-L', file], text=True)
    return [line.strip().split(' (')[0] for line in output.splitlines()[1:]]


def build_native(destination, prefix, root, log, jobs, configuration='Debug'):
    sdk, _, minimum = DESTINATIONS[destination]
    # Pin the selected Xcode SDK for every destination, as dependencies.py does.
    # Otherwise CMake may default macOS to another SDK than the one xcrun reports
    # for zlib, placing that SDK's C headers ahead of the compiler's libc++.
    sdk_path = subprocess.check_output(['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
    configure = ['-G', 'Ninja', f'-DCMAKE_BUILD_TYPE={configuration}', '-DBUILD_TESTING=OFF',
                 '-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-headerpad_max_install_names',
                 '-DCMAKE_OSX_ARCHITECTURES=arm64', f'-DCMAKE_OSX_DEPLOYMENT_TARGET={minimum}',
                 f'-DCMAKE_OSX_SYSROOT={sdk_path}']
    if destination != 'macos-arm64':
        configure += ['-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY']
    for source, subdir, key, target in [
        (ROOT, 'core', 'KIRINO_DEPS_PREFIX', 'kirino_core'),
        (ROOT / 'deinterlace', 'deinterlace', 'KD_FFMPEG_PREFIX', 'KirinoDeinterlace'),
    ]:
        run(['cmake', '-S', source, '-B', root / subdir, *configure, f'-D{key}={prefix}'], log)
        run(['cmake', '--build', root / subdir, '--target', target, '--parallel', str(jobs)], log)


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


def sign_app(app, frameworks, identity, entitlements=()):
    for framework in sorted(frameworks.glob('*.framework')):
        subprocess.run(['codesign', '--force', '--sign', identity, framework], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    subprocess.run(['codesign', '--force', '--sign', identity, *entitlements, app], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


def copy_playback_probe(consumer, spec):
    sources = sorted(p for p in (ROOT / 'examples/playback-probe').glob('*.swift')
                     if p.name != 'Package.swift')
    for source in sources:
        shutil.copy2(source, consumer / source.name)
    return spec.replace('sources: [Shared, macOS]',
                        'sources: ' + json.dumps([source.name for source in sources]))


def build(args):
    started = time.monotonic()
    destination = args.destination
    prefix = args.deps_prefix.resolve() if args.deps_prefix else None
    package = args.package.resolve() if args.package else None
    manifest_hash = (digest(package / 'Provenance.json') if package
                     else verify_prefix(prefix, destination))
    root = args.build_root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    log = root / 'build.log'
    log.write_text('')
    sdk, _, minimum = DESTINATIONS[destination]
    macos = destination == 'macos-arm64'
    env = os.environ.copy()
    if package:
        for key in ('KIRINO_DEPS_PREFIX', 'KIRINO_CORE_BUILD', 'KIRINO_DEINTERLACE_BUILD'):
            env.pop(key, None)
    else:
        env.update(KIRINO_DEPS_PREFIX=str(prefix), KIRINO_CORE_BUILD=str(root / 'core'),
                   KIRINO_DEINTERLACE_BUILD=str(root / 'deinterlace'))
        build_native(destination, prefix, root, log, args.jobs, args.configuration)
    native_seconds = time.monotonic() - started
    tool = shutil.which('xcodegen')
    required = json.loads((ROOT / 'dependencies/lock.json').read_text())['tools']['xcodegen']['version']
    if not tool or subprocess.check_output([tool, '--version'], text=True).strip() != f'Version: {required}':
        raise ValueError(f'XcodeGen {required} required')
    consumer = root / 'consumer'
    if consumer.exists():
        shutil.rmtree(consumer)
    shutil.copytree(ROOT / 'examples/apple-player', consumer,
                    ignore=shutil.ignore_patterns('*.xcodeproj'))
    spec = (consumer / 'project.yml').read_text().replace(
        '../../apple', json.dumps(os.path.relpath(package or ROOT / 'apple', consumer)))
    if args.playback_seconds:
        spec = copy_playback_probe(consumer, spec)
    (consumer / 'project.yml').write_text(spec)
    identity_file = consumer / 'Shared/BuildIdentity.json'
    identity_file.unlink(missing_ok=True)
    if args.configuration == 'Debug':
        from playback_build_identity import generate
        native_files = (list((package / 'Frameworks').rglob('*.dylib')) +
                        [file for file in (package / 'Frameworks').rglob('*')
                         if file.is_file() and file.parent.suffix == '.framework' and file.name == file.parent.stem]
                        if package else [root / 'core/libkirino_core.dylib',
                            root / 'core/libkirino_analysis.dylib', root / 'deinterlace/libKirinoDeinterlace.dylib'])
        if package and not native_files:
            native_files = [file for file in package.rglob('*') if file.is_file()
                            and (file.suffix == '.dylib' or file.parent.suffix == '.framework'
                                 and file.name == file.parent.stem)]
        identity_file.write_text(json.dumps(generate(ROOT, ROOT / 'examples/apple-player',
            package or ROOT / 'apple', native_files,
            package / 'Provenance.json' if package else prefix / 'manifest.json', args.configuration,
            sample_inputs=consumer),
            sort_keys=True) + '\n')
    project = consumer / 'KirinoExample.xcodeproj'
    run([tool, 'generate', '--spec', consumer / 'project.yml'], log, env)
    scheme = 'KirinoMac' if macos else 'KirinoIOS'
    generic = {'macos-arm64': 'macOS', 'ios-arm64': 'iOS', 'ios-simulator-arm64': 'iOS Simulator'}[destination]
    xcode_started = time.monotonic()
    signing = (['CODE_SIGNING_ALLOWED=YES', f'DEVELOPMENT_TEAM={args.development_team}',
                'CODE_SIGN_STYLE=Automatic'] if args.development_team else ['CODE_SIGNING_ALLOWED=NO'])
    run(['xcodebuild', '-project', project, '-scheme', scheme, '-configuration', args.configuration,
         '-destination', f'generic/platform={generic}', '-derivedDataPath', root / 'xcode',
         '-jobs', str(args.jobs), 'ARCHS=arm64', *signing, 'build'], log, env)
    xcode_seconds = time.monotonic() - xcode_started
    product_dir = args.configuration if macos else f'{args.configuration}-{sdk}'
    app = root / f'xcode/Build/Products/{product_dir}/KirinoTest.app'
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
    frameworks = (app / ('Contents/Frameworks' if macos else 'Frameworks') if package else
                  embed(app, executable, [root / 'core', root / 'deinterlace', prefix / 'lib'], macos, identity))
    embedded = [*frameworks.glob('*.dylib'),
                *(f / f.stem for f in frameworks.glob('*.framework'))]
    binaries = [executable, *executable.parent.glob('*.dylib'), *embedded]
    for binary in binaries:
        for name in linked(binary):
            if name.startswith('@rpath/'):
                if not any((folder / name.removeprefix('@rpath/')).is_file()
                           for folder in (frameworks, executable.parent)):
                    raise ValueError(f'unembedded runtime dependency: {name}')
            elif not name.startswith(('/System/Library/', '/usr/lib/')):
                raise ValueError(f'nonportable dependency: {name}')
    if package:
        if any(not file.name.startswith('libswift') for file in frameworks.glob('*.dylib')):
            raise ValueError('package consumer embeds raw native dylibs')
        provenance = json.loads((package / 'Provenance.json').read_text())
        for name in ['KirinoAppleBridge', *provenance['nativeTargets']]:
            if not (frameworks / f'{name}.framework' / name).is_file():
                raise ValueError(f'missing framework: {name}')
    else:
        for name in ['libkirino_core.dylib', 'libKirinoDeinterlace.dylib']:
            if not (frameworks / name).is_file():
                raise ValueError(f'missing {name}')
    for binary in binaries:
        version = subprocess.check_output(['xcrun', 'vtool', '-show-build', binary], text=True)
        platform = {'macos-arm64': 'MACOS', 'ios-arm64': 'IOS', 'ios-simulator-arm64': 'IOSSIMULATOR'}[destination]
        if not re.search(rf'platform {platform}\s', version) or not re.search(rf'minos {re.escape(minimum)}(?:\s|\.0\s)', version):
            raise ValueError(f'wrong target/minimum OS: {binary.name}')
    sign_app(app, frameworks, identity, entitlements)
    record = {'destination': destination, 'configuration': args.configuration, 'app': str(app), 'executable': str(executable),
              'inputMode': 'package' if package else 'source',
              'packageProvenanceSHA256' if package else 'dependencyManifestSHA256': manifest_hash,
              'nativeSeconds': native_seconds,
              'xcodeSeconds': xcode_seconds, 'assemblySeconds': time.monotonic() - assembly_started,
              'elapsedSeconds': time.monotonic() - started,
              'embedded': {str(f.relative_to(frameworks)): digest(f) for f in embedded},
              'runtime': 'unperformed', 'log': str(log)}
    if args.playback_seconds:
        command = [executable, '--fixture', args.fixture.resolve(), '--duration', str(args.playback_seconds),
                   '--report', root / 'playback.json', '--audio', 'audible' if args.audible else 'muted']
        if args.playback_scenario != 'playback':
            command += ['--scenario', args.playback_scenario]
        if args.minimum_video_height is not None:
            command += ['--minimum-video-height', str(args.minimum_video_height)]
        if args.service_id is not None:
            command += ['--service-id', str(args.service_id)]
        result = subprocess.run(command, env=env, capture_output=True, text=True,
                                timeout=args.playback_seconds * 3 + 60)
        (root / 'runtime.log').write_text(result.stdout + result.stderr)
        playback = json.loads((root / 'playback.json').read_text())
        if result.returncode or playback['status'] != 'completed':
            raise ValueError('consumer presentation failed; see playback.json and runtime.log')
        record['runtime'] = 'presentation pass; sound requires external observation'
    elif args.fixture and macos:
        env['KIRINO_CONSUMER_CHECK'] = str(args.fixture.resolve())
        env['DYLD_PRINT_LIBRARIES'] = '1'
        result = subprocess.run([executable], env=env, capture_output=True, text=True, timeout=30)
        (root / 'runtime.log').write_text(result.stdout + result.stderr)
        if result.returncode or 'consumer tracks=' not in result.stdout:
            raise ValueError('consumer runtime failed; see runtime.log')
        for binary in embedded:
            if str(binary) not in result.stderr and str(binary.resolve()) not in result.stderr:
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
        for binary in embedded:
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
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument('--deps-prefix', type=Path)
    inputs.add_argument('--package', type=Path, help='generated local package; use Xcode automatic embedding')
    parser.add_argument('--build-root', type=Path)
    parser.add_argument('--fixture', type=Path)
    parser.add_argument('--playback-seconds', type=float)
    parser.add_argument('--playback-scenario', choices=['playback', 'minimum-video-height'], default='playback')
    parser.add_argument('--minimum-video-height', type=int)
    parser.add_argument('--service-id', type=int)
    parser.add_argument('--audible', action='store_true')
    parser.add_argument('--development-team')
    parser.add_argument('--device', help='install and execute the development check on this physical device')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--configuration', choices=['Debug', 'Release'], default='Debug')
    args = parser.parse_args()
    if args.playback_scenario != 'playback' and args.playback_seconds is None:
        parser.error('--playback-scenario requires --playback-seconds')
    if args.minimum_video_height is not None and (args.playback_scenario != 'minimum-video-height'
            or not 1 <= args.minimum_video_height <= 2160):
        parser.error('--minimum-video-height requires minimum-video-height scenario and 1...2160')
    if args.service_id is not None and (args.playback_scenario != 'minimum-video-height'
            or not 1 <= args.service_id <= 65535):
        parser.error('--service-id requires minimum-video-height scenario and 1...65535')
    if args.playback_seconds is not None and (not args.package or args.destination != 'macos-arm64'
            or not args.fixture or not 0 < args.playback_seconds <= 86400):
        parser.error('--playback-seconds requires --package, macos-arm64 and --fixture, and 0 < seconds <= 86400')
    if args.audible and not args.playback_seconds:
        parser.error('--audible requires --playback-seconds')
    if args.device and (args.destination != 'ios-arm64' or not args.development_team or not args.fixture):
        parser.error('--device requires ios-arm64, --development-team and --fixture')
    if args.fixture and args.destination != 'macos-arm64' and not args.device:
        parser.error('iOS runtime --fixture requires --device')
    if args.jobs < 1:
        parser.error('jobs must be positive')
    default_root = '.local/build/package-consumer' if args.package else '.local/build/consumer'
    args.build_root = args.build_root or ROOT / default_root / args.destination
    try:
        build(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f'FAIL consumer: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
