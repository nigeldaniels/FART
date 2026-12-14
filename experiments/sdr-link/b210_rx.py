# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure B210 RX timestamp continuity and USB delivery latency."""
import argparse
import math
import time
from pathlib import Path

import numpy as np
import uhd


def clock_pair(device):
    """Estimate corresponding host/device times using the lowest-latency query."""
    probes = []
    for _ in range(24):
        start = time.monotonic_ns() * 1e-9
        radio = device.get_time_now().get_real_secs()
        end = time.monotonic_ns() * 1e-9
        probes.append((end - start, (start + end) / 2, radio))
    return min(probes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial")
    parser.add_argument("--rate", type=int, choices=(62500, 250000), default=250000)
    parser.add_argument("--seconds", type=int, default=10)
    parser.add_argument("--frame-size", type=int, help="UHD recv_frame_size in bytes")
    parser.add_argument("--gain", type=float, default=25)
    parser.add_argument("--output", type=Path, help="new raw CF32 capture file")
    args = parser.parse_args()
    if args.seconds <= 0 or (args.frame_size is not None and args.frame_size <= 0):
        parser.error("duration and frame size must be positive")
    address = "type=b200,master_clock_rate=32000000"
    if args.serial:
        address += f",serial={args.serial}"
    if args.frame_size:
        address += f",recv_frame_size={args.frame_size}"
    device = uhd.usrp.MultiUSRP(address)
    device.set_rx_rate(args.rate, 0)
    device.set_rx_antenna("RX2", 0)
    device.set_rx_freq(uhd.types.TuneRequest(438_100_000), 0)
    device.set_rx_gain(args.gain, 0)
    master = int(device.get_master_clock_rate())
    if device.get_rx_rate(0) != args.rate or master % args.rate:
        raise RuntimeError("Requested RX sample clock could not be set")
    settings = uhd.usrp.StreamArgs("fc32", "sc16")
    settings.channels = [0]
    stream = device.get_rx_stream(settings)
    print(f"rate={args.rate} master_clock={master} max_packet_samples={stream.get_max_num_samps()}")

    block = 64 if args.rate == 62500 else 256
    total = args.rate * args.seconds
    buffers = math.ceil(total / block)
    host_times = np.empty(buffers)
    end_times = np.empty(buffers)
    data = np.empty((1, block), np.complex64)
    capture = np.empty(total, np.complex64) if args.output else None
    metadata = uhd.types.RXMetadata()
    before = clock_pair(device)
    command = uhd.types.StreamCMD(uhd.types.StreamMode.num_done)
    command.num_samps = total
    command.stream_now = False
    future = device.get_time_now().get_real_secs() + 0.25
    command.time_spec = uhd.types.TimeSpec(math.ceil(future * 1000) / 1000)
    stream.issue_stream_cmd(command)
    expected = None
    gaps = sequence_errors = seen = 0
    for i in range(buffers):
        n = min(block, total - seen)
        got = stream.recv(data[:, :n], metadata, 2.0)
        host_times[i] = time.monotonic_ns() * 1e-9
        if (metadata.error_code != uhd.types.RXMetadataErrorCode.none or
                got != n or not metadata.has_time_spec):
            raise RuntimeError(f"Received {got}/{n} at {seen}: {metadata.to_pp_string()}")
        tick = metadata.time_spec.to_ticks(master)
        if expected is not None and tick != expected:
            gaps += 1
        sequence_errors += int(metadata.out_of_sequence)
        expected = tick + n * (master // args.rate)
        end_times[i] = metadata.time_spec.get_real_secs() + (n - 1) / args.rate
        if capture is not None:
            capture[seen:seen + n] = data[0, :n]
        seen += n
    after = clock_pair(device)
    scale = (after[1] - before[1]) / (after[2] - before[2])
    mapped = before[1] + (end_times - before[2]) * scale
    latency = np.percentile((host_times - mapped) * 1000, [50, 95, 99, 100])
    print(f"samples={seen} timestamp_gaps={gaps} sequence_errors={sequence_errors}")
    print("last_sample_to_return_ms_p50_p95_p99_max", np.round(latency, 3))
    print(f"clock_probe_half_rtt_us={max(before[0], after[0]) * 500000:.1f}")
    if gaps or sequence_errors:
        raise SystemExit("RX sample continuity check failed")
    if capture is not None:
        with args.output.open("xb") as output:
            capture.astype("<c8", copy=False).tofile(output)


if __name__ == "__main__":
    main()
