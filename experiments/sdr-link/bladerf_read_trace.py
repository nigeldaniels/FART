# SPDX-License-Identifier: GPL-3.0-or-later
"""Show the first 14 RX responses and the count of each return value."""
from collections import Counter

import numpy as np
import SoapySDR as sdr


def main():
    device = sdr.Device({"driver": "bladerf"})
    rx = sdr.SOAPY_SDR_RX
    device.setSampleRate(rx, 0, 1_000_000)
    stream = device.setupStream(rx, sdr.SOAPY_SDR_CF32, [0], {"buflen": "4096"})
    data = np.empty(1024, np.complex64)
    counts = Counter()
    try:
        status = device.activateStream(stream)
        if status:
            raise RuntimeError(sdr.errToStr(status))
        try:
            print("read return flags timestamp_ns")
            for i in range(2050):
                result = device.readStream(stream, [data], len(data), timeoutUs=1_000_000)
                counts[result.ret] += 1
                if i < 14:
                    print(i, result.ret, result.flags, result.timeNs)
                if result.ret <= 0 and result.ret != sdr.SOAPY_SDR_OVERFLOW:
                    raise RuntimeError(sdr.errToStr(result.ret))
        finally:
            device.deactivateStream(stream)
    finally:
        device.closeStream(stream)
    print("return histogram", dict(counts))
    if any(n <= 0 for n in counts):
        raise SystemExit("The driver reported a streaming error")


if __name__ == "__main__":
    main()
