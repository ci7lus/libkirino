"""Acceptance of measured work, rather than merely successful process exits."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('measure_playback', ROOT / 'scripts/measure_playback.py')
MEASURE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MEASURE)


def report():
    return {'status': 'completed', 'sourceUnchanged': True, 'samples': [
        {'wall': n, 'cpuSeconds': n / 4, 'clockSeconds': 100 + n,
         'videoFrames': n * 60, 'audioSamples': n * 48000, 'state': 'playing',
         'diagnostics': 0, 'limits': 0, 'rendererFailed': False,
         'videoDisplayed': True, 'audioCoversClock': True}
        for n in range(7)]}


class PlaybackMeasurementTests(unittest.TestCase):
    def test_rejects_failed_or_nonprogressing_run(self):
        good = report()
        self.assertAlmostEqual(MEASURE.validate_run(good, 0, seconds=6, warmup=2)['cpuPercent'], 25)
        for changes in [{'state': 'failed'}, {'clockSeconds': 102}, {'videoFrames': 120},
                        {'audioSamples': 96000}, {'diagnostics': 1}, {'limits': 1},
                        {'rendererFailed': True}, {'videoDisplayed': False}, {'audioCoversClock': False}]:
            data = report()
            for row in data['samples'][3:]:
                row.update(changes)
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                MEASURE.validate_run(data, 0, seconds=6, warmup=2)
        for code, changes in [(1, {}), (0, {'status': 'failed'}),
                              (0, {'sourceUnchanged': False}), (0, {'samples': good['samples'][:3]})]:
            with self.subTest(code=code, changes=changes), self.assertRaises(ValueError):
                MEASURE.validate_run({**good, **changes}, code, seconds=6, warmup=2)

    def test_reports_per_run_mean_median_and_range(self):
        values = [{'cpuPercent': x} for x in [20, 40, 30, 22, 28]]
        self.assertEqual(MEASURE.summarize(values),
                         {'runs': 5, 'medianCPUPercent': 28, 'minCPUPercent': 20, 'maxCPUPercent': 40})

    def test_rates_use_steady_deltas_and_older_reports_remain_readable(self):
        data = report()
        for row in data['samples']:
            n = row['wall']
            row.update(uiUpdates=100 + n * 4, informationUpdates=50 + n * 3,
                       positionUpdates=10 + n,
                       informationWork={'deliveries': 50 + n * 3, 'programProjections': n * 60})
        measured = MEASURE.validate_run(data, 0, seconds=6, warmup=2)
        self.assertEqual(measured['positionUpdatesPerSecond'], 1)
        self.assertEqual(measured['informationWorkPerSecond']['programProjections'], 60)
        self.assertNotIn('informationWorkPerSecond',
                         MEASURE.validate_run(report(), 0, seconds=6, warmup=2))

    def test_rejects_nonfinite_or_reversed_measurements(self):
        for field, value in [('cpuSeconds', float('nan')), ('wall', float('inf')),
                             ('cpuSeconds', -1), ('wall', 1), ('clockSeconds', None)]:
            data = report()
            data['samples'][-1][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                MEASURE.validate_run(data, 0, seconds=6, warmup=2)


if __name__ == '__main__':
    unittest.main()
