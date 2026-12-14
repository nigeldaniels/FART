#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify three receive-only runs with known profile 8 frames."""
import argparse
import datetime
import math
import os
import tempfile
from pathlib import Path

from qualify_rx import MIN_BLOCKS, record, run, verify


def verify_load(output, source):
    backend = f"{source}-rx"
    if verify(output, backend) != MIN_BLOCKS:
        raise ValueError("unexpected block count")
    config = record(output, "load", f"source={source}")
    if config != dict(profile="8", rate="250000", block="256", target_db="12",
                      short_samples="1826", long_samples="21716"):
        raise ValueError("unexpected modem settings or waveform lengths")

    power = record(output, "load", "power")
    if not all(math.isfinite(float(power[k])) for k in
               ("calibration_dbfs", "background_dbfs", "burst_to_background_db")):
        raise ValueError("invalid power measurement")

    stats = record(output, "load", "summary")
    for key, count in (("blocks", MIN_BLOCKS), ("expected", 512), ("matched", 512),
                       ("invalid", 0), ("crc_ok", 512), ("crc_fail", 0), ("gaps", 0)):
        if int(stats[key]) != count:
            raise ValueError(f"unexpected {key} count")
    # A detector candidate can fail its header even with all payloads accounted for.
    if int(stats["header_errors"]) < 0 or not 0 <= int(stats["over_1024us"]) <= MIN_BLOCKS:
        raise ValueError("invalid header or slow block counts")
    for size in (96, 1500):
        frames = record(output, "load", f"frames bytes={size}")
        if frames != dict(expected="256", offset_0_ok="128", offset_500_ok="128"):
            raise ValueError(f"missing {size}-byte frames")
        for metric in ("final_block_to_callback_us", "burst_end_to_callback_us"):
            row = record(output, "load", f"{metric} bytes={size}")
            values = [int(row[k]) for k in ("min", "p50", "p99", "max")]
            # Only the clock projection can be negative.
            if (int(row["samples"]) != 256 or values != sorted(values) or
                    (metric == "final_block_to_callback_us" and values[0] < 0)):
                raise ValueError(f"invalid {metric} for {size} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path, help="path to fart-rx-load")
    parser.add_argument("source", choices=("b210", "bladerf"))
    parser.add_argument("--serial", help="exact board serial for the selected driver")
    args = parser.parse_args()
    cmd = [str(args.executable.resolve(strict=True)), args.source]
    if args.serial:
        cmd.append(args.serial)
    scheduler = os.sched_getscheduler(0)
    if scheduler != os.SCHED_OTHER:
        parser.error("use normal scheduling for this test")
    print(f"start={datetime.datetime.now().astimezone().isoformat()} "
          f"scheduler={scheduler} nice={os.getpriority(os.PRIO_PROCESS, 0)} "
          f"cpus={sorted(os.sched_getaffinity(0))}")
    print(f"radio={args.source} serial={'explicit' if args.serial else 'auto'}")
    with tempfile.TemporaryDirectory() as directory:
        for i in range(1, 4):
            print(f"run={i}/3", flush=True)
            output = run(cmd, directory)
            try:
                verify_load(output, args.source)
            except (KeyError, ValueError) as exc:
                raise SystemExit(f"FAIL run {i} — {exc}") from exc
            print(f"PASS run={i} frames=512", flush=True)
    print("PASS three consecutive RX runs with 1536 verified payloads")


if __name__ == "__main__":
    main()
