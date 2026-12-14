#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay the B210 bench logs through the command line without a device."""
import io
import runpy
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

import qualify_rx as bench


HERE = Path(__file__).resolve().parent
CLI = str(HERE / "qualify_b210.py")
RUNS = (HERE / "b210-rx-results.txt").read_text().split("\nrun=")[1:]
SHORT = (HERE / "b210-control-results.txt").read_text()


class B210BenchTest(unittest.TestCase):
    def test_runs(self):
        self.assertEqual(len(RUNS), 3)
        with patch("sys.argv", [CLI, __file__, "--serial", "AB1"]), \
                patch.object(bench, "run", side_effect=["", *RUNS]) as run, \
                redirect_stdout(io.StringIO()) as output:
            runpy.run_path(CLI, run_name="__main__")
        self.assertEqual(run.call_count, 4)
        for i, call in enumerate(run.call_args_list):
            cmd = call.args[0]
            self.assertEqual("--check-config" in cmd, i == 0)
            ini = Path(cmd[cmd.index("-c") + 1])
            self.assertEqual(ini, HERE.parents[1] / "platform/b210/configs/fartd-rx.ini")
            self.assertTrue(ini.is_file())
            self.assertEqual(cmd[cmd.index("-x") + 1], "32")
            self.assertEqual(cmd[cmd.index("-C") + 1], "none")
            for arg in ("radio.backend=b210-rx", "radio.rx_device=AB1",
                        "safety.tx_enable=no", "--no-tun"):
                self.assertIn(arg, cmd)
        counts = "raw_samples_delivered=8000000 modem_samples_delivered=8000000"
        self.assertEqual(output.getvalue().count(counts), 3)

    def test_short_run(self):
        with patch("sys.argv", [CLI, __file__, "--check-control"]), \
                patch.object(bench, "run", return_value="") as check, \
                patch.object(bench, "run_control", return_value=SHORT) as control, \
                redirect_stdout(io.StringIO()) as output:
            runpy.run_path(CLI, run_name="__main__")
        check.assert_called_once()
        control.assert_called_once()
        cmd, directory, path, backend = control.call_args.args
        self.assertEqual(backend, "b210-rx")
        self.assertEqual(path.parent, Path(directory))
        self.assertEqual(cmd[cmd.index("-C") + 1], str(path))
        self.assertEqual(cmd[cmd.index("-x") + 1], "2")
        self.assertIn("PASS control check delivered=1954", output.getvalue())

    def test_reject_faults(self):
        for output in (SHORT, RUNS[0] * 2, RUNS[0].replace("b210-rx", "bladerf-rx"),
                       RUNS[0].replace("fault=none", "fault=timestamp_gap"),
                       RUNS[0].replace("captured=31250", "captured=31249")):
            with self.assertRaises(ValueError):
                bench.verify(output, "b210-rx")


if __name__ == "__main__":
    unittest.main()
