#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Capture real fartd ACKs in memory with offline noise or one live RX clock."""
import argparse
from contextlib import ExitStack
import datetime
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time

from qualify_rx import MIN_BLOCKS, SECONDS, record, verify


def run_bench(bench, directory, fd, source, serial, capture=None):
    mode = "--timed-ack-fd" if capture is not None else "--ack-fd"
    args = [bench, mode, str(fd), "--self-test" if source == "offline" else source]
    if serial:
        args.append(serial)
    # A cold B210 open can include USB re-enumeration and FPGA loading.
    # The device read limits and the 32 seconds of samples stay unchanged.
    timeout = SECONDS + 30 if source == "b210" else 45
    try:
        return subprocess.run(args, cwd=directory, pass_fds=(fd,), stdin=capture, timeout=timeout,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except subprocess.TimeoutExpired as exc:
        # TimeoutExpired carries partial output as bytes even in text mode.
        if exc.stdout:
            print(exc.stdout.decode(errors="replace"), flush=True)
        raise


def trial(bench, station, source, serial=None, address=2, timed=False):
    live = source != "offline"
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryFile("w+") as log, \
            socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as listener, ExitStack() as stack:
        tx = rx = None
        if timed:
            tx, rx = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            stack.enter_context(tx)
            stack.enter_context(rx)
        path = str(Path(tmp).resolve() / "m.sock")
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(4)
        cmd = [station, "-o", "radio.backend=virtual", "-s", path, "-n", "ackbench",
               "-a", str(address), "-N", "0x4d17", "-p", "8", "-S", "2", "-C", "none",
               "--no-tun", "-o", "net.ipv6=off", "-o", "auth.mode=off",
               "-o", "auth.sign=no", "-o", "mac.hello=no", "-x", str(SECONDS if live else 2)]
        start = time.monotonic()
        with subprocess.Popen(cmd, cwd=tmp, stdin=tx, stdout=log, stderr=subprocess.STDOUT) as proc:
            try:
                peer, _ = listener.accept()
                with peer:
                    # Only negotiate here. The C loop owns all timed exchanges.
                    peer.settimeout(3)
                    header = struct.Struct("<4sHHIIQ")
                    hello = header.pack(b"FART", 1, 1, 0, 0, 0) + b"ackbench".ljust(32, b"\0")
                    if peer.recv(len(hello) + 1) != hello:
                        raise ValueError("bad virtual station greeting")
                    peer.sendall(header.pack(b"FART", 1, 2, 0, 0, 0) +
                                 struct.pack("<IIIIQ", 0, 250000, 256, 0, 0))
                    peer.setblocking(True)
                    result = run_bench(bench, tmp, peer.fileno(), source, serial, rx)
                    print(result.stdout, end="")
                proc.wait(timeout=3)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                log.seek(0)
                daemon = log.read()
                print(daemon, end="")
        print(f"bench_exit={result.returncode} daemon_exit={proc.returncode} "
              f"wall_s={time.monotonic() - start:.3f}", flush=True)
        if proc.returncode:
            raise ValueError("virtual station exited with an error")
        if timed:
            # The bench consumed exactly one record per first active block.
            # Check for extras even on the wrong-address run with no ACKs.
            tx.close()
            if rx.recv(1, socket.MSG_DONTWAIT):
                raise ValueError("unexpected extra ACK handoff")
        return result.returncode, result.stdout + daemon


def verify_schedules(output, maxima):
    """Cross-check the queue against the two DATA gaps and observed maxima."""
    if record(output, "load", "model") != dict(lead_us="1000", duration_us="3072",
                                                period_samples="30973", second_samples="5000"):
        raise ValueError("unexpected queue model")
    delays = (4000, 6000, 8000, 9000, 9600, 9624, 10000, 12000)
    if output.count("load schedule ") != 2 * len(delays):
        raise ValueError("incomplete queue sweep")
    for delay in delays:
        # Overlap is classified first. At 250 kS/s the two available
        # gaps last 12696 and 17028 us. Reserve all three ACK blocks.
        sizes = [size for size, limit in ((96, 9624), (1500, 13956)) if delay <= limit]
        late = {}
        for method in ("burst", "last"):
            row = record(output, "load", f"schedule delay_us={delay} method={method}")
            counts = [int(row[k]) for k in ("accepted", "late", "overlap", "busy")]
            late[method] = counts[1]
            missed = any(maxima[method][size] + 1000 > delay for size in sizes)
            if (min(counts) < 0 or sum(counts) != 512 or
                    counts[2] != 256 * (2 - len(sizes)) or bool(counts[1]) != missed):
                raise ValueError(f"inconsistent queue counts at {delay} us")
        if late["burst"] > late["last"]:
            raise ValueError("more late bursts than late last blocks")


def verify_ack(output, source, wrong_address=False, timed=False):
    live = source != "offline"
    frames = 512 if live else 16
    replies = 0 if wrong_address else frames
    blocks = MIN_BLOCKS if live else 1954
    maxima = {"burst": {}, "last": {}}
    if timed and record(output, "load", "handoff") != dict(compared=str(replies)):
        raise ValueError("incomplete ACK handoff comparison")
    if live and verify(output, f"{source}-rx") != blocks:
        raise ValueError("unexpected receive block count")
    name = source if live else "--self-test"
    if record(output, "load", f"source={name}") != dict(
            profile="8", rate="250000", block="256", target_db="12",
            short_samples="1826", long_samples="21716"):
        raise ValueError("unexpected DATA schedule")
    if record(output, "load", "ack") != dict(bytes="13", samples="646", blocks="3"):
        raise ValueError("unexpected ACK shape")
    station = (f"msdu sent 0 acked 0 received {replies} dropped 0; "
               f"mpdu tx {replies} retry 0 fail 0 rx {frames} bad 0; tun in 0 out 0")
    if (" error: " in output or station not in output or
            "radio: 250000 S/s, 256 samples per block (1.02 ms), virtual " not in output or
            "net: no TUN interface" not in output):
        raise ValueError("unexpected virtual station settings or counters")
    power = record(output, "load", "power")
    if not all(math.isfinite(float(power[k])) for k in
               ("calibration_dbfs", "background_dbfs", "burst_to_background_db")):
        raise ValueError("invalid power measurement")
    summary = record(output, "load", "summary")
    for key, count in (("blocks", blocks), ("expected", frames), ("matched", replies),
                       ("invalid", 0), ("crc_ok", replies), ("crc_fail", 0),
                       ("header_errors", 0), ("gaps", 0)):
        if int(summary[key]) != count:
            raise ValueError(f"unexpected {key} count")
    if not 0 <= int(summary["over_1024us"]) <= blocks:
        raise ValueError("invalid slow block count")
    for size in (96, 1500):
        counts = record(output, "load", f"frames bytes={size}")
        if counts != dict(expected=str(frames // 2), offset_0_ok=str(replies // 4),
                          offset_500_ok=str(replies // 4)):
            raise ValueError(f"unexpected ACK counts for {size} bytes")
        if wrong_address:
            continue

        def times(metric):
            row = record(output, "load", f"{metric} bytes={size}")
            values = [int(row[k]) for k in ("min", "p50", "p99", "max")]
            if int(row["samples"]) != frames // 2 or values != sorted(values):
                raise ValueError(f"invalid {metric} for {size} bytes")
            return values

        if times("virtual_ack_gap_us")[0] < 0:
            raise ValueError("virtual ACK preceded DATA end")
        if live:
            first = times("end_to_first_ack_block_us")
            last = times("end_to_last_ack_block_us")
            if any(a > b for a, b in zip(first, last)):
                raise ValueError("last ACK block arrived before first")
            if timed:
                submit = times("end_to_submit_us")
                to_first = times("submit_to_first_us")
                to_last = times("submit_to_last_us")
                if (to_first[0] < 0 or any(a > b for a, b in zip(submit, first)) or
                        any(a > b for a, b in zip(to_first, to_last))):
                    raise ValueError("invalid ACK handoff timing")
                maxima["burst"][size] = submit[-1]
                maxima["last"][size] = last[-1]
    if timed and live and not wrong_address:
        verify_schedules(output, maxima)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bench", type=Path, help="path to fart-rx-load")
    parser.add_argument("station", type=Path, help="path to fartd")
    parser.add_argument("source", choices=("offline", "bladerf", "b210"))
    parser.add_argument("--serial", help="full serial of the selected board")
    parser.add_argument("--timed", action="store_true",
                        help="use fart-ack-station and simulate a timed queue on live RX")
    args = parser.parse_args()
    live = args.source != "offline"
    if args.serial and not live:
        parser.error("--serial requires a radio")
    scheduler = os.sched_getscheduler(0)
    if live and scheduler != os.SCHED_OTHER:
        parser.error("use normal scheduling for this test")
    bench = args.bench.resolve(strict=True)
    station = args.station.resolve(strict=True)
    print(f"start={datetime.datetime.now().astimezone().isoformat()} "
          f"scheduler={scheduler} nice={os.getpriority(os.PRIO_PROCESS, 0)} "
          f"cpus={sorted(os.sched_getaffinity(0))}")
    print(f"source={args.source} serial={'explicit' if args.serial else 'auto'} "
          "station=virtual hardware_tx=off")
    if args.timed:
        print("capture=complete_burst queue=simulated")
    runs = 3 if live else 1
    for i in range(1, runs + 1):
        print(f"run={i}/{runs}", flush=True)
        try:
            rc, output = trial(bench, station, args.source, args.serial, timed=args.timed)
            if rc:
                raise ValueError(f"bench exited with status {rc}")
            verify_ack(output, args.source, timed=args.timed)
            if not live:
                print("Negative control, address 3, expect bench_exit=1 and zero ACKs")
                rc, output = trial(bench, station, args.source, address=3, timed=args.timed)
                if rc != 1:
                    raise ValueError("wrong-address control did not reject the run")
                verify_ack(output, args.source, wrong_address=True, timed=args.timed)
        except (OSError, KeyError, ValueError, subprocess.TimeoutExpired) as exc:
            raise SystemExit(f"FAIL run {i} — {exc}") from exc
        print(f"PASS run={i} verified_acks={512 if live else 16}", flush=True)
    print("PASS three consecutive runs with 1536 virtual ACKs" if live else
          "PASS offline ACK and wrong-address checks")


if __name__ == "__main__":
    main()
