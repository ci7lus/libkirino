#!/usr/bin/env python3
"""Install once, then launch one fixed capture app without rebuilding its identity."""
import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / '.local/debug-capture'
APP = HOME / 'KirinoCapture.app'
SOURCE = ROOT / 'tools/debug-capture/KirinoCapture.swift'
IDENTIFIER = 'io.github.ci7lus.libkirino.test.capture'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def files(app):
    return {str(p.relative_to(app)): digest(p) for p in sorted(app.rglob('*')) if p.is_file()}


def verify():
    receipt = json.loads((HOME / 'identity.json').read_text())
    if receipt['files'] != files(APP):
        raise ValueError('Capture app changed. Do not rebuild/re-sign an approved helper during a run.')
    subprocess.run(['codesign', '--verify', '--strict', APP], check=True)
    return receipt


def install(identity):
    if APP.exists():
        verify()
        print(f'REUSE {APP}; no rebuild or re-sign')
        return
    with tempfile.TemporaryDirectory(prefix='install-', dir=HOME) as temporary:
        stage = Path(temporary) / APP.name
        binary = stage / 'Contents/MacOS/KirinoCapture'
        binary.parent.mkdir(parents=True)
        subprocess.run(['xcrun', 'swiftc', '-parse-as-library', '-O', '-swift-version', '5',
                        '-target', 'arm64-apple-macosx15.4', '-module-cache-path', str(HOME / 'module-cache'),
                        '-framework', 'AppKit', '-framework', 'AVFoundation', '-framework', 'CoreGraphics',
                        '-framework', 'CoreMedia', '-framework', 'ScreenCaptureKit', str(SOURCE),
                        '-o', str(binary)], check=True)
        metadata = dict(CFBundleIdentifier=IDENTIFIER, CFBundleName='KirinoCapture',
                        CFBundleExecutable='KirinoCapture', CFBundlePackageType='APPL',
                        CFBundleVersion='1', LSUIElement=True, LSMinimumSystemVersion='15.4',
                        NSAudioCaptureUsageDescription='Capture only the selected libkirino test application output for debugging.')
        (stage / 'Contents/Info.plist').write_bytes(plistlib.dumps(metadata))
        subprocess.run(['codesign', '--sign', identity, '--identifier', IDENTIFIER, stage], check=True)
        requirement = subprocess.check_output(['codesign', '-d', '-r-', stage], stderr=subprocess.STDOUT, text=True)
        receipt = dict(identifier=IDENTIFIER, sourceSHA256=digest(SOURCE), signingIdentity=identity,
                       designatedRequirement=requirement.split('designated =>')[-1].strip(), files=files(stage))
        # Publish the receipt first; a failed app rename can safely be retried.
        (HOME / 'identity.json').write_text(json.dumps(receipt, indent=2) + '\n')
        stage.rename(APP)
    print(f'INSTALLED {APP}; grant permission once before capture')


def launch(arguments, output):
    verify()
    output.mkdir(parents=True, exist_ok=False)
    subprocess.run(['/usr/bin/open', '-n', '-W', '-g', '--stdout', str(output / 'helper.log'),
                    '--stderr', str(output / 'helper.err'), str(APP), '--args', *arguments], check=True)
    log = (output / 'helper.log').read_text()
    print(log, end='')
    return log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    setup = sub.add_parser('install', help='install if absent; never overwrite an existing helper')
    setup.add_argument('--sign', default='-', help='stable signing identity; default ad hoc, frozen binary')
    sub.add_parser('status', help='verify local identity without launching or requesting permission')
    for name in ('preflight', 'request-permission', 'audio', 'screenshot'):
        p = sub.add_parser(name)
        p.add_argument('--output', type=Path, required=True, help='fresh output directory for logs/results')
        if name in ('audio', 'screenshot'):
            p.add_argument('--target-pid', type=int, required=True)
        if name == 'audio':
            p.add_argument('--duration', type=float, required=True)
        if name == 'screenshot':
            p.add_argument('--window-id', type=int, required=True)
    args = parser.parse_args()
    HOME.mkdir(parents=True, exist_ok=True)
    with (HOME / 'operation.lock').open('a') as lock:
        # One capture or installer at a time; never kill an existing capture.
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if args.command == 'install':
            install(args.sign)
        elif args.command == 'status':
            receipt = verify()
            print(json.dumps(dict(app=str(APP), **receipt), indent=2))
        else:
            output = args.output.resolve()
            if args.command in ('preflight', 'request-permission'):
                launch(['--' + args.command], output)
            else:
                if args.target_pid <= 0:
                    raise ValueError('target PID must be positive')
                if args.command == 'audio' and not 0 < args.duration <= 3600:
                    raise ValueError('duration must be in (0, 3600] seconds')
                if args.command == 'screenshot' and not 0 < args.window_id <= 0xffffffff:
                    raise ValueError('window ID must be a positive UInt32')
                options = ['--target-pid', str(args.target_pid), '--report', str(output / 'report.json')]
                if args.command == 'audio':
                    options += ['--duration', str(args.duration), '--output-wav', str(output / 'audio.wav')]
                else:
                    options = ['--screenshot', *options, '--window-id', str(args.window_id),
                               '--output-png', str(output / 'window.png')]
                launch(options, output)
                report = output / 'report.json'
                if not report.is_file() or json.loads(report.read_text()).get('status') != 'captured':
                    raise ValueError(f'Capture did not complete; inspect {output}/helper.log and helper.err')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print(f'FAIL capture: {error}', file=sys.stderr)
        sys.exit(1)
