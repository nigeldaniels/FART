# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the offline launch and bridge preconditions without any network setup."""
import contextlib
import io
from pathlib import Path
import unittest
from unittest.mock import call, patch

import sdr_data as data


class DataTest(unittest.TestCase):
    def test_normal_daemon_rejected_as_simulator(self):
        with patch("interop.subprocess.check_output", return_value="fartd dev\n"):
            with self.assertRaisesRegex(RuntimeError, "offline"):
                data.offline_station(Path("build"))

    def test_only_stock_narrow_needs_lower_medium_rate(self):
        with patch.dict("os.environ", {"FART_TEST_NARROW_MEDIUM": "1"}):
            for name, pair in data.PAIRS.items():
                for profile in range(1, 14):
                    env, opts = data.medium_settings(pair, profile, "test.sock")
                    low = name != "both" and profile <= 6
                    self.assertEqual("FART_TEST_NARROW_MEDIUM" in env, low)
                    self.assertEqual(opts[opts.index("-r") + 1], "250000" if low else "1000000")
                    self.assertEqual(opts[opts.index("-b") + 1], "256" if low else "1024")

    @patch("sdr_data.time.sleep")
    @patch("sdr_data.inside")
    def test_probe_again_only_after_resolution_failed(self, inside, sleep):
        inside.side_effect = [
            '[{"address":"02:00:00:00:00:02"}]', '[]', '',
            '[{"state":["INCOMPLETE"]}]', '[{"state":["FAILED"]}]', '',
            '[{"state":["REACHABLE"],"lladdr":"02:00:00:00:00:02"}]',
        ]
        with contextlib.redirect_stdout(io.StringIO()):
            data.resolve_bridge(1, 2, "192.0.2.2")
        requests = [c for c in inside.call_args_list if c.args[1] == "neigh"]
        self.assertEqual(requests, [
            call(1, "neigh", "replace", "192.0.2.2", "dev", "brtest", "nud", "none", "use")
        ] * 2)

    def test_wrong_ethernet_peer_fails(self):
        rows = ['[{"address":"02:00:00:00:00:02"}]',
                '[{"state":["STALE"],"lladdr":"02:00:00:00:00:03"}]']
        with patch("sdr_data.inside", side_effect=rows):
            with self.assertRaisesRegex(RuntimeError, "mismatch"):
                data.resolve_bridge(1, 2, "2001:db8:1::2")

    def test_unresolved_neighbour_times_out(self):
        rows = ['[{"address":"02:00:00:00:00:02"}]', '[{"state":["INCOMPLETE"]}]']
        with patch("sdr_data.inside", side_effect=rows), patch("sdr_data.time.sleep"), \
                patch("sdr_data.time.monotonic", side_effect=[0, 1, 13]):
            with self.assertRaises(TimeoutError):
                data.resolve_bridge(1, 2, "192.0.2.2")


if __name__ == "__main__":
    unittest.main()
