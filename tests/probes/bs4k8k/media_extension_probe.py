#!/usr/bin/env python3
"""Build an unsigned protocol probe without installing or enabling an extension."""
import hashlib
import json
from pathlib import Path
import plistlib
import subprocess

ROOT = Path(__file__).resolve().parents[3]
BUILD = ROOT / '.local/build/bs4k8k-feasibility/media-extension'
REPORT = ROOT / '.local/reports/bs4k8k-feasibility/media-extension'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    BUILD.mkdir(parents=True, exist_ok=True)
    REPORT.mkdir(parents=True, exist_ok=True)
    (REPORT / 'result.json').unlink(missing_ok=True)
    commands = []

    def run(command, name):
        result = subprocess.run([str(x) for x in command], cwd=ROOT,
                                capture_output=True, text=True, timeout=60)
        (REPORT / f'{name}.log').write_text(result.stdout + result.stderr)
        commands.append({'argv': [str(x) for x in command], 'exit': result.returncode})
        if result.returncode:
            (REPORT / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
            raise RuntimeError(f'{name} failed; see {REPORT / (name + ".log")}')
        return result.stdout

    source = ROOT / 'tests/probes/bs4k8k/media_extension_probe.mm'
    common = ['xcrun', 'clang++', '-std=c++20', '-fobjc-arc', '-fblocks',
              '-Wall', '-Wextra', '-Werror', '-mmacosx-version-min=15.4', source,
              '-framework', 'MediaExtension', '-framework', 'AVFoundation',
              '-framework', 'CoreMedia']
    executable = BUILD / 'probe'
    run(common + ['-DKIRINO_PROBE_MAIN', '-o', executable], 'compile')
    result = json.loads(run([executable], 'runtime'))
    if result.get('checks') != 8 or result.get('protocol_runtime') is not True:
        raise RuntimeError('protocol assertions did not execute')
    bundle = BUILD / 'KirinoFormatProbe.appex/Contents'
    (bundle / 'MacOS').mkdir(parents=True, exist_ok=True)
    binary = bundle / 'MacOS/KirinoFormatProbe'
    run(common + ['-bundle', '-o', binary], 'bundle')
    info = {
        'CFBundleExecutable': 'KirinoFormatProbe', 'CFBundlePackageType': 'XPC!',
        'CFBundleIdentifier': 'io.github.ci7lus.libkirino.test.formatprobe',
        'CFBundleDisplayName': 'Kirino format feasibility probe', 'CFBundleVersion': '1',
        'LSMinimumSystemVersion': '15.4',
        'EXAppExtensionAttributes': {
            'ClassImplementationID': 'io.github.ci7lus.libkirino.test.formatreader.probe',
            'EXExtensionPointIdentifier': 'com.apple.mediaextension.formatreader',
            'EXPrincipalClass': 'KirinoProbeExtension',
            'MTFileNameExtensionArray': ['kirino-feasibility'],
            'MTUTTypeArray': ['io.github.ci7lus.libkirino.test.formatprobe'],
            'ObjectName': 'Kirino format feasibility probe',
        },
    }
    (bundle / 'Info.plist').write_bytes(plistlib.dumps(info))
    entitlement = BUILD / 'Reader.entitlements'
    entitlement.write_bytes(plistlib.dumps({
        'com.apple.developer.mediaextension.formatreader': True,
        'com.apple.security.app-sandbox': True,
    }))
    run(['plutil', '-lint', bundle / 'Info.plist', entitlement], 'plist')
    run(['otool', '-l', binary], 'load-commands')
    report = {
        'result': result, 'source_sha256': digest(source),
        'artifacts_sha256': {str(path.relative_to(ROOT)): digest(path)
                             for path in (executable, binary)},
        'commands': commands,
        'limitations': ['Synthetic PCM only; no MMT byte-source read.',
                        'Unsigned bundle; no OS extension load or Finder Quick Look.',
                        'No HEVC/HDR or 22.2-channel extension output.',
                        'Build deployment target is not minimum-OS runtime evidence.'],
    }
    (REPORT / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(result))


if __name__ == '__main__':
    main()
