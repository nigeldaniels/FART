#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exchange FART traffic with simulated SDRs and optionally a stock daemon."""
import argparse
import contextlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

from board_config import board_config


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def offline_station(build):
    station = build / "experiments/sdr-link/fart-sdr-station"
    version = subprocess.check_output([station, "--version"], text=True, timeout=5)
    if version.splitlines()[:1] != ["fartd offline-sdr-test"]:
        raise RuntimeError("only the isolated offline test station is accepted")
    return station


def medium_settings(pair, profile, sock):
    # The stock virtual radio accepts at most 8:1 decimation.
    narrow = "stock" in pair and profile <= 6
    rate = 250000 if narrow else 1000000
    env = dict(os.environ, LC_ALL="C", FART_TEST_CHANNEL=str(sock))
    env.pop("FART_TEST_NARROW_MEDIUM", None)
    if narrow:
        env["FART_TEST_NARROW_MEDIUM"] = "1"
    return env, ["-s", sock, "-r", str(rate), "-b", str(256 if narrow else 1024),
                 "-S", "1", "-n", "-70", "-i", "0", "-w", "2"]


def station_command(station, peer, board, i, sock, profile):
    if board == "stock":
        # Match platform/rpi-sx1255/configs/fartd.ini, including HARQ timing.
        harq_ms = (45, 45, 45, 45, 50, 50, 55, 55, 50, 50, 40, 50, 50)
        return [peer, "-s", sock, "-o", "radio.backend=virtual",
                "-o", "station.network_id=0x4D17", "-o", "mac.turnaround_us=3500",
                "-o", "mac.phy_rx_latency_us=5120", "-o", "profile1.phy_rx_latency_us=10000",
                "-o", f"profile{profile}.harq_rx_latency_us={harq_ms[profile-1] * 1000}"]
    port = {"b210": "TX/RX", "bladerf": "TX1"}[board]
    return [station, "-c", board_config(board), "-o", f"radio.rx_device=SIM-{i}",
            "-o", f"radio.tx_device=arm,0,{port},1,437000000,439000000",
            "-o", "safety.tx_enable=yes"]


def exchange(station, channel, peer, pair, profile):
    with tempfile.TemporaryDirectory(prefix="fart-interop-") as tmp, \
            contextlib.ExitStack() as cleanup:
        sock = Path(tmp) / "medium"
        env, options = medium_settings(pair, profile, sock)

        def launch(cmd, name):
            log = cleanup.enter_context((Path(tmp) / name).open("w+"))
            proc = subprocess.Popen(cmd, cwd=tmp, env=env, stdout=log, stderr=log)
            cleanup.callback(stop, proc)
            return proc, log

        medium, _ = launch([channel, *options, "-m", "freerun", "-q"], "channel")
        for _ in range(300):
            if sock.is_socket():
                break
            if medium.poll() is not None:
                raise RuntimeError("channel failed to start")
            time.sleep(.01)
        else:
            raise TimeoutError("channel socket")

        stations = []
        for i, board in enumerate(pair, 1):
            cmd = station_command(station, peer, board, i, sock, profile)
            cmd += ["-n", f"peer{i}", "-g", "N0CALL", "-a", str(i), "-p", str(profile),
                    "-S", str(i), "-x", "4", "--no-tun", "-o", "control.socket=none",
                    "-o", "auth.sign=no", "-o", "auth.mode=off", "-T", f"{3-i},{4-i},96"]
            stations.append(launch(cmd, board))
        results = []
        for board, (proc, log) in zip(pair, stations):
            proc.wait(timeout=25)
            log.seek(0)
            output = log.read()
            totals = re.findall(r"msdu sent (\d+) acked (\d+) received (\d+)", output)
            tx = re.search(r"simulated SDR: submitted=([1-9]\d*) rejected=0 fault=0", output)
            if (proc.returncode or not totals or min(map(int, totals[-1])) < 1
                    or (board != "stock" and not tx)):
                raise RuntimeError(f"profile {profile} {pair} {board}\n{output[-2500:]}")
            results.append("/".join(totals[-1]))
        print(profile, *pair, *results, flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("build", type=Path)
    ap.add_argument("--stock", type=Path, help="path to an independently built stock fartd")
    ap.add_argument("--profiles", type=int, choices=range(1, 14), nargs="+", default=range(1, 14))
    args = ap.parse_args()
    build = args.build.resolve()
    station = offline_station(build)
    channel = build / "tools/channeld/fart-channeld"
    pairs = [("b210", "bladerf")]
    peer = None
    if args.stock:
        peer = args.stock.resolve(strict=True)
        pairs.extend([("b210", "stock"), ("bladerf", "stock")])
    print("profile A B A-sent/acked/received B-sent/acked/received")
    for profile in args.profiles:
        for pair in pairs:
            exchange(station, channel, peer, pair, profile)


if __name__ == "__main__":
    main()
