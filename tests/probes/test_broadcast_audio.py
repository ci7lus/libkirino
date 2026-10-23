#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import copy
import unittest

import numpy as np

from check_broadcast_audio import compare_pcm, normalized_match, validate_capture


class BroadcastAudioTests(unittest.TestCase):
    def setUp(self):
        self.reference = np.random.default_rng(42).normal(0, .05, (24000, 2)).astype('float32')
        self.captured = np.pad(self.reference, ((4800, 4800), (0, 0)))
        frames = len(self.captured)
        self.report = dict(status='captured', targetPID=42, targetOnlyApplicationFilter=True,
                           microphoneCaptureEnabled=False, screenOutputRegistered=False,
                           timestampDiscontinuityCount=0, insertedSilenceFrames=0,
                           invalidCallbackCount=0, totalCapturedFrames=frames,
                           totalWAVFrames=frames, callbackCount=1,
                           events=[dict(frameCount=frames, sampleRate=48000, channels=2,
                                        ptsValue=0, ptsTimescale=48000, ptsSeconds=0,
                                        fileStartFrame=0, ptsGapFrames=0, insertedSilenceFrames=0)])

    def test_complete_prefix_and_tail(self):
        result = compare_pcm(self.reference, self.captured)
        self.assertEqual(result['additionalSilenceAtLeast5ms'], 0)
        self.assertEqual(result['offsetFrames'], [4800, 4800])

    def test_alignment_preserves_positive_polarity(self):
        values = np.array([1., 2., -3., 4., 6., -2., 4., 5.])
        captured = np.r_[-values, np.zeros(256), values]
        position, correlation = normalized_match(values, captured)
        self.assertEqual(position, len(values)+256)
        self.assertGreater(correlation, .98)

    def test_added_internal_silence_rejected(self):
        self.captured[12000:12240] = 0
        with self.assertRaisesRegex(AssertionError, 'source-active silence'):
            compare_pcm(self.reference, self.captured)

    def test_unity_output_cannot_hide_gain_change(self):
        with self.assertRaisesRegex(AssertionError, 'unity gain'):
            compare_pcm(self.reference, self.captured*.5)

    def test_original_silence_is_separate(self):
        self.reference[7000:7500] = 0
        self.captured = np.pad(self.reference, ((4800, 4800), (0, 0)))
        result = compare_pcm(self.reference, self.captured)
        self.assertEqual(result['additionalSilenceAtLeast5ms'], 0)
        self.assertEqual(result['sourceSilenceAtLeast5ms'], 1)

    def test_original_silence_cannot_hide_added_five_milliseconds(self):
        self.reference[8000:12800] = 0
        self.captured = np.pad(self.reference, ((4800, 4800), (0, 0)))
        self.captured[4800+12800:4800+13040] = 0
        with self.assertRaisesRegex(AssertionError, 'source-active silence'):
            compare_pcm(self.reference, self.captured)

    def test_loss_in_either_channel_is_rejected(self):
        for channel in range(2):
            captured = self.captured.copy()
            captured[12000:12240, channel] = 0
            with self.subTest(channel=channel), self.assertRaisesRegex(
                    AssertionError, 'source-active silence'):
                compare_pcm(self.reference, captured)

    def test_short_missing_prefix_or_tail_is_rejected(self):
        for edge in ['prefix', 'tail']:
            captured = self.captured.copy()
            if edge == 'prefix':
                captured[4800:4800+128] = 0
            else:
                captured[4800+len(self.reference)-128:] = 0
            with self.subTest(edge=edge), self.assertRaises(AssertionError):
                compare_pcm(self.reference, captured)

    def test_zero_crossings_cannot_split_an_added_silent_interval(self):
        mono = (.05*np.sin(2*np.pi*np.arange(24000)/100)).astype('float32')
        reference = np.column_stack([mono, mono])
        captured = np.pad(reference, ((4800, 4800), (0, 0)))
        captured[12000:12240] = 0
        with self.assertRaisesRegex(AssertionError, 'source-active silence'):
            compare_pcm(reference, captured)

    def test_missing_tail_rejected(self):
        self.captured[-4800-2048:-4800] = 0
        with self.assertRaises(AssertionError):
            compare_pcm(self.reference, self.captured)

    def test_capture_quality(self):
        validate_capture(self.report, 42, len(self.captured))

    def test_incomplete_capture_cannot_pass(self):
        for key in ['timestampDiscontinuityCount', 'insertedSilenceFrames', 'invalidCallbackCount']:
            report = copy.deepcopy(self.report)
            report[key] = 1
            with self.assertRaises(AssertionError):
                validate_capture(report, 42, len(self.captured))
        with self.assertRaises(AssertionError):
            validate_capture(self.report, 43, len(self.captured))
        with self.assertRaises(AssertionError):
            validate_capture(self.report, 42, len(self.captured)-1)

    def test_event_gap_cannot_hide_behind_zero_summary(self):
        self.report['events'][0]['ptsGapFrames'] = 240
        with self.assertRaises(AssertionError):
            validate_capture(self.report, 42, len(self.captured))


if __name__ == '__main__':
    unittest.main()
