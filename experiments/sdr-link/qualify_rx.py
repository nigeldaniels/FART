#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run three consecutive 32-second RX checks or a short control check."""
import argparse
import datetime
import os
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from board_config import board_config


RADIO_RATE = {"bladerf-rx": 1_000_000, "b210-rx": 250_000}
SECONDS = 32
MIN_BLOCKS = SECONDS * 250_000 // 256


def record(output, backend, name):
    marker = f"{backend} {name} "
    rows = [line.partition(marker)[2] for line in output.splitlines() if marker in line]
    if len(rows) != 1:
        raise ValueError(f"expected exactly one {name} record")
    return dict(field.split("=", 1) for field in rows[0].split())


def verify(output, backend, min_blocks=MIN_BLOCKS):
    summary = record(output, backend, "summary")
    delivered = int(summary["delivered"])
    captured = int(summary["captured"])
    peak = int(summary["high_water"])
    if summary["fault"] != "none" or " error: " in output:
        raise ValueError("daemon reported a fault")
    if delivered < min_blocks or not 0 <= captured - delivered <= peak <= 32:
        raise ValueError("incomplete stream or inconsistent queue counts")
    if int(summary["idle"]) != delivered or int(summary["tx_refused"]):
        raise ValueError("expected exactly one idle response per block and no TX requests")
    for metric in ("queue_us", "processing_us", "rx_age_us"):
        row = record(output, backend, metric)
        if int(row["samples"]) != delivered or not (
                0 <= int(row["p50"]) <= int(row["p99"]) <= int(row["max"])):
            raise ValueError(f"incomplete or inconsistent {metric}")
    return delivered


def run(cmd, directory):
    start = time.monotonic()
    try:
        result = subprocess.run(cmd, cwd=directory, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=45)
    except subprocess.TimeoutExpired as exc:
        print((exc.stdout or b"").decode(errors="replace"))
        raise SystemExit("FAIL daemon timeout") from exc
    print(result.stdout, end="")
    print(f"exit={result.returncode} wall_s={time.monotonic() - start:.3f}", flush=True)
    if result.returncode:
        raise SystemExit("FAIL daemon exited with an error")
    return result.stdout


def check_control(proc, path, backend):
    status = {f"status.backend={backend}", "status.phy_profile=8",
              "status.sample_rate=250000", f"status.radio_rate={RADIO_RATE[backend]}",
              "status.block_len=256", "status.profile_pending=0",
              "status.tx_enable=0", "status.tx_active=0",
              "status.traffic=off", "status.tun=none"}
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
        client.settimeout(2)
        deadline = time.monotonic() + 12
        while proc.poll() is None and time.monotonic() < deadline:
            try:
                client.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                time.sleep(0.02)
        else:
            raise ValueError("daemon did not open its control socket")
        # Only query state or reaffirm receive-only settings on real hardware.
        for command, expected in (("status", status), ("tx off", set()),
                                  ("profile 8", {"profile.id=8"}),
                                  ("traffic off", set()),
                                  ("tx", {"tx.enable=0", "tx.active=0"}),
                                  ("status", status)):
            client.sendall(command.encode())
            reply = client.recv(65536).decode().splitlines()
            if reply[:1] != ["ok"] or not expected.issubset(reply):
                raise ValueError(f"unexpected reply to {command!r} — {reply}")
            print(f"PASS command={command!r}", flush=True)


def run_control(cmd, directory, path, backend):
    with subprocess.Popen(cmd, cwd=directory, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as proc:
        try:
            check_control(proc, path, backend)
        finally:
            try:
                output = proc.communicate(timeout=10)[0]
            except subprocess.TimeoutExpired as exc:
                proc.kill()
                print(proc.communicate()[0], end="")
                raise SystemExit("FAIL daemon timeout") from exc
            print(output, end="")
        if proc.returncode:
            raise ValueError(f"daemon exited with status {proc.returncode}")
        return output


def main(backend):
    config = board_config(backend)
    parser = argparse.ArgumentParser(description=f"{backend} — {__doc__}")
    parser.add_argument("fartd", type=Path, help="path to the enabled fartd executable")
    parser.add_argument("--serial", help="full radio serial if more than one is attached")
    parser.add_argument("--check-control", action="store_true",
                        help="run only the two-second receive and control socket test")
    args = parser.parse_args()
    seconds = 2 if args.check_control else SECONDS
    min_blocks = (seconds * 250_000 + 255) // 256
    cmd = [str(args.fartd.resolve(strict=True)), "-c", str(config),
           "-o", f"radio.backend={backend}", "-o", "safety.tx_enable=no",
           "--no-tun", "-x", str(seconds)]
    if args.serial:
        cmd.extend(["-o", f"radio.rx_device={args.serial}"])
    print(f"start={datetime.datetime.now().astimezone().isoformat()} "
          f"scheduler={os.sched_getscheduler(0)} nice={os.getpriority(os.PRIO_PROCESS, 0)} "
          f"cpus={sorted(os.sched_getaffinity(0))}")
    if os.sched_getscheduler(0) != os.SCHED_OTHER:
        parser.error("use normal scheduling for this test")
    print(f"config={config.name} seconds={seconds} min_blocks={min_blocks} "
          f"serial={'explicit' if args.serial else 'auto'}", flush=True)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "check.ctl"
        cmd.extend(["-C", str(path) if args.check_control else "none"])
        run(cmd + ["--check-config"], directory)
        if args.check_control:
            try:
                n = verify(run_control(cmd, directory, path, backend), backend, min_blocks)
            except (KeyError, ValueError, OSError) as exc:
                raise SystemExit(f"FAIL control check — {exc}") from exc
            print(f"PASS control check delivered={n}")
            return
        for i in range(1, 4):
            print(f"run={i}/3", flush=True)
            output = run(cmd, directory)
            try:
                n = verify(output, backend)
            except (KeyError, ValueError) as exc:
                raise SystemExit(f"FAIL run {i} — {exc}") from exc
            print(f"PASS run={i} raw_samples_delivered={n * 256 * RADIO_RATE[backend] // 250_000} "
                  f"modem_samples_delivered={n * 256}", flush=True)
    print("PASS three consecutive RX runs")
