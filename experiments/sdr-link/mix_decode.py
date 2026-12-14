# SPDX-License-Identifier: GPL-3.0-or-later
"""Decode profile-1 bursts added digitally to a recorded receiver background."""
import argparse
from pathlib import Path
import re
import subprocess

import numpy as np


def decode(decoder, samples):
    result = subprocess.run([decoder, "-p", "1", "-r", "250000", "/dev/stdin"],
                            input=samples.astype("<c8", copy=False).tobytes(),
                            stdout=subprocess.PIPE, check=True)
    summary = re.search(rb"(\d+) preambles, (\d+) header errors, (\d+) frames ok, (\d+) bad CRC",
                        result.stdout)
    if not summary:
        raise RuntimeError(result.stdout[-400:])
    return tuple(map(int, summary.groups()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("reference", type=Path, help="250 kS/s CF32")
    parser.add_argument("background", type=Path, help="raw CF32 from one radio")
    parser.add_argument("--background-rate", type=int, choices=(250000, 1000000), default=250000)
    args = parser.parse_args()
    if any(path.stat().st_size % 8 for path in (args.reference, args.background)):
        parser.error("Both files must contain whole CF32 samples")
    ref = np.fromfile(args.reference, dtype="<c8")
    factor = args.background_rate // 250000
    background = np.fromfile(args.background, dtype="<c8", count=ref.size * factor)
    if not ref.size or background.size != ref.size * factor:
        parser.error("The reference must be nonempty and the background at least as long")
    if factor != 1:
        from scipy.signal import resample_poly
        background = resample_poly(background, 1, factor)
    powers = np.abs(ref.astype(np.complex128)) ** 2
    background_power = np.mean(np.abs(background.astype(np.complex128)) ** 2)
    if not np.all(np.isfinite(powers)) or not powers.max() > 0:
        parser.error("Reference power must be finite and nonzero")
    if not np.isfinite(background_power) or background_power <= 0:
        parser.error("Background power must be finite and nonzero")
    burst_power = np.median(powers[powers > 0.25 * powers.max()])
    decoder = args.build / "tools/iqdecode/fart-iq-decode"
    print("case offset_hz burst_to_background_dB preambles header_errors frames_ok bad_crc")
    clean = decode(decoder, ref)
    print("reference - -", *clean)
    if clean[2] == 0 or clean[3]:
        raise SystemExit("Reference failed decoder control")
    print("background - -", *decode(decoder, background))
    print(f"# mean background power at 250 kS/s = {10*np.log10(background_power):.2f} dBFS")
    for offset in (0, 500):
        phase = np.arange(ref.size) * (2 * np.pi * offset / 250000)
        shifted = ref * np.exp(1j * phase).astype(np.complex64)
        for db in (-9, -6, -3, 0, 6, 12):
            gain = np.sqrt(background_power / burst_power * 10 ** (db / 10))
            print("mix", offset, db, *decode(decoder, background + gain * shifted), flush=True)


if __name__ == "__main__":
    main()
