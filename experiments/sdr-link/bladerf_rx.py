# SPDX-License-Identifier: GPL-3.0-or-later
"""Check sample continuity on the bladeRF's first receive channel."""
import argparse
import time
from pathlib import Path

import numpy as np
import SoapySDR as sdr


def configure_device(serial=None):
    address = {"driver": "bladerf"}
    if serial:
        address["serial"] = serial
    device = sdr.Device(address)
    rx = sdr.SOAPY_SDR_RX
    rate = 1_000_000
    device.setSampleRate(rx, 0, rate)
    device.setFrequency(rx, 0, 438_100_000)
    device.setGainMode(rx, 0, False)
    device.setGain(rx, 0, 20)
    if device.getSampleRate(rx, 0) != rate:
        raise RuntimeError("RX rate readback differs from 1 MS/s")
    return device


def read_blocks(device, buflen=4096, total=None, *, buffers=32):
    """Yield borrowed 1024-sample blocks, or a shorter final block for finite runs."""
    samples = np.empty(1024, np.complex64)
    stream = device.setupStream(sdr.SOAPY_SDR_RX, sdr.SOAPY_SDR_CF32, [0],
                                {"buflen": str(buflen), "buffers": str(buffers)})
    seen = gaps = missing = reads = filled = 0
    max_gap_ns = 0
    expected_ns = None
    try:
        print(f"device={device.getHardwareKey()} rate=1000000 buflen={buflen} "
              f"mtu_samples={device.getStreamMTU(stream)}", flush=True)
        status = device.activateStream(stream)
        if status != 0:
            raise RuntimeError(sdr.errToStr(status))
        try:
            start = time.monotonic()
            while total is None or seen < total:
                size = len(samples) - filled
                if total is not None:
                    size = min(size, total - seen)
                result = device.readStream(stream, [samples[filled:]], size, timeoutUs=2_000_000)
                n = result.ret
                if n <= 0:
                    raise RuntimeError(f"readStream returned {n} at sample {seen}: {sdr.errToStr(n)}")
                if result.flags & sdr.SOAPY_SDR_HAS_TIME:
                    if expected_ns is not None and result.timeNs != expected_ns:
                        gaps += 1
                        max_gap_ns = max(max_gap_ns, abs(result.timeNs - expected_ns))
                    expected_ns = result.timeNs + n * 1000
                else:
                    missing += 1
                    expected_ns = None
                # A live modem cannot use a block spanning a missing sample.
                if total is None and (gaps or missing):
                    raise RuntimeError(f"RX discontinuity at {seen}, max_gap_ns={max_gap_ns}")
                seen += n
                filled += n
                reads += 1
                if filled == len(samples) or seen == total:
                    yield samples[:filled]
                    filled = 0
            elapsed = time.monotonic() - start
        finally:
            device.deactivateStream(stream)
    finally:
        device.closeStream(stream)
    print(f"samples={seen} reads={reads} elapsed_s={elapsed:.3f} "
          f"timestamp_gaps={gaps} max_gap_ns={max_gap_ns} missing_timestamps={missing}")
    if gaps or missing:
        raise SystemExit("RX sample continuity check failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial")
    parser.add_argument("--seconds", type=int, default=10)
    parser.add_argument("--buflen", type=int, choices=(1024, 2048, 4096), default=4096)
    parser.add_argument("--output", type=Path, help="new file for raw CF32 at 1 MS/s")
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")

    device = configure_device(args.serial)
    total = args.seconds * 1_000_000
    capture = np.empty(total, np.complex64) if args.output else None
    seen = 0
    for block in read_blocks(device, args.buflen, total):
        if capture is not None:
            capture[seen:seen + len(block)] = block
        seen += len(block)
    if capture is not None:
        with args.output.open("xb") as output:
            capture.astype("<c8", copy=False).tofile(output)


if __name__ == "__main__":
    main()
