#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the offline ACK timing calculation with recorded and damaged logs."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import unittest
from unittest.mock import patch

from ack_budget import common, main, measured_windows


HERE = Path(__file__).resolve().parent
B210 = (HERE / "b210-ack-results.txt").read_text()
BLADE = (HERE / "bladerf-ack-results.txt").read_text()
TIMED_B210 = (HERE / "b210-timed-ack-results.txt").read_text()
TIMED_BLADE = (HERE / "bladerf-timed-ack-results.txt").read_text()


class BudgetTest(unittest.TestCase):
    def test_last_block_and_padded_duration(self):
        # Worst of three runs, rounded up to a 4 us sample. Reserve 768
        # samples even though the ACK waveform itself lasts only 646.
        self.assertEqual(measured_windows(B210, "b210", 0),
                         {96: (4160, 9624), 1500: (6832, 13956)})
        self.assertEqual(measured_windows(BLADE, "bladerf", 0),
                         {96: (7768, 9624), 1500: (9364, 13956)})

    def test_one_fixed_delay(self):
        for lead, expected in ((0, (9364, 9624)), (262, (9624, 9624)),
                               (263, (9628, 9624)), (1000, (10364, 9624))):
            with self.subTest(lead=lead):
                a = measured_windows(B210, "b210", lead)
                b = measured_windows(BLADE, "bladerf", lead)
                self.assertEqual(common([*a.values(), *b.values()]), expected)
                # Each length can still fit separately on both receivers.
                for size in (96, 1500):
                    first, last = common([a[size], b[size]])
                    self.assertLessEqual(first, last)

    def test_complete_bursts(self):
        a = measured_windows(TIMED_B210, "b210", 1000, timed=True)
        b = measured_windows(TIMED_BLADE, "bladerf", 1000, timed=True)
        self.assertEqual(a, {96: (3108, 9624), 1500: (6008, 13956)})
        self.assertEqual(b, {96: (7204, 9624), 1500: (9892, 13956)})
        self.assertEqual(common([*a.values(), *b.values()]), (9892, 9624))

    def test_timed_boundaries(self):
        # Slowest handoff was 8891 us. The short gap allows at most 9624 us.
        for lead, guard, expected in ((733, 0, (9624, 9624)), (734, 0, (9628, 9624)),
                                      (733, 1, (9624, 9620)), (0, 0, (8892, 9624))):
            with self.subTest(lead=lead, guard=guard):
                w = measured_windows(TIMED_BLADE, "bladerf", lead, timed=True, guard_us=guard)
                self.assertEqual(common(list(w.values())), expected)

    def test_separate_delays_with_return_guard(self):
        for log, name in ((TIMED_B210, "b210"), (TIMED_BLADE, "bladerf")):
            windows = measured_windows(log, name, 1000, timed=True, guard_us=1000)
            for size, delay in ((96, 8000), (1500, 12000)):
                with self.subTest(source=name, size=size):
                    first, last = windows[size]
                    self.assertLessEqual(first, delay)
                    self.assertLessEqual(delay, last)

    def test_timed_cli_defaults_and_override(self):
        for options, result in (([], "earliest=9892 latest=9624 fits=False"),
                                (["--lead-us", "0"], "earliest=8892 latest=9624 fits=True"),
                                (["--guard-us", "1"], "earliest=9892 latest=9620 fits=False")):
            with self.subTest(options=options), redirect_stdout(io.StringIO()) as out, \
                    patch("sys.argv", ["ack_budget.py", "--timed", *options]):
                main()
                self.assertIn(result, out.getvalue())

    def test_reject_bad_timed_inputs(self):
        with self.assertRaises(ValueError):
            measured_windows(TIMED_BLADE, "bladerf", 0, timed=True, guard_us=-1)
        for log in (BLADE, TIMED_B210, TIMED_BLADE.replace("queue=simulated", "queue=unknown"),
                    TIMED_BLADE.replace("compared=512", "compared=511", 1),
                    TIMED_BLADE.replace("second_samples=5000", "second_samples=5001", 1),
                    TIMED_BLADE.replace("end_to_submit_us bytes=96", "missing", 1)):
            with self.assertRaises(ValueError):
                measured_windows(log, "bladerf", 1000, timed=True)

    def test_reject_bad_inputs(self):
        with self.assertRaises(ValueError):
            measured_windows(B210, "b210", -1)
        for log in (BLADE, (HERE / "b210-ack-timeout.txt").read_text(),
                    B210.replace("run=3/3", "run=2/3"),
                    B210.replace("bench_exit=0", "bench_exit=1", 1),
                    B210.replace("fault=none", "fault=overrun", 1),
                    B210.replace("hardware_tx=off", "hardware_tx=on"),
                    B210.split("PASS three")[0]):
            with self.assertRaises(ValueError):
                measured_windows(log, "b210", 0)


if __name__ == "__main__":
    unittest.main()
