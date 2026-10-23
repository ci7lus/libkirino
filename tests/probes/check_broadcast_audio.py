#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Verify finite process audio while public broadcast-resource reads repeat."""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
from scipy import signal
from scipy.io import wavfile


def validate_capture(report, pid, frames):
    assert report['status'] == 'captured' and report['targetPID'] == pid
    assert report['targetOnlyApplicationFilter']
    assert not report['microphoneCaptureEnabled'] and not report['screenOutputRegistered']
    for key in ['timestampDiscontinuityCount', 'insertedSilenceFrames', 'invalidCallbackCount']:
        assert report[key] == 0, key
    assert frames == report['totalCapturedFrames'] == report['totalWAVFrames']
    assert frames == sum(event['frameCount'] for event in report['events'])
    assert report['callbackCount'] == len(report['events'])
    written = 0
    previous_end = None
    for event in report['events']:
        assert event['sampleRate'] == 48000 and event['channels'] == 2
        assert event['frameCount'] > 0 and event['ptsTimescale'] > 0
        assert event['fileStartFrame'] == written and event['insertedSilenceFrames'] == 0
        assert abs(event['ptsGapFrames']) <= 2
        seconds = event['ptsValue']/event['ptsTimescale']
        assert abs(seconds-event['ptsSeconds']) <= 1/48000
        if previous_end is not None:
            assert abs((seconds-previous_end)*48000) <= 2.01, 'capture timestamp gap'
        previous_end = seconds + event['frameCount']/48000
        written += event['frameCount']


def normalized_match(template, captured):
    template = np.asarray(template, dtype=np.float64)
    captured = np.asarray(captured, dtype=np.float64)
    template = template - template.mean()
    n = len(template)
    assert len(captured) >= n
    energy = np.dot(template, template)
    assert energy > 1e-12, 'silent reference cannot establish alignment'
    sums = np.r_[0., np.cumsum(captured)]
    squares = np.r_[0., np.cumsum(captured * captured)]
    variance = squares[n:] - squares[:-n] - (sums[n:] - sums[:-n]) ** 2 / n
    numerator = signal.correlate(captured, template, mode='valid', method='fft')
    scores = np.zeros(len(numerator))
    valid = variance > max(1e-12, energy * 1e-8)
    scores[valid] = numerator[valid] / np.sqrt(variance[valid] * energy)
    assert np.max(np.abs(scores)) <= 1.00001, 'unstable correlation'
    position = int(np.argmax(scores))
    return position, float(scores[position])


def contiguous_runs(mask, minimum=240):
    edges = np.diff(np.r_[False, mask, False].astype(np.int8))
    return [(int(a), int(b)) for a, b in zip(np.flatnonzero(edges == 1),
                                          np.flatnonzero(edges == -1)) if b-a >= minimum]


def zero_runs(values, minimum=240):
    return contiguous_runs(np.max(np.abs(values), axis=1) <= 1e-8, minimum)


def compare_pcm(reference, captured):
    assert reference.ndim == captured.ndim == 2
    assert reference.shape[1] == captured.shape[1] == 2
    assert len(reference) >= 12288 and len(captured) >= len(reference)
    assert np.all(np.isfinite(reference)) and np.all(np.isfinite(captured))
    offsets, correlations = [], []
    for channel in range(2):
        offset, correlation = normalized_match(reference[:, channel], captured[:, channel])
        offsets.append(offset)
        correlations.append(correlation)
    assert abs(offsets[0]-offsets[1]) <= 2, 'channel alignment differs'
    active = np.flatnonzero(np.max(np.abs(captured), axis=1) > 1e-8)
    assert len(active), 'no captured sound'
    source_silence = set()
    source_silence_by_channel = []
    for channel in range(2):
        original_silence = np.zeros(len(reference), dtype=bool)
        for a, b in zero_runs(reference[:, channel:channel+1]):
            original_silence[a:b] = True
        count = 0
        for a, b in zero_runs(captured[:, channel:channel+1]):
            if a == 0 or b == len(captured):
                continue
            lo, hi = a-offsets[channel], b-offsets[channel]
            assert 0 <= lo < hi <= len(reference), 'unmapped interior silence'
            assert not contiguous_runs(~original_silence[lo:hi]), (
                'source-active silence', channel, a, b)
            if np.any(original_silence[lo:hi]):
                source_silence.add((a, b))
                count += 1
        source_silence_by_channel.append(count)
    assert min(correlations) >= .98, ('whole-source correlation', correlations)
    gains = []
    for channel, start in enumerate(offsets):
        expected = reference[:, channel].astype(np.float64)
        actual = captured[start:start+len(reference), channel].astype(np.float64)
        gain = float(np.dot(expected, actual)/np.dot(expected, expected))
        assert .98 <= gain <= 1.02, ('unity gain changed', channel, gain)
        gains.append(gain)
    edges = []
    for label, start in [('prefix', 0), ('tail', len(reference)-6144)]:
        for channel in range(2):
            expected = offsets[channel] + start
            lo, hi = max(0, expected-4), min(len(captured), expected+6144+4)
            position, correlation = normalized_match(reference[start:start+6144, channel],
                                                       captured[lo:hi, channel])
            assert correlation >= .98, ('missing source edge', label, channel, correlation)
            assert abs(position+lo-expected) <= 2, ('shifted edge', label, channel)
            chunks = []
            for block in range(0, 6144, 1024):
                expected = offsets[channel]+start+block
                lo, hi = max(0, expected-4), min(len(captured), expected+1024+4)
                position, score = normalized_match(
                    reference[start+block:start+block+1024, channel], captured[lo:hi, channel])
                assert score >= .98, ('missing source edge block', label, channel, block, score)
                assert abs(position+lo-expected) <= 2, ('shifted edge block', label, channel, block)
                chunks.append(dict(offset=block, correlation=score,
                                   alignmentFrames=position+lo-expected))
            edges.append(dict(edge=label, channel=channel, correlation=correlation, chunks=chunks))
    return dict(additionalSilenceAtLeast5ms=0, sourceSilenceAtLeast5ms=len(source_silence),
                sourceSilenceAtLeast5msByChannel=source_silence_by_channel,
                offsetFrames=offsets, wholeSourceCorrelation=correlations, edges=edges,
                estimatedGain=gains,
                referenceFrames=len(reference), capturedFrames=len(captured))


def check(probe, capture, reference, recorded, rate):
    assert rate == 48000 and recorded.dtype == np.float32
    assert probe['status'] == 'completed' and probe['mode'] == 'continuity'
    assert probe['ended'] and probe['audible'] and probe['acquisitionCycles'] > 1
    assert probe['displayedObservations'] > 1 and probe['windowID'] > 0
    assert probe['sourceUnchanged'] and probe['runtimeImages'] == probe['runtimeEnd']
    assert probe['audioFramesAfter'] == len(reference), 'native source audio count differs'
    assert probe['bodyByteCounts'] == [1024] * 2048
    expected = [hashlib.sha256(bytes([(module+resource) & 255]) * 1024).hexdigest()
                for module in range(128) for resource in range(16)]
    assert probe['bodyHashes'] == expected, 'resource body identity differs'
    final = probe['final']
    assert final['scope']['moduleCount'] == 128 and final['scope']['resourceCount'] == 2048
    assert final['bodyCopyBytes'] == probe['acquisitionCycles'] * 2048 * 1024
    assert probe['peakChargedBytes'] <= 64 * 1024**2
    for key in ['ingressRetiredDrops', 'ingressCapacityDrops', 'ingressBudgetDrops']:
        assert final['scope'][key] == 0, key
    validate_capture(capture, probe['pid'], len(recorded))
    return compare_pcm(reference, recorded)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True, type=Path)
    parser.add_argument('--capture', required=True, type=Path)
    parser.add_argument('--reference', required=True, type=Path, help='decoded 48 kHz stereo f32le')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    rate, recorded = wavfile.read(args.capture/'audio.wav')
    reference = np.fromfile(args.reference, dtype='<f4').reshape(-1, 2)
    try:
        result = check(json.loads(args.probe.read_text()),
                       json.loads((args.capture/'report.json').read_text()), reference, recorded, rate)
    except (AssertionError, KeyError, ValueError) as error:
        parser.exit(1, f'FAIL broadcast audio: {error}\n')
    result['evidence'] = 'exact-process digital output; acoustic output unverified'
    args.output.write_text(json.dumps(result, indent=2)+'\n')
    print('PASS broadcast audio; no added internal silence >=5ms; source prefix/tail preserved')


if __name__ == '__main__':
    main()
