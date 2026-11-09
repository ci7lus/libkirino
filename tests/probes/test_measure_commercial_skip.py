#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check that the commercial skip measurement reports failed or partial runs."""
import contextlib
import io
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import measure_commercial_skip as measure  # noqa: E402

LABEL = dict(id='b0', start=100.0, end=190.0)
CATEGORY = 'sports'


def driver_row(press_id='b0', kind='break', **changes):
    row = dict(id=press_id, kind=kind, outcome='skipped', reason='gridEnded', requestedElapsed=120.0, pressElapsed=120.01,
               targetElapsed=189.5, timeToResult=3.0, timeToFirstFrame=3.5, firstDisplayedAgainstTarget=-0.01,
               wallStart=10.0, wallResult=13.0, wallFirstFrame=13.5, failure=None)
    row.update(changes)
    return row


def score(press_id='b0', kind='break', name='one', category=CATEGORY, effort='economical', **changes):
    label = LABEL if kind == 'break' else None
    return measure.score_press(driver_row(press_id, kind, **changes), label, 1000.0, [], name, effort, category)


def program(**changes):
    values = dict(targetElapsed=None, outcome='noBreakFound', reason=None)
    values.update(changes)
    return score('p0', 'program', **values)


class ScorePressTests(unittest.TestCase):
    def test_driver_error_is_excluded_not_a_missing_landing(self):
        row = score(outcome='none', reason=None, targetElapsed=None, failure='invalidState')
        self.assertEqual((row['excluded'], row['failure_kind']), ('failed', 'driver error'))
        summary = measure.summarize([row], 'x')
        self.assertEqual((summary['no_landing'], summary['break_presses_scored']), (0, 0))
        self.assertEqual(summary['failures_by_kind'], {'driver error': 1})
        self.assertEqual(summary['excluded_by_reason'], {'failed': 1})

    def test_failed_program_press_is_not_a_press_that_did_not_move(self):
        rows = [program(outcome='none', failure='invalidState'), program()]
        summary = measure.summarize(rows, 'x')
        self.assertEqual((summary['program_presses_scored'], summary['program_presses_moved']), (1, 0))
        self.assertEqual(summary['presses_total'], 2)

    def test_landing_without_target_is_a_failure(self):
        row = score(reason='readFailed', targetElapsed=None)
        self.assertEqual(row['failure_kind'], 'landing failed')
        self.assertEqual(measure.summarize([row], 'x')['outcomes'], {'skipped/readFailed': 1})

    def test_landing_after_a_read_failure_stays_a_landing_and_is_counted(self):
        summary = measure.summarize([score(reason='readFailed')], 'x')
        self.assertEqual((summary['landed'], summary['landed_after_read_failure']), (1, 1))

    def test_unrequested_cancel_and_source_change_are_failures(self):
        for outcome in ('cancelled', 'sourceChanged'):
            self.assertEqual(score(outcome=outcome, reason=None, targetElapsed=None)['excluded'], 'failed')

    def test_passed_is_a_scored_press_without_landing(self):
        row = score(outcome='passed', reason=None, targetElapsed=None)
        self.assertIsNone(row['excluded'])
        self.assertEqual(measure.summarize([row], 'x')['no_landing'], 1)

    def test_stalled_press_is_excluded_and_counted(self):
        far = score(pressElapsed=120.0 + measure.STALL_TOLERANCE_SECONDS + 0.01)
        near = score(pressElapsed=120.0 + measure.STALL_TOLERANCE_SECONDS - 0.01)
        missing = score(pressElapsed=None)
        self.assertEqual((far['excluded'], near['excluded'], missing['excluded']), ('stalled', None, 'stalled'))
        summary = measure.summarize([far, near, missing], 'x')
        self.assertEqual((summary['stalled_presses'], summary['landed']), (2, 1))

    def test_failure_takes_precedence_over_stall(self):
        self.assertEqual(score(outcome='none', failure='x', pressElapsed=None)['excluded'], 'failed')


class SummaryTests(unittest.TestCase):
    def test_landing_with_no_frame_is_counted(self):
        summary = measure.summarize([score(timeToFirstFrame=None, firstDisplayedAgainstTarget=None), score()], 'x')
        self.assertEqual(summary['landed_without_displayed_frame'], 1)
        self.assertEqual(summary['landed'], 2)

    def test_first_frame_statistics_are_signed_and_absolute(self):
        rows = [score(firstDisplayedAgainstTarget=-0.2), score(firstDisplayedAgainstTarget=0.1)]
        summary = measure.summarize(rows, 'x')
        self.assertAlmostEqual(summary['first_frame_minus_target_signed_median'], -0.05)
        self.assertAlmostEqual(summary['first_frame_minus_target_absolute_max'], 0.2)

    def test_p90_long_left_and_walk_lists(self):
        rows = [score(targetElapsed=189.5 - i) for i in range(11)]
        summary = measure.summarize(rows, 'x')
        self.assertAlmostEqual(summary['commercial_left_p90'], 9.5)
        self.assertEqual(summary['landings_leaving_over_1_5_s'], 9)
        self.assertEqual(len(summary['walks']['leaving_over_1_5_s']), 9)
        self.assertEqual(summary['ends_within_one_second'], 2)

    def test_continued_walk_reports_program_lost(self):
        summary = measure.summarize([score(targetElapsed=200.0), score()], 'x')
        self.assertEqual(summary['continued_into_program'], 1)
        self.assertEqual(summary['program_lost_median_when_continued'], 10.0)
        self.assertEqual(summary['walks']['continued_into_program'][0]['program_lost'], 10.0)

    def test_category_is_carried_and_summarized(self):
        rows = [score(category='a'), score(category='b', targetElapsed=None, outcome='noBreakFound', reason=None)]
        summary = measure.summarize(rows, 'x')
        self.assertEqual(summary['by_category']['a']['landed'], 1)
        self.assertEqual(summary['by_category']['b']['no_landing'], 1)
        self.assertNotIn('by_category', summary['by_category']['a'])

    def test_empty_rows_do_not_raise(self):
        self.assertIsNone(measure.summarize([], 'x')['commercial_left_p90'])


PLANNED = [dict(id='b0', kind='break', playFrom=88.0, press=120.0), dict(id='p0', kind='program', playFrom=270.0, press=300.0)]
RECORDING = dict(name='one', category=CATEGORY, size=1000000, duration=1000, breaks=[LABEL], program_presses=[300.0])


def report(*rows, status='completed'):
    return dict(status=status, presses=list(rows))


def both():
    return driver_row(), driver_row('p0', 'program', requestedElapsed=300.0, pressElapsed=300.0, targetElapsed=None,
                                    outcome='noBreakFound', reason=None)


class ScoreRunTests(unittest.TestCase):
    def run_score(self, data, exit_code=0, timed_out=False):
        return measure.score_run(RECORDING, 'economical', data, [], PLANNED, exit_code, timed_out)

    def test_complete_run_has_no_problems(self):
        result = self.run_score(report(*both()))
        self.assertEqual(result['problems'], [])
        self.assertFalse(any(r['excluded'] for r in result['rows']))

    def test_short_run_is_reported_and_not_scored(self):
        result = self.run_score(report(both()[0]))
        self.assertEqual((result['planned_presses'], result['reported_presses']), (2, 1))
        self.assertIn('missing', result['problems'][0])
        self.assertEqual(measure.summarize(result['rows'], 'x')['excluded_by_reason'], {'incomplete run': 1})

    def test_non_completed_status_and_exit_are_problems(self):
        self.assertIn('status failed', self.run_score(report(*both(), status='failed'))['problems'])
        self.assertIn('driver exit 3', self.run_score(report(*both()), 3)['problems'])

    def test_missing_report_is_a_problem(self):
        result = self.run_score(dict(status='no report', presses=[]))
        self.assertIn('status no report', result['problems'])
        self.assertEqual(result['rows'], [])

    def test_timeout_is_a_problem(self):
        result = self.run_score(report(both()[0], status='running'), None, True)
        self.assertEqual(result['status'], 'timeout')
        self.assertIn('driver timed out', result['problems'])

    def test_an_unexpected_press_is_a_problem(self):
        extra = driver_row('b9')
        self.assertTrue(self.run_score(report(*both(), extra))['problems'])


DRIVER = '''#!{python}
import json, os, sys, time
args = dict(zip(sys.argv[1::2], sys.argv[2::2]))
behaviour = os.environ['FAKE_DRIVER']
if behaviour == 'hang':
    time.sleep(30)
if behaviour == 'silent':
    sys.exit(0)
if behaviour == 'crash':
    sys.exit(7)
plan = json.load(open(args['--fixture']))
rows = [dict(id=p['id'], kind=p['kind'], outcome='noBreakFound', requestedElapsed=p['press'], pressElapsed=p['press'],
             wallStart=0, wallResult=0) for p in plan['presses']]
if behaviour == 'short':
    rows = rows[:-1]
json.dump(dict(status='completed', presses=rows), open(args['--report'], 'w'))
'''


class MainTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.root = Path(self.folder.name)
        self.driver = self.root / 'driver'
        self.driver.write_text(DRIVER.format(python=sys.executable))
        self.driver.chmod(self.driver.stat().st_mode | stat.S_IXUSR)
        media = self.root / 'media.ts'
        media.write_bytes(b'\0' * 188)
        self.corpus = self.root / 'corpus.json'
        self.corpus.write_text(json.dumps(dict(recordings=[dict(RECORDING, file=str(media))])))
        self.report = self.root / 'report'

    def main(self, behaviour, *extra):
        os.environ['FAKE_DRIVER'] = behaviour
        self.addCleanup(os.environ.pop, 'FAKE_DRIVER', None)
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = measure.main([str(self.corpus), '--manual', '--report', str(self.report), '--driver', str(self.driver),
                                 '--efforts', 'economical', '--timeout', '5', *extra])
        self.stderr = stderr.getvalue()
        self.summary = json.loads((self.report / 'summary-direct.json').read_text())
        return code

    def test_complete_run_exits_zero(self):
        self.assertEqual(self.main('ok'), 0)
        self.assertEqual(self.summary['incomplete_runs'], {})
        self.assertIn('landed', self.summary['field_notes'])

    def test_short_run_exits_non_zero_and_is_named(self):
        self.assertEqual(self.main('short'), 1)
        self.assertIn('one/economical', self.summary['incomplete_runs'])
        self.assertIn('INCOMPLETE', self.stderr)

    def test_crash_without_report_exits_non_zero(self):
        self.assertEqual(self.main('crash'), 1)
        self.assertEqual(self.summary['runs']['one/economical']['status'], 'no report')

    def test_timeout_is_handled_and_keeps_the_recording(self):
        self.assertEqual(self.main('hang', '--timeout', '0.5'), 1)
        self.assertEqual(self.summary['runs']['one/economical']['status'], 'timeout')

    def test_stale_report_is_not_scored(self):
        self.assertEqual(self.main('ok'), 0)
        self.assertEqual(self.main('silent'), 1)
        self.assertEqual(self.summary['runs']['one/economical']['status'], 'no report')

    def test_rescore_runs_nothing_and_matches(self):
        self.assertEqual(self.main('ok'), 0)
        expected = self.summary['summaries'][0]['outcomes']
        (self.driver).unlink()
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            code = measure.main([str(self.corpus), '--manual', '--rescore', '--report', str(self.report), '--efforts', 'economical'])
        saved = json.loads((self.report / 'summary-rescore.json').read_text())
        self.assertEqual((code, saved['summaries'][0]['outcomes']), (0, expected))

    def test_manual_is_required(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            measure.main([str(self.corpus), '--report', str(self.report), '--driver', str(self.driver)])
        self.assertEqual(caught.exception.code, 2)


if __name__ == '__main__':
    unittest.main()
