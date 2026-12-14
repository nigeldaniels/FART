#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay the saved bladeRF logs without starting a daemon or opening a board."""
import io
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

import qualify_rx as bench


HERE = Path(__file__).resolve().parent
RUNS = (HERE / "bladerf-rx-results.txt").read_text().split("\nrun=")[1:]


class BenchTest(unittest.TestCase):
    def test_default_runs(self):
        self.assertEqual(len(RUNS), 3)
        with patch("sys.argv", ["qualify_bladerf.py", __file__]), \
                patch.object(bench, "run", side_effect=["", *RUNS]) as run, \
                redirect_stdout(io.StringIO()):
            bench.main("bladerf-rx")
        self.assertEqual(run.call_count, 4)
        for i, call in enumerate(run.call_args_list):
            cmd = call.args[0]
            self.assertEqual("--check-config" in cmd, i == 0)
            ini = Path(cmd[cmd.index("-c") + 1])
            self.assertEqual(ini, HERE.parents[1] / "platform/bladerf/configs/fartd-rx.ini")
            self.assertTrue(ini.is_file())
            self.assertEqual(cmd[cmd.index("-x") + 1], "32")
            self.assertEqual(cmd[cmd.index("-C") + 1], "none")
            self.assertIn("safety.tx_enable=no", cmd)
            self.assertIn("--no-tun", cmd)

    def test_reject_bad_results(self):
        for i, output in enumerate(RUNS, 1):
            self.assertEqual(bench.verify(output, "bladerf-rx"), 31250)
            for old, new in (("fault=none", "fault=overrun"),
                             ("delivered=31250", "delivered=31249"),
                             ("idle=31250", "idle=31251"),
                             ("samples=31250", "samples=30250"),
                             ("tx_refused=0", "tx_refused=1"),
                             ("high_water=", "high_water=99"),
                             ("rx_age_us", "missing")):
                with self.subTest(run=i, field=old):
                    self.assertIn(old, output)
                    with self.assertRaises(ValueError):
                        bench.verify(output.replace(old, new, 1), "bladerf-rx")

    def test_short_run(self):
        output = (HERE / "bladerf-control-results.txt").read_text()
        self.assertEqual(bench.verify(output, "bladerf-rx", min_blocks=1954), 1954)
        with self.assertRaises(ValueError):
            bench.verify(output, "bladerf-rx")


if __name__ == "__main__":
    unittest.main()
