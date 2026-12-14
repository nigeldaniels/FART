# SPDX-License-Identifier: GPL-3.0-or-later
"""Capture and decode a known profile-1 signal from two virtual FART stations."""
import argparse
from contextlib import ExitStack
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time


def stop(process):
    if process.poll() is None:
        process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("output", type=Path, help="new 250 kS/s CF32 file")
    args = parser.parse_args()
    build = args.build.resolve()
    with tempfile.TemporaryDirectory(prefix="fart-reference-") as tmp:
        capture = Path(tmp) / "reference.cf32"
        with ExitStack() as stack:
            def start(executable, arguments):
                process = subprocess.Popen([build / executable, *arguments], cwd=tmp)
                stack.callback(stop, process)
                return process

            medium = start("tools/channeld/fart-channeld", [
                "-s", "medium.sock", "-C", "none", "-r", "250000", "-b", "512",
                "-m", "freerun", "-w", "2", "-n", "-75", "-S", "1",
                "-t", str(capture), "-T", "B", "-q",
            ])
            for _ in range(100):
                if (Path(tmp) / "medium.sock").is_socket():
                    break
                if medium.poll() is not None:
                    raise RuntimeError("Virtual medium exited during startup")
                time.sleep(0.05)
            else:
                raise RuntimeError("Timed out waiting for medium.sock")
            stations = []
            for address, name in enumerate(("A", "B"), 1):
                options = ["-s", "medium.sock", "-n", name, "-a", str(address),
                           "-g", "N0CALL", "--no-tun", "-p", "1", "-S", str(address),
                           "-o", "auth.mode=off", "-o", "auth.sign=no", "-x", "5", "-q"]
                if name == "A":
                    options += ["-T", "2,5,64"]
                stations.append(start("src/daemon/fartd", options))
                if name == "A":
                    time.sleep(0.1)
            for station in stations:
                if station.wait(timeout=45):
                    raise RuntimeError("Virtual station failed")
        report = subprocess.check_output([build / "tools/iqdecode/fart-iq-decode",
                                          "-p", "1", "-r", "250000", capture], text=True)
        summary = re.search(r"^.*preambles,.*? (\d+) frames ok, (\d+) bad CRC.*$", report, re.M)
        if not summary or not int(summary[1]) or int(summary[2]):
            raise RuntimeError(f"Reference failed decoder control: {report[-400:]}")
        with capture.open("rb") as source, args.output.open("xb") as output:
            shutil.copyfileobj(source, output)
        print(summary[0])
        print(f"Saved {capture.stat().st_size // 8} complex samples to {args.output}")


if __name__ == "__main__":
    main()
