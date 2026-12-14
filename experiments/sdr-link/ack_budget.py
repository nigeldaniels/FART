#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Estimate fixed ACK start windows for the saved rx_load.c schedule, offline."""
import argparse
from pathlib import Path

from qualify_ack import verify_ack
from qualify_rx import record


# rx_load.c spaces DATA starts by SECOND and PERIOD - SECOND samples.
# Only the timed logs also report the spacing, checked by verify_ack.
SPACING = {96: 5000, 1500: 30973 - 5000}
SAMPLE_US = 4  # verify_ack requires 250 kS/s


def measured_windows(text, source, lead_us, *, timed=False, guard_us=0):
    """Inclusive ACK start bounds after DATA, using the copy or the last block."""
    if lead_us < 0 or guard_us < 0:
        raise ValueError("lead and return guard must be nonnegative")
    header, *runs = text.strip().split("\nrun=")
    if (len(runs) != 3 or f"source={source} " not in header or
            "station=virtual hardware_tx=off" not in header or
            not runs[-1].endswith("PASS three consecutive runs with 1536 virtual ACKs")):
        raise ValueError(f"expected a full {source} qualification")
    if timed and "capture=complete_burst queue=simulated" not in header.splitlines():
        raise ValueError(f"expected a timed {source} capture")
    metric = "end_to_submit_us" if timed else "end_to_last_ack_block_us"
    latest_ready = dict.fromkeys(SPACING, 0)
    for i, run in enumerate(runs, 1):
        lines = run.splitlines()
        if (not lines or lines[0] != f"{i}/3" or
                f"PASS run={i} verified_acks=512" not in lines or
                not any(line.startswith("bench_exit=0 daemon_exit=0 ") for line in lines)):
            raise ValueError(f"missing successful run {i}")
        # Check the recorded 1 ms sweep before modeling a different lead.
        verify_ack(run, source, timed=timed)
        for size in SPACING:
            row = record(run, "load", f"{metric} bytes={size}")
            latest_ready[size] = max(latest_ready[size], int(row["max"]))

    # All runs have identical shapes checked above. Reserve the padded ACK.
    data = record(runs[0], "load", f"source={source}")
    ack = record(runs[0], "load", "ack")
    padded = int(ack["blocks"]) * int(data["block"])
    windows = {}
    for size, field in ((96, "short_samples"), (1500, "long_samples")):
        # Round both ends inward. The guard may end exactly at the next DATA.
        ready = latest_ready[size] + lead_us
        first = (ready + SAMPLE_US - 1) // SAMPLE_US * SAMPLE_US
        available = (SPACING[size] - int(data[field]) - padded) * SAMPLE_US
        last = (available - guard_us) // SAMPLE_US * SAMPLE_US
        windows[size] = first, last
    return windows


def common(windows):
    """Intersect inclusive windows. A reversed pair means no shared start."""
    return max(first for first, _ in windows), min(last for _, last in windows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timed", action="store_true",
                        help="use the complete ACK copy from the timed captures")
    parser.add_argument("--lead-us", type=int,
                        help="time needed before ACK start in us (1000 with --timed, else 0)")
    parser.add_argument("--guard-us", type=int, default=0,
                        help="time to return to receive after the padded ACK in us (default 0)")
    for source in ("b210", "bladerf"):
        parser.add_argument(f"--{source}", type=Path,
                            help="three-run log with the same DATA spacing")
    args = parser.parse_args()
    if args.lead_us is None:
        args.lead_us = 1000 if args.timed else 0
    suffix = "timed-ack-results.txt" if args.timed else "ack-results.txt"
    boards = {}
    try:
        for name, path in (("b210", args.b210), ("bladerf", args.bladerf)):
            path = path or Path(__file__).with_name(f"{name}-{suffix}")
            boards[name] = measured_windows(path.read_text(), name, args.lead_us,
                                            timed=args.timed, guard_us=args.guard_us)
    except (OSError, KeyError, ValueError) as exc:
        parser.error(str(exc))

    method = "complete ACK copy" if args.timed else "last block"
    print(f"offline model, {method}, assumed lead {args.lead_us} us, "
          f"padded ACK, return guard {args.guard_us} us")
    print("receiver  DATA_bytes  earliest_us  latest_us  fits")
    for name, windows in boards.items():
        for size, (first, last) in windows.items():
            print(f"{name:<9} {size:>10} {first:>12} {last:>10}  {first <= last}")
    for size in SPACING:
        first, last = common([board[size] for board in boards.values()])
        print(f"both      {size:>10} {first:>12} {last:>10}  {first <= last}")
    first, last = common([w for board in boards.values() for w in board.values()])
    print(f"common delay after DATA end in us, earliest={first} latest={last} "
          f"fits={first <= last}")


if __name__ == "__main__":
    main()
