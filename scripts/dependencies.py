#!/usr/bin/env python3
"""Build pinned shared dependencies. All generated inputs/evidence stay in .local."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DESTINATIONS = {
    'macos-arm64': ('macosx', 'arm64-apple-macos15.4', '15.4'),
    'macos-x86_64': ('macosx', 'x86_64-apple-macos15.4', '15.4'),
    'ios-arm64': ('iphoneos', 'arm64-apple-ios18.4', '18.4'),
    'ios-simulator-arm64': ('iphonesimulator', 'arm64-apple-ios18.4-simulator', '18.4'),
}
APP_EXTENSION_FLAG = '-fapplication-extension'
FFMPEG_PREFIX = '/usr/local'


def debug_prefix_flags(prefix=None):
    # The SDK path lands in DWARF too, and Xcode may be installed under a home directory.
    flags = [f'-ffile-prefix-map={output("xcode-select", "--print-path")}=/xcode-developer',
             f'-ffile-prefix-map={ROOT}=/libkirino-source',
             f'-ffile-prefix-map={ROOT / ".local"}=/libkirino-build']
    if prefix is not None:
        flags.append(f'-ffile-prefix-map={prefix}=/libkirino-dependencies')
    return flags


def debug_uuids(path):
    entries = re.findall(r'^UUID: ([0-9A-Fa-f-]{36}) \(([^)]+)\)',
                         output('xcrun', 'dwarfdump', '--uuid', path), re.MULTILINE)
    if not entries or len({arch for _, arch in entries}) != len(entries):
        raise ValueError(f'missing or duplicate debug UUID: {path}')
    return {arch: uuid.upper() for uuid, arch in entries}


def validate_debug_symbols(binary, symbols):
    uuids = debug_uuids(binary)
    if uuids != debug_uuids(symbols):
        raise ValueError(f'dSYM UUID mismatch: {binary.name}')
    for arch in uuids:
        info = output('xcrun', 'dwarfdump', f'--arch={arch}', '--debug-info', '--recurse-depth=1', symbols)
        if not all(marker in info for marker in ('DW_TAG_compile_unit', 'DW_TAG_subprogram', 'DW_AT_stmt_list')):
            raise ValueError(f'dSYM lacks debug information for {arch}: {binary.name}')


def create_debug_symbols(binary, symbols, log):
    if symbols.exists():
        shutil.rmtree(symbols)
    run(['xcrun', 'dsymutil', binary, '-o', symbols], ROOT, log)
    # Relocation maps record local object paths for later relinking. Crash
    # symbolication uses the linked DWARF and does not need these build inputs.
    relocations = symbols / 'Contents/Resources/Relocations'
    if relocations.exists():
        shutil.rmtree(relocations)
    validate_debug_symbols(binary, symbols)


def architecture(destination):
    return DESTINATIONS[destination][1].split('-')[0]


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def output(*cmd):
    return subprocess.check_output(cmd, text=True).strip()


def run(cmd, cwd, log, env=None):
    with log.open('a') as stream:
        stream.write('\n' + repr([str(x) for x in cmd]) + '\n')
        stream.flush()
        subprocess.run([str(x) for x in cmd], cwd=cwd, stdout=stream,
                       stderr=subprocess.STDOUT, check=True, env=env)


def archive_name(name, dep):
    return f'{name}-{dep["version"]}' + ('.tar.xz' if name == 'ffmpeg' else '.tar.gz')


def ensure_archive(name, dep):
    cache = ROOT / '.local/cache'
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / archive_name(name, dep)
    if not archive.exists():
        handle, temporary = tempfile.mkstemp(dir=cache, prefix=archive.name + '.', suffix='.download')
        temporary = Path(temporary)
        try:
            bundled = ROOT / 'upstream' / archive.name
            with os.fdopen(handle, 'wb') as stream:
                response = (bundled.open('rb') if (ROOT / 'SOURCE-MANIFEST.json').is_file()
                            else urllib.request.urlopen(dep['url'], timeout=60))
                with response:
                    shutil.copyfileobj(response, stream)
            if digest(temporary) != dep['sha256']:
                raise ValueError(f'{name}: source checksum mismatch')
            temporary.replace(archive)
        finally:
            temporary.unlink(missing_ok=True)
    if digest(archive) != dep['sha256']:
        raise ValueError(f'{name}: cached source checksum mismatch')
    return archive


def source_for(name, dep):
    archive = ensure_archive(name, dep)
    # Extract afresh for a cache miss: never reuse an edited source as a locked source.
    source_root = ROOT / '.local/src/locked'
    source_root.mkdir(parents=True, exist_ok=True)
    patch_log = source_root.parent / f'{name}-{dep["version"]}-patch.log'
    source = source_root / dep['source_dir']
    if source.exists():
        shutil.rmtree(source)
    with tarfile.open(archive) as tar:
        tar.extractall(source_root, filter='data')
    for patch in dep['patches']:
        file = ROOT / patch['path']
        if digest(file) != patch['sha256']:
            raise ValueError(f'{name}: patch checksum mismatch')
        run(['patch', '-p1', '--batch', '--forward', '-i', file], source, patch_log)
    return source


def tree_digest(path):
    h = hashlib.sha256()
    for file in sorted(path.rglob('*')):
        if not file.is_file() or '.git' in file.relative_to(path).parts:
            continue
        h.update(str(file.relative_to(path)).encode())
        h.update(bytes.fromhex(digest(file)))
    return h.hexdigest()


def ffmpeg_build_links(build, source, sdk, tools):
    (build / 'tools').mkdir(exist_ok=True)
    for name, target in {'src': source, 'sdk': sdk, **tools}.items():
        path = build / name
        if path.is_symlink():
            path.unlink()
        path.symlink_to(target)


def build(args):
    lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
    for name, dep in lock['dependencies'].items():
        for patch in dep['patches']:
            if digest(ROOT / patch['path']) != patch['sha256']:
                raise ValueError(f'{name}: patch checksum mismatch')
    sdk, target, minimum = DESTINATIONS[args.destination]
    cmake_version = output('cmake', '--version')
    version = tuple(int(x) for x in cmake_version.splitlines()[0].split()[-1].split('.')[:2])
    if version < (3, 28):
        raise ValueError('CMake >= 3.28 is required; put a recent cmake on PATH before building')
    sdkpath = output('xcrun', '--sdk', sdk, '--show-sdk-path')
    prefix_root = ROOT / '.local/prefix'
    if args.app_extension:
        prefix_root /= 'media-extension'
    default = (prefix_root / args.destination).resolve()
    prefix = (args.prefix or default).resolve()
    if args.command == 'rebuild' and (prefix == default or default in prefix.parents):
        raise ValueError('rebuild requires a separate prefix, outside the default prefix')
    compiler = output('xcrun', '--sdk', sdk, '--find', 'clang')
    strip = output('xcrun', '--sdk', sdk, '--find', 'strip')
    metallib = output('xcrun', '--sdk', 'macosx', '--find', 'metallib')
    # SDK lookup can cache Xcode's placeholder compiler while the linker already
    # resolves to the installed Metal toolchain. Use and probe that same pair.
    metal = str(Path(metallib).with_name('metal'))
    subprocess.run([metal, '-v'], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)
    metal_target = {'macosx': 'air64-apple-macosx15.4',
                    'iphoneos': 'air64-apple-ios18.4',
                    'iphonesimulator': 'air64-apple-ios18.4-simulator'}[sdk]
    identity = {'schema': 1, 'destination': args.destination, 'target': target,
                'minimum_os': minimum, 'lock': lock, 'sdk': sdkpath,
                'sdk_version': output('xcrun', '--sdk', sdk, '--show-sdk-version'),
                'compiler': output(compiler, '--version'), 'strip': strip,
                'metal': metal, 'metallib': metallib, 'metal_target': metal_target,
                'cmake': cmake_version, 'builder': digest(Path(__file__)), 'debug_symbols': True}
    if args.app_extension:
        identity['application_extension_safe'] = True
    sources = {}
    if args.command == 'rebuild':
        for name in lock['dependencies']:
            source = args.work_source.resolve() / name
            if not source.is_dir():
                raise ValueError(f'work-source must contain {name}/')
            sources[name] = source
        identity['work_source_hashes'] = {name: tree_digest(path) for name, path in sources.items()}
    manifest = prefix / 'manifest.json'
    if manifest.exists():
        old = json.loads(manifest.read_text())
        if old['identity'] == identity and all(
            (prefix / f['path']).is_file() and (prefix / f['path']).stat().st_size == f['size']
            for f in old['files']
        ):
            if args.verify and any(digest(prefix / f['path']) != f['sha256'] for f in old['files']):
                raise ValueError('installed file checksum mismatch')
            print(f'REUSE {args.destination}')
            return
        raise ValueError('prefix differs from requested inputs or is incomplete; use a new --prefix')
    if prefix.exists() and any(prefix.iterdir()):
        raise ValueError('refusing to overwrite a prefix without a matching manifest')
    for name, dep in lock['dependencies'].items():
        if name not in sources:
            sources[name] = source_for(name, dep)
    prefix.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix=prefix.name + '-stage-', dir=prefix.parent))
    buildroot = ROOT / '.local/build/dependencies' / args.destination
    if args.app_extension:
        buildroot /= 'media-extension'
    buildroot /= prefix.name
    buildroot.mkdir(parents=True, exist_ok=True)
    log = buildroot / 'build.log'
    compile_flags = ['-g', *debug_prefix_flags(stage)]
    if args.app_extension:
        compile_flags.append(APP_EXTENSION_FLAG)
    env = os.environ.copy()
    # Never pick up Homebrew libraries/headers through the caller's build environment.
    for key in ('CPATH', 'LIBRARY_PATH', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'PKG_CONFIG_PATH'):
        env.pop(key, None)
    try:
        ff = buildroot / 'ffmpeg'
        ff.mkdir(exist_ok=True)
        ffmpeg_build_links(ff, sources['ffmpeg'], sdkpath, {
            'tools/clang': compiler, 'tools/strip': strip,
            'tools/metal': metal, 'tools/metallib': metallib,
        })
        dep = lock['dependencies']['ffmpeg']
        ff_flags = (f'-target {target} -isysroot ./sdk '
                    '-fdebug-compilation-dir=/libkirino-build/ffmpeg '
                    '-ffile-prefix-map=src=/libkirino-dependencies/ffmpeg')
        if args.app_extension:
            ff_flags += ' ' + APP_EXTENSION_FLAG
        # FFmpeg embeds its configure arguments in each library.
        arch = architecture(args.destination)
        cpu_flags = ['--arch=aarch64'] if arch == 'arm64' else ['--arch=x86_64', '--disable-x86asm']
        cmd = ['./src/configure', *dep['configure'], f'--prefix={FFMPEG_PREFIX}',
               '--enable-debug', '--enable-debug=2', '--disable-stripping',
               *cpu_flags, '--target-os=darwin', '--enable-cross-compile',
               '--cc=./tools/clang', '--strip=./tools/strip', '--sysroot=./sdk',
               f'--metalcc=./tools/metal -target {metal_target} -fmodules-cache-path=./metal-module-cache',
               '--metallib=./tools/metallib',
               f'--extra-cflags={ff_flags}', f'--extra-ldflags={ff_flags}']
        run(cmd, ff, log, env)
        config = (ff / 'config.h').read_text()
        components = (ff / 'config_components.h').read_text()
        for feature in ('GPL', 'NONFREE', 'VERSION3'):
            if f'#define CONFIG_{feature} 0' not in config:
                raise ValueError(f'unexpected FFmpeg license feature: {feature}')
        if '#define CONFIG_YADIF_VIDEOTOOLBOX_FILTER 1' not in components:
            raise ValueError('YADIF VideoToolbox was not enabled')
        run(['make', f'-j{args.jobs}'], ff, log, env)
        with tempfile.TemporaryDirectory(prefix='ffmpeg-install-', dir=stage) as install:
            run(['make', 'install', f'DESTDIR={install}'], ff, log, env)
            for child in (Path(install) / FFMPEG_PREFIX.lstrip('/')).iterdir():
                child.rename(stage / child.name)
        for file in (stage / 'lib/pkgconfig').glob('lib*.pc'):
            file.write_text(file.read_text().replace(f'prefix={FFMPEG_PREFIX}\n', f'prefix={stage}\n'))
        env['PKG_CONFIG_LIBDIR'] = str(stage / 'lib/pkgconfig')
        env['PKG_CONFIG_PATH'] = str(stage / 'lib/pkgconfig')
        for name in ('libpng', 'plutovg', 'plutosvg', 'libaribtlv', 'libaribcaption'):
            cc = buildroot / name
            cmd = ['cmake', '-S', sources[name], '-B', cc, '-G', 'Ninja',
                   *lock['dependencies'][name]['configure'],
                   *(f'-DCMAKE_{language}_FLAGS={shlex.join(compile_flags)}'
                     for language in ('C', 'CXX', 'OBJC', 'OBJCXX')),
                   f'-DCMAKE_INSTALL_PREFIX={stage}', f'-DCMAKE_PREFIX_PATH={stage}',
                   f'-DCMAKE_FIND_ROOT_PATH={stage}',
                   f'-DCMAKE_OSX_ARCHITECTURES={arch}',
                   f'-DCMAKE_OSX_DEPLOYMENT_TARGET={minimum}', f'-DCMAKE_OSX_SYSROOT={sdkpath}',
                   f'-DCMAKE_C_COMPILER={compiler}', f'-DCMAKE_CXX_COMPILER={compiler}++',
                   f'-DZLIB_LIBRARY={sdkpath}/usr/lib/libz.tbd',
                   f'-DZLIB_INCLUDE_DIR={sdkpath}/usr/include',
                   '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF', '-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF']
            if sdk != 'macosx':
                cmd += ['-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY']
            if name == 'plutosvg':
                cmd += [f'-Dplutovg_DIR={stage}/lib/cmake/plutovg']
            if name == 'libaribcaption':
                cmd += ['-U', '*PLUTOSVG*', '-U', 'pkgcfg_lib_*',
                        f'-DPNG_PNG_INCLUDE_DIR={stage}/include',
                        f'-DPNG_LIBRARY_RELEASE={stage}/lib/libpng16.dylib']
            run(cmd, ROOT, log, env)
            run(['cmake', '--build', cc, '--parallel', str(args.jobs)], ROOT, log, env)
            run(['cmake', '--install', cc], ROOT, log, env)
        # Install license sources alongside the development libraries.
        licenses = stage / 'share/licenses'
        for name, source in sources.items():
            destination = licenses / name
            destination.mkdir(parents=True)
            for file in source.glob('*'):
                if file.is_file() and (file.name.startswith(('LICENSE', 'COPYING'))):
                    shutil.copy2(file, destination / file.name)
        # Preserve notices embedded in utility sources as well as root license files.
        for relative in ('src/base/md5.c', 'src/base/md5.h', 'src/base/tinyxml2.cpp',
                         'src/base/tinyxml2.h', 'CMakeLists.txt'):
            file = sources['libaribcaption'] / relative
            shutil.copy2(file, licenses / 'libaribcaption' / file.name)
        for file in (sources['plutovg'] / 'source').glob('*'):
            if file.name == 'FTL.TXT' or file.name.startswith(('plutovg-ft-', 'plutovg-stb-')):
                shutil.copy2(file, licenses / 'plutovg' / file.name)
        # Generated package metadata must point to the final prefix, not the staging path.
        for pattern in ('**/*.pc', '**/*.cmake', '**/*.sh'):
            for file in stage.glob(pattern):
                file.write_text(file.read_text().replace(str(stage), str(prefix)))
        for library in ('avcodec', 'avformat', 'avutil', 'avfilter', 'swscale', 'swresample',
                        'aribcaption', 'aribtlv', 'png16', 'plutovg', 'plutosvg'):
            if not (stage / 'lib' / f'lib{library}.dylib').exists():
                raise ValueError(f'missing shared library: {library}')
        if args.app_extension:
            for library in sorted({file.resolve() for file in (stage / 'lib').glob('*.dylib')}):
                if 'APP_EXTENSION_SAFE' not in output('otool', '-hv', library).split():
                    raise ValueError(f'library lacks APP_EXTENSION_SAFE: {library.name}')
        symbols = stage / 'dSYMs'
        symbols.mkdir()
        for library in sorted({file.resolve() for file in (stage / 'lib').glob('*.dylib')}):
            create_debug_symbols(library, symbols / f'{library.name}.dSYM', log)
            run(['xcrun', 'strip', '-S', library], ROOT, log)
            run(['codesign', '--force', '--sign', '-', '--timestamp=none', library], ROOT, log)
        files = [{'path': str(f.relative_to(stage)), 'size': f.stat().st_size, 'sha256': digest(f)}
                 for f in sorted(stage.rglob('*')) if f.is_file()]
        record = {'identity': identity, 'files': files, 'local_build_log': str(log),
                  'ffmpeg_configuration': (ff / 'config.h').read_text()}
        (stage / 'manifest.json').write_text(json.dumps(record, indent=2) + '\n')
        if prefix.exists():
            prefix.rmdir()  # only an empty destination is permitted
        stage.rename(prefix)
        print(f'BUILT {args.destination}; log: {log.relative_to(ROOT)}')
    except BaseException:
        print(f'FAILED: log: {log}', file=sys.stderr)
        if log.exists():
            print('\n'.join(log.read_text(errors='replace').splitlines()[-18:]), file=sys.stderr)
        raise
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    for command in ('build', 'rebuild'):
        p = sub.add_parser(command)
        p.add_argument('--destination', choices=DESTINATIONS, required=True)
        p.add_argument('--prefix', type=Path, required=command == 'rebuild')
        p.add_argument('--work-source', type=Path, required=command == 'rebuild')
        p.add_argument('--jobs', type=int, default=min(os.cpu_count() or 2, 8))
        p.add_argument('--verify', action='store_true', help='verify all installed hashes on reuse')
        p.add_argument('--app-extension', action='store_true',
                       help='build macOS libraries with app-extension-safe compiler and linker flags')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if args.app_extension and DESTINATIONS[args.destination][0] != 'macosx':
        parser.error('--app-extension requires a macOS destination')
    try:
        build(args)
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print(f'FAIL dependencies: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
