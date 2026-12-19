#!/usr/bin/env python3
"""Host-only tests for the preflight that must run before remote input."""
import contextlib
import io
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import device_probe


class BuildPreflight(unittest.TestCase):
    expected = 'a1b2c3d012345678901234567890123456789012'

    def check_build(self, build, expected):
        gate = device_probe.Gate()
        with patch.object(device_probe, 'call', return_value=(200, {'build': build})), \
                contextlib.redirect_stdout(io.StringIO()):
            return device_probe.require_build(gate, expect_commit=expected), gate.verdict()

    def test_accepts_clean_matching_short_stamp(self):
        result, verdict = self.check_build({'commit': 'a1b2c3d', 'dirty': False}, self.expected)
        self.assertIsNotNone(result)
        self.assertEqual(verdict, 0)

    def test_complete_stamp_requires_exact_identity(self):
        for stamp in ('3' * 40, '5' * 64):
            with self.subTest(stamp_length=len(stamp)):
                build = {'commit': stamp, 'dirty': False}
                self.assertEqual(self.check_build(build, stamp), (build, 0))
                self.assertEqual(self.check_build(build, stamp[:7]), (None, 1))
                self.assertEqual(self.check_build(build, stamp[:-1] + '0'), (None, 1))
        self.assertEqual(self.check_build({'commit': '3' * 40, 'dirty': False}, '3' * 64),
                         (None, 1))

    def test_rejects_unknown_missing_dirty_or_wrong_build(self):
        for build, expected in (
            ({'commit': 'unknown', 'dirty': False}, self.expected),
            ({'commit': 'a1b2c3d'}, self.expected),
            ({'commit': 'a1b2c3d', 'dirty': True}, self.expected),
            ({'commit': 'b1c2d3e', 'dirty': False}, self.expected),
            ({'commit': 'a1b2c3d', 'dirty': False}, None),
        ):
            with self.subTest(build=build, expected=expected):
                self.assertEqual(self.check_build(build, expected), (None, 1))

    def test_refusal_does_not_run_the_scenario(self):
        with patch.object(sys, 'argv', ['device_probe.py', 'home',
                                       '--expect-commit=' + self.expected]), \
                patch.object(device_probe, 'call',
                             return_value=(200, {'build': {'commit': 'unknown'}})), \
                patch.dict(device_probe.SCENARIOS, {'home': self.fail}), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(device_probe.main(), 1)


class PerformanceEvidence(unittest.TestCase):
    @staticmethod
    def report(run='boot-a', start=101, interval=True):
        return {
            'schemaVersion': 1,
            'run': run,
            'budgetMs': 16.6,
            'endFrame': 160,
            'rolling': {'startFrame': start, 'endFrame': 160, 'scenes': {'home': {
                'frames': 60, 'droppedSamples': 0, 'overBudgetFrames': 3,
                'metrics': {'frameInterval': {
                    'count': 59, 'p50Ms': 16.6, 'p95Ms': 17, 'p99Ms': 21, 'maxMs': 24,
                } if interval else None},
            }}},
        }

    def test_only_a_wholly_new_measured_window_qualifies(self):
        self.assertIsNotNone(device_probe.fresh_frame_measurement(self.report(), 'boot-a', 100))
        for report in (self.report(run='boot-b'), self.report(start=99),
                       self.report(interval=False)):
            self.assertIsNone(device_probe.fresh_frame_measurement(report, 'boot-a', 100))

    def test_perf_reads_the_matching_run_and_reports_observations(self):
        gate = device_probe.Gate()
        start = {'player': {'frameBudget': {'run': 'boot-a', 'endFrame': 100}}}
        with patch.object(device_probe, 'state', return_value=start), \
                patch.object(device_probe, 'call', return_value=(200, self.report())) as call, \
                contextlib.redirect_stdout(io.StringIO()) as out:
            device_probe.scenario_perf(gate)
            self.assertEqual(gate.verdict(), 0)
            self.assertIn('"thresholdEnforced": false', out.getvalue())
        call.assert_called_once_with('/frame-budget?run=boot-a', base=None)

    def test_frozen_run_cannot_qualify(self):
        gate = device_probe.Gate()
        start = {'player': {'frameBudget': {'run': 'boot-a', 'endFrame': 100}}}
        with patch.object(device_probe, 'state', return_value=start), \
                patch.object(device_probe, 'call', return_value=(200, self.report(start=50))), \
                patch.object(device_probe.time, 'monotonic', side_effect=[0, 1, 16]), \
                patch.object(device_probe.time, 'sleep'), \
                contextlib.redirect_stdout(io.StringIO()):
            device_probe.scenario_perf(gate)
            self.assertEqual(gate.verdict(), 1)


if __name__ == '__main__':
    unittest.main()
