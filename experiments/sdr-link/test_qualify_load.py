#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the live load runner against saved results with no USB access."""
import io
import os
import re
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

import qualify_load as bench


HERE = Path(__file__).resolve().parent


def saved_runs(filename):
    return (HERE / filename).read_text().split("\nrun=")[1:]


RUNS = saved_runs("b210-load-results.txt")


class LoadTest(unittest.TestCase):
    def test_three_runs(self):
        for radio, runs, serial in (("b210", RUNS, ["AB1"]),
                                    ("bladerf", saved_runs("bladerf-load-results.txt"), [])):
            args = ["qualify_load.py", __file__, radio]
            if serial:
                args.extend(["--serial", *serial])
            with self.subTest(radio=radio), patch("sys.argv", args), \
                    patch.object(bench, "run", side_effect=runs) as run, \
                    redirect_stdout(io.StringIO()) as output:
                self.assertEqual(len(runs), 3)
                bench.main()
                self.assertEqual(run.call_count, 3)
                for call in run.call_args_list:
                    self.assertEqual(call.args[0], [str(Path(__file__).resolve()), radio, *serial])
                self.assertIn("1536 verified payloads", output.getvalue())

    def test_baseline_has_no_injected_frames(self):
        runs = saved_runs("bladerf-shared-rx-results.txt")
        self.assertEqual(len(runs), 3)
        for trial in runs:
            self.assertEqual(bench.verify(trial, "bladerf-rx"), 31250)
            with self.assertRaises(ValueError):
                bench.verify_load(trial, "bladerf")

    def test_pilot_header_candidate(self):
        pilot = (HERE / "b210-load-pilot.txt").read_text()
        self.assertIn("header_errors=1", pilot)
        bench.verify_load(pilot, "b210")

    def test_stop_on_fault(self):
        bad = RUNS[1].replace("fault=none", "fault=timestamp_gap")
        with patch("sys.argv", ["qualify_load.py", __file__, "b210"]), \
                patch.object(bench, "run", side_effect=[RUNS[0], bad]) as run, \
                redirect_stdout(io.StringIO()), self.assertRaisesRegex(SystemExit, "run 2"):
            bench.main()
        self.assertEqual(run.call_count, 2)

    def test_scheduler(self):
        with patch("sys.argv", ["qualify_load.py", __file__, "bladerf"]), \
                patch.object(os, "sched_getscheduler", return_value=os.SCHED_FIFO), \
                patch.object(bench, "run") as run, redirect_stderr(io.StringIO()), \
                self.assertRaises(SystemExit):
            bench.main()
        run.assert_not_called()

    def test_reject_bad_results(self):
        trial = RUNS[0]
        for old, new in (("source=b210", "source=bladerf"), ("profile=8", "profile=7"),
                         ("b210-rx", "bladerf-rx"), ("tx_refused=0", "tx_refused=1"),
                         ("blocks=31250", "blocks=31249"), ("matched=512", "matched=511"),
                         ("invalid=0", "invalid=1"), ("crc_fail=0", "crc_fail=1"),
                         ("gaps=0", "gaps=1"), ("over_1024us=", "over_1024us=99999"),
                         ("offset_500_ok=128", "offset_500_ok=127"),
                         ("samples=256 min=", "samples=255 min="),
                         ("background_dbfs=", "background_dbfs=nan ignore="),
                         ("burst_end_to_callback_us bytes=1500", "missing")):
            with self.subTest(field=old):
                self.assertIn(old, trial)
                with self.assertRaises(ValueError):
                    bench.verify_load(trial.replace(old, new), "b210")
        with self.assertRaises(ValueError):
            bench.verify_load(trial + trial, "b210")

    def test_projected_time_can_be_signed(self):
        trial = RUNS[0]
        for name in ("burst_end", "final_block"):
            pattern = rf"({name}_to_callback_us bytes=96 samples=256 min=)-?\d+"
            changed, n = re.subn(pattern, r"\g<1>-2", trial)
            self.assertEqual(n, 1)
            if name == "burst_end":
                bench.verify_load(changed, "b210")
            else:
                with self.assertRaises(ValueError):
                    bench.verify_load(changed, "b210")


if __name__ == "__main__":
    unittest.main()
