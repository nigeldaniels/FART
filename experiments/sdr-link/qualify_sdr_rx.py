#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check one unarmed native SDR through fartd and fartctl. No peer or TUN."""
import argparse
import re
import subprocess
import tempfile
import time
from pathlib import Path

from board_config import board_config
from qualify_rx import MIN_BLOCKS, SECONDS


RATES = {"b210": 250_000, "bladerf": 1_000_000}
SWEEP = (8, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 8)


def command(build, board, serial, sock, profile):
    ini = board_config(board)
    cmd = [str(build / "src/daemon/fartd"), "-c", str(ini),
           "-o", f"radio.backend={board}", "-o", "radio.tx_device=",
           "-o", "safety.tx_enable=no", "-o", "test.traffic=off",
           "--no-tun", "-C", str(sock), "-p", str(profile), "-x", "55"]
    if serial:
        cmd.extend(["-o", f"radio.rx_device={serial}"])
    return cmd


def fields(reply):
    result = {}
    for line in reply.splitlines():
        key, eq, value = line.partition("=")
        if not key or not eq or key in result:
            raise ValueError(f"invalid or duplicate control field {line!r}")
        result[key] = value
    return result


def expect(values, key, expected):
    if values.get(key) != str(expected):
        raise ValueError(f"expected {key}={expected}, got {values.get(key)!r}")


def snapshot(control, board, profile, previous, minimum=1):
    """Require the selected modem rate and a progressing, idle RX stream."""
    tx = control("tx")
    for name in ("active", "enable"):
        expect(tx, "tx." + name, 0)
    for name in ("since_start_ms", "since_end_ms"):
        expect(tx, "tx." + name, -1)
    status = control("status")
    rate, block = (62500, 64) if profile <= 6 else (250000, 256)
    for key, expected in {
        "backend": board, "phy_profile": profile, "profile_pending": 0,
        "radio_rate": RATES[board], "radio_rate_fixed": RATES[board],
        "sample_rate": rate, "block_len": block, "tx_enable": 0,
        "tx_active": 0, "tx_inhibit_reason": "operator", "traffic": "off",
        "tun": "none",
    }.items():
        expect(status, "status." + key, expected)
    state = status["status.backend_state"]
    peak = re.fullmatch(r"e0,q([0-9]+),clip0,gap0,err0,us0", state)
    if not peak or not 1 <= int(peak[1]) <= 32:
        raise ValueError(f"unexpected backend state {state!r}")
    radio = control("radio")
    expect(radio, "radio.backend", board)
    for key in ("blocks_blanked", "tx_bursts", "tx_dropped", "tx_wd_trips",
                "tx_late", "xruns"):
        expect(radio, "radio." + key, 0)
    blocks = int(radio["radio.blocks"])
    delta = blocks - previous
    if delta < minimum:
        raise ValueError(f"profile {profile} delivered {delta} blocks, need {minimum}")
    print(f"{board} profile={profile} modem={rate} block={block} "
          f"radio={RATES[board]} blocks={blocks} delta={delta} state={state} "
          "tx_enable=0 tx_active=0 tx_bursts=0 xruns=0", flush=True)
    return blocks


def delay(proc, seconds):
    """Fail promptly on a daemon exit, including a premature clean exit."""
    try:
        code = proc.wait(timeout=seconds)
    except subprocess.TimeoutExpired:
        return
    raise ValueError(f"fartd stopped early with exit status {code}")


def exercise(proc, control, board, profile, sweep):
    delay(proc, 0.5)
    previous = snapshot(control, board, profile, 0)
    if sweep:
        for target in SWEEP:
            expect(control("profile", str(target)), "profile.id", target)
            delay(proc, 0.7)
            reply = control("profile")
            expect(reply, "profile.id", target)
            expect(reply, "profile.fails", 0)
            previous = snapshot(control, board, target, previous)
    else:
        # Allow for USB packet batching before checking 32 s of sample time.
        delay(proc, SECONDS + 0.1)
        snapshot(control, board, profile, previous, MIN_BLOCKS)
    control("quit")


def trial(build, board, serial, profile, sweep=False):
    with tempfile.TemporaryDirectory() as directory:
        sock = Path(directory) / "receiver.ctl"
        log = Path(directory) / "receiver.log"
        cmd = command(build, board, serial, sock, profile)

        def control(*args):
            return fields(subprocess.check_output(
                [build / "tools/fartctl/fartctl", "-r", "-s", sock, *args],
                text=True, timeout=4))

        subprocess.run(cmd + ["--check-config"], cwd=directory, check=True, timeout=10)
        print(f"Starting {board} {'sweep' if sweep else 'sustained RX'} "
              f"on profile {profile}", flush=True)
        with log.open("wb") as output:
            proc = subprocess.Popen(cmd, cwd=directory, stdout=output,
                                    stderr=subprocess.STDOUT)
            try:
                # A cold B210 may load both standard UHD images before listening.
                deadline = time.monotonic() + 35
                while not sock.is_socket():
                    if time.monotonic() >= deadline:
                        raise ValueError("no control socket after 35 seconds")
                    delay(proc, 0.1)
                exercise(proc, control, board, profile, sweep)
                if proc.wait(timeout=10):
                    raise ValueError(f"daemon exit status {proc.returncode}")
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=6)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                report = log.read_text(errors="replace")
                print(report, end="", flush=True)
        marker = f"{board}: armed=0 rate={RATES[board]} "
        if report.count(marker) != 1 or "armed=1" in report or " error: " in report:
            raise ValueError("missing unarmed startup or daemon error")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CMake build directory")
    parser.add_argument("board", choices=RATES)
    parser.add_argument("--serial", help="full serial when several boards are present")
    args = parser.parse_args()
    try:
        build = args.build.resolve(strict=True)
        for exe in ("src/daemon/fartd", "tools/fartctl/fartctl"):
            if not (build / exe).is_file():
                parser.error(f"missing {build / exe}")
        trial(build, args.board, args.serial, 8, sweep=True)
        for profile in (8, 1):
            trial(build, args.board, args.serial, profile)
    except (KeyError, ValueError, OSError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"FAIL {args.board} RX check — {exc}") from exc
    print(f"PASS {args.board} unarmed RX, 13 profiles and two {SECONDS}-second checks")


if __name__ == "__main__":
    main()
