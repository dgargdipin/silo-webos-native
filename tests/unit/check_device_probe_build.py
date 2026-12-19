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


if __name__ == '__main__':
    unittest.main()
