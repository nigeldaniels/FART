#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the native RX checker without starting a radio or a daemon."""
import io
import subprocess
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import Mock, patch

import qualify_sdr_rx as bench


class Receiver:
    def __init__(self, board, profile=8, step=700):
        self.board = board
        self.profile = profile
        self.blocks = 0
        self.step = step
        self.calls = []
        self.override = {}

    def __call__(self, name, *args):
        self.calls.append((name, *args))
        if name == "profile" and args:
            self.profile = int(args[0])
        if name == "radio":
            self.blocks += self.step
        narrow = self.profile in (1, 2, 3, 4, 5, 6)
        rate = 250000 if self.board == "b210" else 1000000
        reply = {
            "tx": dict(enable=0, active=0, since_start_ms=-1, since_end_ms=-1),
            "profile": dict(id=self.profile, fails=0),
            "status": dict(backend=self.board, phy_profile=self.profile,
                           sample_rate=62500 if narrow else 250000,
                           block_len=64 if narrow else 256, profile_pending=0,
                           radio_rate=rate, radio_rate_fixed=rate,
                           tx_enable=0, tx_active=0, tx_inhibit_reason="operator",
                           traffic="off", tun="none",
                           backend_state="e0,q13,clip0,gap0,err0,us0"),
            "radio": dict(backend=self.board, active="tx", blocks=self.blocks,
                          blocks_blanked=0, tx_bursts=0, tx_dropped=0,
                          tx_wd_trips=0, tx_late=0, xruns=0),
            "quit": {},
        }[name]
        result = {f"{name}.{k}": str(v) for k, v in reply.items()}
        result.update(self.override)
        return result


class NativeRxTest(unittest.TestCase):
    def test_arguments(self):
        for board in ("b210", "bladerf"):
            cmd = bench.command(Path("/build"), board, "AB1", "/tmp/private/sock", 1)
            ini = Path(cmd[cmd.index("-c") + 1])
            root = Path(__file__).resolve().parents[2]
            self.assertEqual(ini, root / "platform" / board / "configs/fartd.ini")
            self.assertTrue(ini.is_file())
            self.assertEqual(cmd[cmd.index("-C") + 1], "/tmp/private/sock")
            self.assertEqual(cmd[cmd.index("-p") + 1], "1")
            self.assertIn("--no-tun", cmd)
            self.assertEqual([cmd[i + 1] for i, arg in enumerate(cmd) if arg == "-o"],
                             [f"radio.backend={board}", "radio.tx_device=",
                              "safety.tx_enable=no", "test.traffic=off",
                              "radio.rx_device=AB1"])

    def test_raw_responses(self):
        self.assertEqual(bench.fields("status.callsign=\nstatus.name=a=b\n"),
                         {"status.callsign": "", "status.name": "a=b"})
        for reply in ("tx.active=0\ntx.active=1\n", "error\n", "=bad"):
            with self.assertRaises(ValueError):
                bench.fields(reply)

    @patch.object(bench, "delay")
    def test_profile_sweep(self, delay):
        for board in ("b210", "bladerf"):
            receiver = Receiver(board)
            with redirect_stdout(io.StringIO()):
                bench.exercise(None, receiver, board, 8, True)
            self.assertEqual([int(a[1]) for a in receiver.calls if len(a) > 1],
                             [8, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 8])
            self.assertTrue(all(a[0] == "profile" for a in receiver.calls if len(a) > 1))
            self.assertEqual(receiver.calls.count(("radio",)), 15)
            self.assertEqual(receiver.calls[-1], ("quit",))

    @patch.object(bench, "delay")
    def test_sustained_uses_delta(self, delay):
        for board in ("b210", "bladerf"):
            for profile in (8, 1):
                receiver = Receiver(board, profile, step=31250)
                with redirect_stdout(io.StringIO()):
                    bench.exercise(None, receiver, board, profile, False)
                    receiver.step = 31249
                    with self.assertRaisesRegex(ValueError, "31249 blocks"):
                        bench.exercise(None, receiver, board, profile, False)

    def test_reject_faults(self):
        for key, value in (
            ("tx.enable", "1"), ("tx.active", "1"), ("tx.since_start_ms", "20"),
            ("status.backend", "bladerf"), ("status.tx_active", "1"),
            ("status.tun", "radio0"), ("status.traffic", "on"),
            ("status.radio_rate", "1000000"), ("status.phy_profile", "1"),
            ("status.sample_rate", "62500"), ("status.block_len", "64"),
            ("status.profile_pending", "2"), ("radio.tx_dropped", "1"),
            ("radio.tx_bursts", "1"), ("radio.xruns", "1"), ("radio.blocks", "0"),
            ("status.backend_state", "e0,q33,clip0,gap0,err0,us0"),
            ("status.backend_state", "e0,q2,clip0,gap1,err0,us0"),
            ("status.backend_state", "e5,q1,clip0,gap0,err0,us0"),
        ):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                receiver = Receiver("b210")
                receiver.override[key] = value
                bench.snapshot(receiver, "b210", 8, 0)

    def test_early_exit(self):
        proc = Mock()
        proc.wait.side_effect = [subprocess.TimeoutExpired("test", 1), 0, 1]
        bench.delay(proc, 1)
        for _ in range(2):
            with self.assertRaisesRegex(ValueError, "stopped early"):
                bench.delay(proc, 1)


if __name__ == "__main__":
    unittest.main()
