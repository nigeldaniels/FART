#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay ACK measurements and check that inconsistent results fail without USB."""
import io
import os
import re
import subprocess
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

import qualify_ack as bench


SOURCES = ("bladerf", "b210")


def runs(source):
    path = Path(__file__).with_name(f"{source}-ack-results.txt")
    return path.read_text().split("\nrun=")[1:]


class AckTest(unittest.TestCase):
    def test_offline_control(self):
        output = Path(__file__).with_name("offline-ack-results.txt").read_text()
        good, bad = output.split("Negative control,", 1)
        bench.verify_ack(good, "offline")
        bench.verify_ack(bad, "offline", wrong_address=True)
        with self.assertRaises(ValueError):
            bench.verify_ack(bad, "offline")
        with self.assertRaises(ValueError):
            bench.verify_ack(good, "offline", wrong_address=True)

    def test_replay(self):
        for source in SOURCES:
            saved = runs(source)
            self.assertEqual(len(saved), 3)
            args = ["qualify_ack.py", __file__, __file__, source, "--serial", "ABC"]
            with self.subTest(source=source), patch("sys.argv", args), \
                    patch.object(bench, "trial", side_effect=[(0, log) for log in saved]) as trial, \
                    redirect_stdout(io.StringIO()) as out:
                bench.main()
                self.assertEqual(trial.call_count, 3)
                for call in trial.call_args_list:
                    self.assertEqual(call.args[2:], (source, "ABC"))
                self.assertIn("1536 virtual ACKs", out.getvalue())

    def test_wrong_receiver(self):
        for source, other in (("b210", "bladerf"), ("bladerf", "b210")):
            with self.subTest(source=source), self.assertRaises(ValueError):
                bench.verify_ack(runs(source)[0], other)

    def test_bench_command(self):
        for source, arg, timeout in (("b210", "b210", bench.SECONDS + 30),
                                     ("bladerf", "bladerf", 45),
                                     ("offline", "--self-test", 45)):
            serial = None if source == "offline" else "ABC"
            with self.subTest(source=source), patch.object(subprocess, "run") as run:
                bench.run_bench("bench", "/tmp", 5, source, serial)
                run.assert_called_once_with(
                    ["bench", "--ack-fd", "5", arg] + ([serial] if serial else []),
                    cwd="/tmp", pass_fds=(5,), stdin=None, timeout=timeout,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def test_timed_bench_command(self):
        with patch.object(subprocess, "run") as run:
            bench.run_bench("bench", "/tmp", 5, "bladerf", "ABC", 7)
            self.assertEqual(run.call_args.args[0],
                             ["bench", "--timed-ack-fd", "5", "bladerf", "ABC"])
            self.assertEqual(run.call_args.kwargs["stdin"], 7)

    def test_timed_requires_capture(self):
        for source in SOURCES:
            with self.subTest(source=source), self.assertRaisesRegex(ValueError, "handoff"):
                bench.verify_ack(runs(source)[0], source, timed=True)

    def test_timed_replay(self):
        here = Path(__file__).parent
        good, bad = (here / "offline-timed-ack-results.txt").read_text().split("Negative control,")
        bench.verify_ack(good, "offline", timed=True)
        bench.verify_ack(bad, "offline", wrong_address=True, timed=True)
        with self.assertRaises(ValueError):
            bench.verify_ack(bad.replace("compared=0", "compared=1"), "offline",
                             wrong_address=True, timed=True)

        saved = (here / "b210-timed-ack-results.txt").read_text().split("\nrun=")[1:]
        self.assertEqual(len(saved), 3)
        for run in saved:
            bench.verify_ack(run, "b210", timed=True)
        for old, new in (("compared=512", "compared=511"),
                         ("end_to_submit_us bytes=96", "missing"),
                         ("submit_to_first_us bytes=1500 samples=256 min=",
                          "submit_to_first_us bytes=1500 samples=256 min=-"),
                         ("accepted=511 late=1", "accepted=512 late=0")):
            with self.subTest(field=old):
                self.assertIn(old, saved[2])
                with self.assertRaises(ValueError):
                    bench.verify_ack(saved[2].replace(old, new, 1), "b210", timed=True)

    def test_queue_counts(self):
        maxima = {"burst": {96: 3000, 1500: 3000}, "last": {96: 3001, 1500: 4000}}
        output = "load model lead_us=1000 duration_us=3072 period_samples=30973 second_samples=5000\n"
        for delay in (4000, 6000, 8000, 9000, 9600, 9624, 10000, 12000):
            for method in ("burst", "last"):
                late = 2 if delay == 4000 and method == "last" else 0
                overlap = 256 if delay > 9624 else 0
                output += (f"load schedule delay_us={delay} method={method} "
                           f"accepted={512-late-overlap} late={late} overlap={overlap} busy=0\n")
        bench.verify_schedules(output, maxima)
        for old, new in (("lead_us=1000", "lead_us=0"), ("delay_us=6000", "delay_us=7000"),
                         ("late=2", "late=0"), ("overlap=256 busy=0", "overlap=0 busy=256"),
                         ("accepted=510 late=2", "accepted=512 late=0")):
            with self.subTest(field=old), self.assertRaises(ValueError):
                bench.verify_schedules(output.replace(old, new, 1), maxima)

    def test_timeout_preserves_diagnostics_and_fails(self):
        args = ["qualify_ack.py", __file__, __file__, "b210"]
        for output in (None, b"UHD startup\n"):
            error = subprocess.TimeoutExpired("bench", 62, output=output)
            with self.subTest(output=output), patch("sys.argv", args), \
                    patch.object(subprocess, "run", side_effect=error) as run, \
                    patch.object(bench, "trial", side_effect=lambda *a, **kw: bench.run_bench(
                        "bench", "/tmp", 5, "b210", None)), \
                    redirect_stdout(io.StringIO()) as out, \
                    self.assertRaisesRegex(SystemExit, "FAIL run 1 .*timed out"):
                bench.main()
            run.assert_called_once()
            self.assertEqual("UHD startup" in out.getvalue(), bool(output))
            self.assertNotIn("PASS", out.getvalue())

    def test_reject_bad_measurements(self):
        for source in SOURCES:
            log = runs(source)[0]
            for old, new in (("fault=none", "fault=timestamp_gap"),
                             ("tx_refused=0", "tx_refused=1"),
                             ("idle=31250", "idle=31249"),
                             ("virtual /", "other /"),
                             ("net: no TUN interface", "net: TUN enabled"),
                             ("received 512", "received 511"),
                             ("mpdu tx 512", "mpdu tx 513"),
                             ("rx 512 bad 0", "rx 512 bad 1"),
                             ("bytes=13 samples=646", "bytes=14 samples=646"),
                             ("matched=512", "matched=511"),
                             ("crc_ok=512", "crc_ok=511"),
                             ("crc_fail=0", "crc_fail=1"),
                             ("invalid=0", "invalid=1"),
                             ("offset_0_ok=128", "offset_0_ok=127"),
                             ("offset_500_ok=128", "offset_500_ok=127"),
                             ("samples=256 min=", "samples=255 min="),
                             ("end_to_first_ack_block_us bytes=96", "missing"),
                             ("end_to_last_ack_block_us bytes=1500", "missing"),
                             ("background_dbfs=", "background_dbfs=nan ignore=")):
                with self.subTest(source=source, item=old):
                    self.assertIn(old, log)
                    with self.assertRaises(ValueError):
                        bench.verify_ack(log.replace(old, new), source)
            with self.assertRaises(ValueError):
                bench.verify_ack(log + log, source)

    def test_bad_timing(self):
        for source in SOURCES:
            log = runs(source)[0]
            bad, n = re.subn(r"(end_to_first_ack_block_us bytes=96 .*max=)\d+",
                             r"\g<1>9999999", log)
            self.assertEqual(n, 1)
            with self.assertRaisesRegex(ValueError, "before first"):
                bench.verify_ack(bad, source)

    def test_stop_on_error(self):
        args = ["qualify_ack.py", __file__, __file__, "bladerf"]
        log = runs("bladerf")[0]
        with patch("sys.argv", args), redirect_stdout(io.StringIO()), \
                patch.object(bench, "trial", side_effect=[(0, log), (1, log)]) as trial, \
                self.assertRaisesRegex(SystemExit, "run 2"):
            bench.main()
        self.assertEqual(trial.call_count, 2)

    def test_reject_before_open(self):
        for source in ("bladerf", "b210", "offline"):
            args = ["qualify_ack.py", __file__, __file__, source, "--serial", "ABC"]
            with self.subTest(source=source), patch("sys.argv", args), \
                    patch.object(os, "sched_getscheduler", return_value=os.SCHED_FIFO), \
                    patch.object(bench, "trial") as trial, redirect_stderr(io.StringIO()), \
                    self.assertRaises(SystemExit):
                bench.main()
            trial.assert_not_called()


if __name__ == "__main__":
    unittest.main()
