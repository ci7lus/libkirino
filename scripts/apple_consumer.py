#!/usr/bin/env python3
"""Build a private source consumer and embed its exact shared-library closure."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from dependencies import APP_EXTENSION_FLAG, DESTINATIONS, FFMPEG_PREFIX, architecture, digest  # noqa: E402
from sdk_sbom import READER, SBOM, read_sbom, reader_dependencies  # noqa: E402

FORMAT_READER = 'KirinoFormatReader'
FORMAT_READER_ID = 'io.github.ci7lus.libkirino.test.formatreader'
FORMAT_READER_ENTITLEMENT = 'com.apple.developer.mediaextension.formatreader'
TRANSPORT_PREVIEW = 'KirinoTransportPreview'
TRANSPORT_PREVIEW_ID = 'io.github.ci7lus.libkirino.test.transportpreview'
TRANSPORT_TYPES = {
    'ts': 'public.mpeg-2-transport-stream',
    'm2ts': 'public.avchd-mpeg-2-transport-stream',
    'mts': 'public.avchd-mpeg-2-transport-stream',
}
READER_EXTENSIONS = (*TRANSPORT_TYPES, 'mmts')
APP_SANDBOX = 'com.apple.security.app-sandbox'


def run(command, log, env=None):
    with log.open('a') as stream:
        stream.write(repr([str(v) for v in command]) + '\n')
        stream.flush()
        subprocess.run([str(v) for v in command], cwd=ROOT, env=env, stdout=stream,
                       stderr=subprocess.STDOUT, check=True)


def verify_prefix(prefix, destination, media_extension=False):
    record = json.loads((prefix / 'manifest.json').read_text())
    if record['identity']['destination'] != destination:
        raise ValueError('dependency destination mismatch')
    if media_extension and record['identity'].get('application_extension_safe') is not True:
        raise ValueError('app-extension-safe dependency prefix required')
    if record['identity'].get('lock') != json.loads((ROOT / 'dependencies/lock.json').read_text()):
        raise ValueError('dependency lock mismatch')
    ffmpeg_config = record.get('ffmpeg_configuration')
    if ffmpeg_config is not None and f'--prefix={FFMPEG_PREFIX}' not in ffmpeg_config.split():
        raise ValueError('FFmpeg configuration lacks the portable install prefix')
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
    return list(dict.fromkeys(line.strip().split(' (')[0] for line in output.splitlines()
                              if line[:1].isspace()))


def load_commands(binary, destination=None):
    arch = ['-arch', architecture(destination)] if destination else []
    output = subprocess.check_output(['otool', *arch, '-l', binary], text=True)
    return re.findall(r'^\s+cmd (LC_RPATH|LC_(?:LOAD|LOAD_WEAK|REEXPORT|LOAD_UPWARD|LAZY_LOAD)_DYLIB)\n'
                      r'\s+cmdsize \d+\n\s+(?:path|name) (.+) \(offset \d+\)$',
                      output, re.MULTILINE)


def verify_build_version(binary, destination):
    minimum = DESTINATIONS[destination][2]
    version = subprocess.check_output(['xcrun', 'vtool', '-arch', architecture(destination), '-show-build', binary], text=True)
    platform = {'macosx': 'MACOS', 'iphoneos': 'IOS',
                'iphonesimulator': 'IOSSIMULATOR'}[DESTINATIONS[destination][0]]
    if not re.search(rf'platform {platform}\s', version) or not re.search(
            rf'minos {re.escape(minimum)}(?:\s|\.0\s)', version):
        raise ValueError(f'wrong target/minimum OS: {binary.name}')
    if architecture(destination) not in subprocess.check_output(['lipo', '-archs', binary], text=True).split():
        raise ValueError(f'missing target architecture: {binary.name}')


def verify_media_extension_closure(executable, frameworks, destination='macos-arm64'):
    frameworks = frameworks.resolve()
    executable = executable.resolve()
    if frameworks.parent != executable.parents[4]:
        raise ValueError('extension and Frameworks must belong to the same app')
    closure = set()

    def relative_path(name, binary):
        token, _, suffix = name.partition('/')
        base = {'@executable_path': executable.parent, '@loader_path': binary.parent}.get(token)
        if base is None:
            raise ValueError(f'nonportable extension path: {name}')
        path = (base / suffix).resolve()
        if not path.is_relative_to(frameworks.parent):
            raise ValueError(f'extension path escapes the app: {name}')
        return path

    def visit(binary, inherited_rpaths):
        verify_build_version(binary, destination)
        if binary != executable:
            flags = subprocess.check_output(['otool', '-arch', architecture(destination), '-hv', binary], text=True)
            if 'APP_EXTENSION_SAFE' not in flags.split():
                raise ValueError(f'extension dylib lacks APP_EXTENSION_SAFE: {binary.name}')
        commands = load_commands(binary, destination)
        # Swift binaries can declare the system Swift runtime search path.
        rpaths = [relative_path(path, binary) for kind, path in commands
                  if kind == 'LC_RPATH' and path != '/usr/lib/swift']
        rpaths.extend(inherited_rpaths)
        for kind, name in commands:
            if kind == 'LC_RPATH' or name.startswith(('/System/Library/', '/usr/lib/')):
                continue
            if name.startswith('@rpath/'):
                candidates = ((path / name.removeprefix('@rpath/')).resolve() for path in rpaths)
                target = next((path for path in candidates if path.is_file()), None)
            else:
                target = relative_path(name, binary)
            if target is None or not target.is_file() or not target.is_relative_to(frameworks):
                raise ValueError(f'unembedded extension dependency: {name} in {binary.name}')
            if target not in closure:
                closure.add(target)
                visit(target, rpaths)

    visit(executable, [])
    return closure


def build_native(destination, prefix, root, log, jobs, configuration='Debug',
                 media_extension=False, package_archives=False):
    sdk, _, minimum = DESTINATIONS[destination]
    # Pin the selected Xcode SDK for every destination, as dependencies.py does.
    # Otherwise CMake may default macOS to another SDK than the one xcrun reports
    # for zlib, placing that SDK's C headers ahead of the compiler's libc++.
    sdk_path = subprocess.check_output(['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
    configure = ['-G', 'Ninja', f'-DCMAKE_BUILD_TYPE={configuration}', '-DBUILD_TESTING=OFF',
                 '-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-headerpad_max_install_names',
                 f'-DCMAKE_OSX_ARCHITECTURES={architecture(destination)}',
                 f'-DCMAKE_OSX_DEPLOYMENT_TARGET={minimum}',
                 f'-DCMAKE_OSX_SYSROOT={sdk_path}', f'-DKIRINO_DEPS_PREFIX={prefix}',
                 f'-DKIRINO_PACKAGE_ARCHIVES={"ON" if package_archives else "OFF"}']
    if sdk != 'macosx':
        configure += ['-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY']
    target = 'kirino_core'
    if media_extension:
        configure.extend(f'-DCMAKE_{language}_FLAGS={APP_EXTENSION_FLAG}'
                         for language in ('C', 'CXX', 'OBJCXX'))
        target = 'kirino_media_reader'
    if package_archives:
        from dependencies import debug_prefix_flags
        flags = ['-g', *debug_prefix_flags(prefix)]
        if media_extension:
            flags.append(APP_EXTENSION_FLAG)
        configure.extend(f'-DCMAKE_{language}_FLAGS={shlex.join(flags)}'
                         for language in ('C', 'CXX', 'OBJCXX'))
    core = root / 'core'
    run(['cmake', '-S', ROOT, '-B', core, *configure], log)
    run(['cmake', '--build', core, '--target', target, '--parallel', str(jobs)], log)


def embed(app, executable, libraries, macos, identity, extension_executable=None):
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
    if extension_executable:
        pending.append(extension_executable)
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
        for kind, path in load_commands(file):
            if kind != 'LC_RPATH':
                continue
            if path.startswith('/'):
                subprocess.run(['install_name_tool', '-delete_rpath', path, file], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        subprocess.run(['codesign', '--force', '--sign', identity, file], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    return frameworks


def sign_app(app, frameworks, identity, options=()):
    executable_directory = app / 'Contents/MacOS' if (app / 'Contents').is_dir() else app
    for binary in sorted(executable_directory.glob('*.dylib')):
        subprocess.run(['codesign', '--force', '--sign', identity, binary], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    for framework in sorted(frameworks.glob('*.framework')):
        subprocess.run(['codesign', '--force', '--sign', identity, framework], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    subprocess.run(['codesign', '--force', '--sign', identity, *options, app], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


def reader_registration(selected):
    transport = selected.intersection(TRANSPORT_TYPES)
    exported = {}
    if 'mmts' in selected:
        exported['io.github.ci7lus.libkirino.mmt-tlv'] = 'mmts'
    if transport:
        exported['io.github.ci7lus.libkirino.test.recording'] = 'kirinoql'
    return transport | set(exported.values()), {TRANSPORT_TYPES[k] for k in transport} | set(exported), exported


def select_reader_extensions(consumer, selected):
    # XcodeGen writes the complete plists. Limit both extensions before building.
    names, types, exported = reader_registration(selected)
    path = consumer / 'FormatReader-Info.plist'
    info = plistlib.loads(path.read_bytes())
    attrs = info['EXAppExtensionAttributes']
    attrs['MTFileNameExtensionArray'] = sorted(names)
    attrs['MTUTTypeArray'] = sorted(types)
    info['UTExportedTypeDeclarations'] = [item for item in info['UTExportedTypeDeclarations']
                                           if item['UTTypeIdentifier'] in exported]
    path.write_bytes(plistlib.dumps(info))
    transport = selected.intersection(TRANSPORT_TYPES)
    if transport:
        path = consumer / 'TransportPreview-Info.plist'
        info = plistlib.loads(path.read_bytes())
        info['KirinoTransportExtensions'] = sorted(transport)
        attrs = info['NSExtension']['NSExtensionAttributes']
        attrs['QLSupportedContentTypes'] = sorted({TRANSPORT_TYPES[k] for k in transport})
        path.write_bytes(plistlib.dumps(info))


def verify_media_extension_metadata(bundle, minimum, selected, *, package):
    metadata = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
    attrs = metadata['EXAppExtensionAttributes']
    extensions, types, exported_extensions = reader_registration(selected)
    if (metadata['CFBundleIdentifier'] != FORMAT_READER_ID
            or metadata['CFBundlePackageType'] != 'XPC!'
            or metadata['CFBundleExecutable'] != FORMAT_READER
            or metadata['LSMinimumSystemVersion'] != minimum
            or attrs['ClassImplementationID'] != FORMAT_READER_ID
            or attrs['EXExtensionPointIdentifier'] != 'com.apple.mediaextension.formatreader'
            or attrs['EXPrincipalClass'] != 'KirinoFormatReaderExtension'
            or not attrs['ObjectName']
            or sorted(attrs['MTFileNameExtensionArray']) != sorted(extensions)
            or sorted(attrs['MTUTTypeArray']) != sorted(types)):
        raise ValueError('unexpected format reader registration')
    declarations = metadata['UTExportedTypeDeclarations']
    by_type = {item['UTTypeIdentifier']: item for item in declarations}
    if len(declarations) != len(exported_extensions) or by_type.keys() != exported_extensions.keys():
        raise ValueError('unexpected format reader type declarations')
    for identifier, extension in exported_extensions.items():
        declaration = by_type[identifier]
        if (declaration['UTTypeConformsTo'][:1] != ['com.apple.mediaextension-content']
                or declaration['UTTypeTagSpecification']['public.filename-extension'] != [extension]):
            raise ValueError(f'unexpected format reader type declaration: {identifier}')
    executable = bundle / 'Contents/MacOS' / FORMAT_READER
    symbols = subprocess.check_output(['xcrun', 'nm', '-U', executable], text=True).splitlines()
    if not any(line.endswith(' _OBJC_CLASS_$_KirinoFormatReaderExtension') for line in symbols):
        raise ValueError('format reader principal class was not linked')
    if package and not any(line.endswith(' T _KirinoCreateMediaReader') for line in symbols):
        raise ValueError('missing static media reader factory')
    undefined = subprocess.check_output(['xcrun', 'nm', '-u', executable], text=True).split()
    if '_NSExtensionMain' not in undefined:
        raise ValueError('format reader is missing the system extension entry point')
    return executable


def verify_media_extension_signature(bundle, app, team, profile_specifier):
    subprocess.run(['codesign', '--verify', '--strict', bundle], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    entitlements = plistlib.loads(subprocess.check_output(
        ['codesign', '--display', '--entitlements', '-', '--xml', bundle], stderr=subprocess.DEVNULL))
    if entitlements.get(APP_SANDBOX) is not True:
        raise ValueError('format reader signature lacks app sandbox entitlement')
    if not team:
        return {'signing': 'ad-hoc structural check'}

    profile = bundle / 'Contents/embedded.provisionprofile'
    record = plistlib.loads(subprocess.check_output(['security', 'cms', '-D', '-i', profile]))
    authorized = record['Entitlements']
    app_identifier = 'com.apple.application-identifier'
    app_id = authorized.get(app_identifier, '')
    team_identifier = 'com.apple.developer.team-identifier'
    if (profile_specifier not in (record['Name'], record['UUID'])
            or team not in record['TeamIdentifier']
            or record['ExpirationDate'].replace(tzinfo=timezone.utc) <= datetime.now(timezone.utc)
            or app_id.partition('.')[2] != FORMAT_READER_ID
            or authorized.get(FORMAT_READER_ENTITLEMENT) is not True
            or entitlements.get(FORMAT_READER_ENTITLEMENT) is not True
            or entitlements.get(app_identifier) != app_id
            or entitlements.get(team_identifier) != team):
        raise ValueError('embedded format reader profile or signed entitlements do not match the selected team and App ID')
    for product in (app, bundle):
        details = subprocess.check_output(['codesign', '--display', '--verbose=4', product],
                                          stderr=subprocess.STDOUT, text=True).splitlines()
        if f'TeamIdentifier={team}' not in details:
            raise ValueError(f'wrong signing team: {product.name}')
    return {'signing': 'development', 'profileSHA256': digest(profile)}


def verify_transport_preview(bundle, frameworks, minimum, team, destination, transport):
    metadata = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
    extension = metadata['NSExtension']
    attributes = extension['NSExtensionAttributes']
    if (metadata['CFBundleIdentifier'] != TRANSPORT_PREVIEW_ID
            or metadata['CFBundlePackageType'] != 'XPC!'
            or metadata['CFBundleExecutable'] != TRANSPORT_PREVIEW
            or metadata['LSMinimumSystemVersion'] != minimum
            or extension['NSExtensionPointIdentifier'] != 'com.apple.quicklook.preview'
            or extension['NSExtensionPrincipalClass'] != f'{TRANSPORT_PREVIEW}.PreviewViewController'
            or set(metadata['KirinoTransportExtensions']) != transport
            or set(attributes['QLSupportedContentTypes']) != {TRANSPORT_TYPES[k] for k in transport}
            or attributes['QLIsDataBasedPreview'] is not False):
        raise ValueError('unexpected transport preview registration')
    executable = bundle / 'Contents/MacOS' / TRANSPORT_PREVIEW
    if verify_media_extension_closure(executable, frameworks, destination):
        raise ValueError('transport preview must use system libraries')
    entitlements = plistlib.loads(subprocess.check_output(
        ['codesign', '--display', '--entitlements', '-', '--xml', bundle], stderr=subprocess.DEVNULL))
    if (entitlements.get(APP_SANDBOX) is not True
            or entitlements.get('com.apple.security.files.user-selected.read-only') is not True):
        raise ValueError('transport preview signature lacks sandbox or read-only file access')
    if team:
        details = subprocess.check_output(['codesign', '--display', '--verbose=4', bundle],
                                          stderr=subprocess.STDOUT, text=True).splitlines()
        if f'TeamIdentifier={team}' not in details:
            raise ValueError('wrong transport preview signing team')
    return {'bundle': str(bundle), 'executableSHA256': digest(executable)}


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
    package_sbom = read_sbom(package) if package else None
    manifest_hash = (package_sbom.document_sha256 if package_sbom
                     else verify_prefix(prefix, destination, args.media_extension))
    root = args.build_root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    log = root / 'build.log'
    log.write_text('')
    sdk, _, minimum = DESTINATIONS[destination]
    macos = sdk == 'macosx'
    env = os.environ.copy()
    if package:
        for key in ('KIRINO_DEPS_PREFIX', 'KIRINO_CORE_BUILD'):
            env.pop(key, None)
    else:
        env.update(KIRINO_DEPS_PREFIX=str(prefix), KIRINO_CORE_BUILD=str(root / 'core'))
        build_native(destination, prefix, root, log, args.jobs, args.configuration, args.media_extension)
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
    project_spec = consumer / 'project.yml'
    selected = set(args.reader_extensions or READER_EXTENSIONS)
    transport = selected.intersection(TRANSPORT_TYPES)
    if args.media_extension:
        shutil.copy2(ROOT / 'extensions/media-reader/format-reader.entitlements',
                     consumer / 'FormatReader.entitlements')
        project_spec = consumer / ('package-extension.yml' if package else 'media-extension.yml')
        if not package:
            source = 'extensions/media-reader/format_reader.mm'
            project_spec.write_text(project_spec.read_text().replace(
                f'../../{source}', json.dumps(os.path.relpath(ROOT / source, consumer))))
        if transport:
            overlay = consumer / 'transport-preview.yml'
            source = 'extensions/transport-preview/PreviewViewController.swift'
            overlay.write_text(overlay.read_text().replace(
                f'../../{source}', json.dumps(os.path.relpath(ROOT / source, consumer))))
            shutil.copy2(ROOT / 'extensions/transport-preview/transport-preview.entitlements',
                         consumer / 'TransportPreview.entitlements')
        else:
            project_spec.write_text(project_spec.read_text().replace('  - transport-preview.yml\n', ''))
    identity_file = consumer / 'Shared/BuildIdentity.json'
    identity_file.unlink(missing_ok=True)
    if args.configuration == 'Debug':
        from playback_build_identity import generate, input_files
        native_files = (list((package / 'Frameworks').rglob('*.dylib')) +
                        [file for file in (package / 'Frameworks').rglob('*')
                         if file.is_file() and file.parent.suffix == '.framework' and file.name == file.parent.stem]
                        if package else [root / 'core/libkirino_core.dylib', root / 'core/libkirino_analysis.dylib',
                            *input_files([ROOT / 'apple/Sources/KirinoAppleBridge/deinterlace'])])
        if package and not native_files:
            native_files = [file for file in package.rglob('*') if file.is_file()
                            and (file.suffix == '.dylib' or file.parent.suffix == '.framework'
                                 and file.name == file.parent.stem)]
        identity_file.write_text(json.dumps(generate(ROOT, ROOT / 'examples/apple-player',
            package or ROOT / 'apple', native_files,
            package / SBOM if package else prefix / 'manifest.json', args.configuration,
            sample_inputs=consumer, reader_extensions=selected if args.media_extension else None),
            sort_keys=True) + '\n')
    project = consumer / 'KirinoExample.xcodeproj'
    run([tool, 'generate', '--spec', project_spec], log, env)
    if args.media_extension and package:
        select_reader_extensions(consumer, selected)
    scheme = 'KirinoMac' if macos else 'KirinoIOS'
    generic = {'macosx': 'macOS', 'iphoneos': 'iOS', 'iphonesimulator': 'iOS Simulator'}[sdk]
    xcode_started = time.monotonic()
    signing = ['CODE_SIGNING_ALLOWED=NO']
    if args.development_team:
        signing = ['CODE_SIGNING_ALLOWED=YES', f'DEVELOPMENT_TEAM={args.development_team}']
        if not args.media_extension:
            signing.append('CODE_SIGN_STYLE=Automatic')
    if args.media_extension_profile:
        signing.append(f'KIRINO_MEDIA_EXTENSION_PROFILE={args.media_extension_profile}')
    paths = []
    if args.media_extension and not package:
        paths = [f'{key}={env[key]}' for key in ('KIRINO_DEPS_PREFIX', 'KIRINO_CORE_BUILD')]
        paths.append(f'KIRINO_CORE_INCLUDE={ROOT / "core/include"}')
    run(['xcodebuild', '-project', project, '-scheme', scheme, '-configuration', args.configuration,
         '-destination', f'generic/platform={generic}', '-derivedDataPath', root / 'xcode',
         '-jobs', str(args.jobs), f'ARCHS={architecture(destination)}', *paths, *signing, 'build'], log, env)
    xcode_seconds = time.monotonic() - xcode_started
    product_dir = args.configuration if macos else f'{args.configuration}-{sdk}'
    app = root / f'xcode/Build/Products/{product_dir}/KirinoTest.app'
    info = app / ('Contents/Info.plist' if macos else 'Info.plist')
    metadata = plistlib.loads(info.read_bytes())
    executable = app / ('Contents/MacOS' if macos else '') / metadata['CFBundleExecutable']
    extension = None
    extension_executable = None
    transport_preview = None
    if args.media_extension:
        extension = app / 'Contents/Extensions' / f'{FORMAT_READER}.appex'
        extension_executable = verify_media_extension_metadata(extension, minimum, selected, package=bool(package))
        if transport:
            transport_preview = app / 'Contents/PlugIns' / f'{TRANSPORT_PREVIEW}.appex'
    assembly_started = time.monotonic()
    identity = '-'
    signing_options = []
    if args.development_team:
        certificate = root / 'signer-'
        Path(str(certificate) + '0').unlink(missing_ok=True)
        subprocess.run(['codesign', '-d', f'--extract-certificates={certificate}', app], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        # Select the exact leaf certificate already chosen by Xcode. Display
        # names can be shared by multiple valid development certificates.
        identity = hashlib.sha1(Path(str(certificate) + '0').read_bytes()).hexdigest()
        signing_options = ['--preserve-metadata=entitlements']
    frameworks = (app / ('Contents/Frameworks' if macos else 'Frameworks') if package else
                  embed(app, executable, [root / 'core', prefix / 'lib'],
                        macos, identity, extension_executable))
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
        for name in ['KirinoAppleBridge', *package_sbom.native_targets]:
            if not (frameworks / f'{name}.framework' / name).is_file():
                raise ValueError(f'missing framework: {name}')
    else:
        for name in ['libkirino_core.dylib', 'libkirino_analysis.dylib']:
            if not (frameworks / name).is_file():
                raise ValueError(f'missing {name}')
    for binary in binaries:
        verify_build_version(binary, destination)
    if extension and not args.development_team:
        sandbox = root / 'FormatReaderSandbox.entitlements'
        sandbox.write_bytes(plistlib.dumps({APP_SANDBOX: True}))
        run(['codesign', '--force', '--sign', '-', '--entitlements', sandbox, extension], log)
        if transport_preview:
            run(['codesign', '--force', '--sign', '-', '--entitlements',
                 consumer / 'TransportPreview.entitlements', transport_preview], log)
    sign_app(app, frameworks, identity, signing_options)
    record = {'destination': destination, 'configuration': args.configuration, 'app': str(app), 'executable': str(executable),
              'inputMode': 'package' if package else 'source',
              'packageSbomSHA256' if package else 'dependencyManifestSHA256': manifest_hash,
              'nativeSeconds': native_seconds,
              'xcodeSeconds': xcode_seconds, 'assemblySeconds': time.monotonic() - assembly_started,
              'elapsedSeconds': time.monotonic() - started,
              'embedded': {str(f.relative_to(frameworks)): digest(f) for f in embedded},
              'runtime': 'unperformed', 'log': str(log)}
    if extension:
        closure = verify_media_extension_closure(extension_executable, frameworks, destination)
        if package:
            expected = {(frameworks / f'{name}.framework' / name).resolve()
                        for name in reader_dependencies(package_sbom.native_targets)}
            if closure != expected or (frameworks / f'{READER}.framework').exists():
                raise ValueError('unexpected media reader runtime dependencies')
            if not transport and (app / 'Contents/PlugIns' / f'{TRANSPORT_PREVIEW}.appex').exists():
                raise ValueError('MMTS reader must not embed the TS preview')
        elif (frameworks / 'libkirino_core.dylib').resolve() not in closure:
            raise ValueError('format reader did not load the embedded core')
        extension_signing = verify_media_extension_signature(
            extension, app, args.development_team, args.media_extension_profile)
        record['mediaExtension'] = {'bundle': str(extension), 'extensions': sorted(selected),
                                    'executableSHA256': digest(extension_executable),
                                    'dependencies': sorted(str(file.relative_to(frameworks)) for file in closure),
                                    **extension_signing}
        if transport_preview:
            record['transportPreview'] = verify_transport_preview(
                transport_preview, frameworks, minimum, args.development_team, destination, transport)
    if args.playback_seconds:
        command = [executable, '--fixture', args.fixture.resolve(), '--duration', str(args.playback_seconds),
                   '--report', root / 'playback.json', '--audio', 'audible' if args.audible else 'muted']
        if args.playback_scenario != 'playback':
            command += ['--scenario', args.playback_scenario]
        if args.minimum_output_height is not None:
            command += ['--minimum-output-height', str(args.minimum_output_height)]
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
    parser.add_argument('--playback-scenario', choices=['playback', 'image-capture'], default='playback')
    parser.add_argument('--minimum-output-height', type=int)
    parser.add_argument('--service-id', type=int)
    parser.add_argument('--audible', action='store_true')
    parser.add_argument('--development-team')
    parser.add_argument('--media-extension', action='store_true',
                        help='embed the macOS recording reader and any required Quick Look preview')
    parser.add_argument('--reader-extensions', nargs='+', choices=READER_EXTENSIONS,
                        help='filename extensions for the package reader (default: all four)')
    parser.add_argument('--media-extension-profile', help='installed macOS development profile name for the reader')
    parser.add_argument('--device', help='install and execute the development check on this physical device')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--configuration', choices=['Debug', 'Release'], default='Debug')
    args = parser.parse_args()
    if args.reader_extensions and not (args.media_extension and args.package):
        parser.error('--reader-extensions requires --media-extension and --package')
    if args.media_extension and DESTINATIONS[args.destination][0] != 'macosx':
        parser.error('--media-extension requires a macOS destination')
    if args.media_extension and not args.package and args.destination != 'macos-arm64':
        parser.error('the source media extension requires macos-arm64')
    if args.media_extension_profile and (not args.media_extension or not args.development_team):
        parser.error('--media-extension-profile requires --media-extension and --development-team')
    if args.media_extension and args.development_team and not args.media_extension_profile:
        parser.error('development signing for --media-extension requires --media-extension-profile')
    if args.playback_scenario != 'playback' and args.playback_seconds is None:
        parser.error('--playback-scenario requires --playback-seconds')
    if args.minimum_output_height is not None and (args.playback_scenario != 'image-capture'
            or not 1 <= args.minimum_output_height <= 2160):
        parser.error('--minimum-output-height requires image-capture scenario and 1...2160')
    if args.service_id is not None and (args.playback_scenario != 'image-capture'
            or not 1 <= args.service_id <= 65535):
        parser.error('--service-id requires image-capture scenario and 1...65535')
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
    if args.media_extension:
        default_root = ('.local/build/package-reader-consumer' if args.package
                        else '.local/build/media-extension-consumer')
    args.build_root = args.build_root or ROOT / default_root / args.destination
    try:
        build(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f'FAIL consumer: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
