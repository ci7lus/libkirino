#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Capture one finite broadcast-continuity trial with the fixed helper."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]


def digest(path):
    value = hashlib.sha256()
    with path.open('rb') as stream:
        while block := stream.read(1024*1024):
            value.update(block)
    return value.hexdigest()


def wait_for(predicate, process, seconds, message):
    deadline = time.monotonic()+seconds
    while not predicate():
        assert process.poll() is None, message
        assert time.monotonic() < deadline, message
        time.sleep(.02)


def run(args):
    app = args.app.resolve()
    metadata = plistlib.loads((app/'Contents/Info.plist').read_bytes())
    identifier = metadata['CFBundleIdentifier']
    assert identifier == 'io.github.ci7lus.libkirino.test' or identifier.startswith(
        'io.github.ci7lus.libkirino.test.')
    executable = app/'Contents/MacOS'/metadata['CFBundleExecutable']
    source = args.input.resolve()
    identity = ROOT/'.local/debug-capture/identity.json'
    initial = dict(executable=digest(executable), input=digest(source), captureIdentity=digest(identity))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = output/'probe.json'
    capture = None
    with (output/'player.log').open('w') as log, (output/'capture-command.log').open('w') as capture_log:
        player = subprocess.Popen([
            str(executable), '--scenario', 'broadcast-data', '--broadcast-mode', 'continuity',
            '--fixture', str(source), '--duration', str(args.playback_seconds), '--audio', 'audible',
            '--report', str(report)], stdout=log, stderr=subprocess.STDOUT)
        try:
            wait_for(report.exists, player, 25, 'player did not become ready')
            first = json.loads(report.read_text())
            assert first['pid'] == player.pid and first['status'] == 'ready' and first['windowID'] > 0
            helper = [sys.executable, str(ROOT/'scripts/debug_capture.py')]
            capture = subprocess.Popen([
                *helper, 'audio', '--target-pid', str(player.pid), '--duration',
                str(args.capture_seconds), '--output', str(output/'audio')],
                stdout=capture_log, stderr=subprocess.STDOUT)
            ready, wav = output/'audio/helper.log', output/'audio/audio.wav'
            wait_for(lambda: ready.exists() and 'CAPTURE_READY' in ready.read_text()
                     and wav.exists() and wav.stat().st_size > 44,
                     capture, 15, 'capture did not produce initial samples')
            assert player.poll() is None, 'player exited before capture readiness'
            report.with_suffix('.go').touch()
            assert capture.wait(timeout=args.capture_seconds+15) == 0, 'capture failed'
            wait_for(lambda: json.loads(report.read_text())['status'] in ['completed', 'failed'],
                     player, args.playback_seconds, 'player did not complete the finite input')
            final = json.loads(report.read_text())
            assert final['status'] == 'completed', final.get('failure')
            subprocess.run([
                *helper, 'screenshot', '--target-pid', str(player.pid), '--window-id',
                str(first['windowID']), '--output', str(output/'window')], check=True,
                stdout=capture_log, stderr=subprocess.STDOUT)
            report.with_suffix('.finish').touch()
            assert player.wait(timeout=10) == 0, 'player failed after output capture'
            assert initial == dict(executable=digest(executable), input=digest(source),
                                   captureIdentity=digest(identity)), 'input or artifact changed'
            (output/'identities.json').write_text(json.dumps(
                initial | dict(unchanged=True, pid=player.pid), indent=2)+'\n')
            print(json.dumps(dict(status='captured', acquisitionCycles=final['acquisitionCycles'],
                                  audioFrames=final['audioFramesAfter'],
                                  displayedObservations=final['displayedObservations'])))
        finally:
            if player.poll() is None:
                player.terminate()
                player.wait(timeout=5)
            if capture is not None and capture.poll() is None:
                capture.wait(timeout=args.capture_seconds+15)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=Path, required=True, help='frozen KirinoTest probe bundle')
    parser.add_argument('--input', type=Path, required=True, help='finite 128-module/2048-resource TS')
    parser.add_argument('--output', type=Path, required=True, help='fresh output directory')
    parser.add_argument('--playback-seconds', type=float, default=20, help='finite playback deadline')
    parser.add_argument('--capture-seconds', type=float, default=14)
    args = parser.parse_args()
    if not 0 < args.playback_seconds <= 86400 or not 0 < args.capture_seconds <= 3600:
        parser.error('durations exceed supported bounds')
    try:
        run(args)
    except (AssertionError, OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        parser.exit(1, f'FAIL broadcast capture: {error}\n')


if __name__ == '__main__':
    main()
