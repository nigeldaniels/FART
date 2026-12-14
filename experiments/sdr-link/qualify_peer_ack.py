#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check ACK deadlines and retries with two fartd processes on a virtual channel."""
import argparse
from contextlib import ExitStack
from dataclasses import dataclass
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

import numpy as np


# Profile 8 at the modem interface. Sizes include the 13-byte MAC header.
RATE = 250_000
BLOCK = 256
SAMPLE_US = 1_000_000 // RATE
DATA_SAMPLES = {96: 1826, 1500: 21716}
ACK_SAMPLES = 646
SIFS_US = 12_000
GAP_US = {96: 8000, 1500: 12000}
SECONDS = 2
BLOCKS = (RATE * SECONDS + BLOCK - 1) // BLOCK
NAMES = ("A", "B")
RETRIES = 2
HEADER = struct.Struct("<4sHHIIQ")
HELLO, WELCOME, RX, TX, BYE = range(1, 6)


@dataclass(frozen=True)
class Case:
    name: str
    latency: int = 0
    sifs: int = 0
    delay: bool = False
    losses: int = 0


CASES = (
    Case("baseline"),
    Case("late", delay=True),
    Case("budget", latency=12000, delay=True),
    Case("budget-one", latency=12000, delay=True, losses=1),
    Case("budget-all", latency=12000, delay=True, losses=RETRIES + 1),
    Case("sifs", sifs=SIFS_US),
    Case("sifs-one", sifs=SIFS_US, losses=1),
    Case("sifs-all", sifs=SIFS_US, losses=RETRIES + 1),
)


def header(kind, flags=0, count=0, index=0):
    return HEADER.pack(b"FART", 1, kind, flags, count, index)


def receive(peer, index):
    msg = peer.recv(HEADER.size + BLOCK * 8 + 1)
    if msg == header(TX, index=index):
        return None
    if len(msg) != HEADER.size + BLOCK * 8 or not msg.startswith(header(TX, 1, BLOCK, index)):
        raise ValueError(f"invalid TX at sample {index}")
    iq = np.frombuffer(msg, dtype="<c8", offset=HEADER.size)
    if not np.isfinite(iq).all():
        raise ValueError("non-finite TX")
    return iq


def query(control, section):
    control.sendall(section.encode())
    lines = control.recv(65536).decode().splitlines()
    if lines[:1] != ["ok"]:
        raise ValueError(f"unexpected {section} reply {lines[:2]}")
    return dict(line.split("=", 1) for line in lines[1:])


def stop(proc):
    if proc.poll() is None:
        proc.kill()
        proc.wait()


def start(stack, program, tmp, listener, log, node, sender, size, case):
    name = NAMES[node]
    cmd = [program, "-o", "radio.backend=virtual", "-s", "m.sock", "-n", name,
           "-a", str(node + 1), "-N", "0x4d17", "-p", "8", "-S", str(node + 1),
           "-C", name + ".sock", "--no-tun", "-o", "net.ipv6=off",
           "-o", "auth.mode=off", "-o", "auth.sign=no", "-o", "mac.hello=no",
           "-o", "mac.agg_max_frames=1", "-o", f"mac.retry_limit={RETRIES}",
           "-o", f"mac.phy_rx_latency_us={case.latency}", "-o", f"mac.sifs_us={case.sifs}",
           "-x", str(SECONDS)]
    if node == sender:
        cmd.extend(["-T", f"{2 - sender},1,{size - 13},1"])
    proc = subprocess.Popen(cmd, cwd=tmp, stdout=log, stderr=subprocess.STDOUT)
    stack.callback(stop, proc)
    peer = stack.enter_context(listener.accept()[0])
    peer.settimeout(4)
    hello = header(HELLO) + name.encode().ljust(32, b"\0")
    if peer.recv(len(hello) + 1) != hello:
        raise ValueError(f"bad greeting from {name}")
    peer.sendall(header(WELCOME) + struct.pack("<IIIIQ", node, RATE, BLOCK, 0, 0))
    return proc, peer


def connect(stack, tmp, name):
    ctl = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
    ctl.settimeout(4)
    ctl.connect(str(tmp / (name + ".sock")))
    return ctl


def check(values, section, **expected):
    for key, want in expected.items():
        field = f"{section}.{key}"
        if values.get(field) != str(want):
            raise ValueError(f"{field} expected {want}, got {values.get(field)}")


def round_block(sample):
    return (sample + BLOCK - 1) // BLOCK * BLOCK


class Channel:
    """Index 0 sends DATA only. Index 1 sends the ACKs made by the second MAC."""

    def __init__(self, sender, size, case):
        self.case = case
        self.size = size
        self.lengths = (DATA_SAMPLES[size], ACK_SAMPLES)
        self.active = [False, False]
        self.starts = [[], []]
        self.arrivals = []
        # -75 dBFS complex noise. Each station keeps its noise stream on reversal.
        rng = np.random.default_rng(1)
        noise = rng.standard_normal((2, 2 * BLOCKS * BLOCK), dtype=np.float32)
        self.incoming = noise.view(np.complex64) * np.float32(10 ** (-75 / 20) / np.sqrt(2))
        if sender:
            self.incoming = self.incoming[::-1]

    def send_rx(self, peers, index):
        for i, peer in enumerate(peers):
            if self.active[i]:
                peer.sendall(header(RX, 2, 0, index))
            else:
                samples = self.incoming[i, index:index + BLOCK]
                peer.sendall(header(RX, 0, BLOCK, index) + samples.tobytes())

    def mix(self, i, now, iq):
        # TX(k) first appears in RX(k+1). Delay only the return path, preserving
        # the sub-block position relative to the exclusive end of the DATA.
        starts = self.starts[i]
        if iq is None:
            if self.active[i] and now - starts[-1] < self.lengths[i]:
                raise ValueError(f"truncated burst at {now}")
            self.active[i] = False
            return
        if not self.active[i]:
            starts.append(now)
            self.active[i] = True
            if i == 1:
                if len(self.starts[0]) != len(starts):
                    raise ValueError("unpaired response")
                end = self.starts[0][-1] + self.lengths[0]
                arrival = end + GAP_US[self.size] // SAMPLE_US if self.case.delay else now
                if not end <= now <= arrival:
                    raise ValueError(f"impossible ACK timing at {now}")
                self.arrivals.append(arrival)
        offset = now - starts[-1]
        valid = self.lengths[i] - offset
        if valid <= 0 or not np.any(iq[:valid]) or np.any(iq[valid:] != 0):
            raise ValueError(f"bad burst length or padding at {now}")
        if i == 1 and len(self.arrivals) <= self.case.losses:
            return
        target = now if i == 0 else self.arrivals[-1] + offset
        if target + BLOCK > self.incoming.shape[1]:
            raise ValueError("response beyond trial")
        self.incoming[1 - i, target:target + BLOCK] += iq * 0.01  # 40 dB loss


def exchange(stack, tmp, peers, sender, channel):
    # Prime both stations for one tick so their control sockets and timing exist.
    channel.send_rx(peers, 0)
    if any(receive(peer, 0) is not None for peer in peers):
        raise ValueError("unexpected TX during startup")
    controls = [connect(stack, tmp, NAMES[i]) for i in (sender, 1 - sender)]
    timeout = int(query(controls[0], "timing")["timing.ack_timeout_us"])
    if timeout <= 0 or timeout % SAMPLE_US:
        raise ValueError("invalid ACK deadline")
    deadline = None
    checks = []
    # Stop one tick short of shutdown to sample counters with both clocks paused.
    for tick in range(1, BLOCKS - 1):
        index = tick * BLOCK
        now = index + BLOCK
        channel.send_rx(peers, index)
        for i, peer in enumerate(peers):
            iq = receive(peer, index)
            if i == 0 and iq is not None and not channel.active[0]:
                if deadline is not None and now < deadline:
                    raise ValueError("retry before timeout")
                end = now + channel.lengths[0]
                deadline = round_block(end + timeout // SAMPLE_US)
            channel.mix(i, now, iq)
        if deadline is not None and now in (deadline - BLOCK, deadline):
            checks.append(int(query(controls[0], "mac")["mac.ack_timeout"]))

    stats = []
    for ctl in controls:
        state = {}
        for key in ("status", "timing", "mac", "phy", "test"):
            state.update(query(ctl, key))
        stats.append(state)
    last = (BLOCKS - 1) * BLOCK
    channel.send_rx(peers, last)
    for peer in peers:
        if (receive(peer, last) is not None or
                peer.recv(HEADER.size + 1) != header(BYE, index=last + BLOCK)):
            raise ValueError("unexpected TX or missing BYE at shutdown")
    return timeout, checks, stats


def run(program, sender, size, case):
    with tempfile.TemporaryDirectory() as directory, tempfile.TemporaryFile("w+") as log, \
            ExitStack() as stack:
        tmp = Path(directory)
        listener = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
        listener.bind(str(tmp / "m.sock"))
        listener.listen(2)
        listener.settimeout(4)
        try:
            stations = [start(stack, program, tmp, listener, log, i, sender, size, case)
                        for i in range(2)]
            if sender:
                stations.reverse()
            processes, peers = zip(*stations)
            channel = Channel(sender, size, case)
            result = exchange(stack, tmp, peers, sender, channel)
            for proc in processes:
                if proc.wait(timeout=4):
                    raise ValueError("station failed")
            log.seek(0)
            if " error: " in log.read():
                raise ValueError("daemon reported an error")
            return verify(channel, *result)
        except Exception:
            log.seek(0)
            print(log.read()[-3000:], file=sys.stderr)
            raise


def verify(channel, timeout, checks, stats):
    case, size = channel.case, channel.size
    late = case.delay and not case.latency
    failed = int(late or case.losses > RETRIES)
    expected_timeout = 31744 if case.latency else 20480 if case.sifs else 8192
    if timeout != expected_timeout:
        raise ValueError(f"ACK timeout {timeout} us, expected {expected_timeout}")
    attempts = RETRIES + 1 if failed else case.losses + 1
    timeouts = attempts if failed else case.losses
    expected = [value for i in range(attempts) for value in (i, min(i + 1, timeouts))]
    if checks != expected:
        raise ValueError(f"timeout counts around deadlines {checks}, expected {expected}")
    if (any(channel.active) or any(len(group) != attempts for group in channel.starts)
            or len(channel.arrivals) != attempts):
        raise ValueError("incomplete or extra bursts")

    data, replies = channel.starts
    ends = [s + DATA_SAMPLES[size] for s in data]
    gaps = [(a - e) * SAMPLE_US for a, e in zip(channel.arrivals, ends)]
    if case.delay:
        if gaps != [GAP_US[size]] * attempts:
            raise ValueError("incorrect ACK delay")
    elif any(a != round_block(e + case.sifs // SAMPLE_US) for a, e in zip(replies, ends)):
        raise ValueError("unexpected native ACK start")

    # A delayed ACK can be in flight during the next DATA. Count fully
    # blanked ACKs separately. A partial collision is outside this matrix.
    blanked = 0
    for arrival, retry in zip(channel.arrivals, data[1:]):
        if retry < arrival + ACK_SAMPLES:
            if (not late or retry > arrival or
                    retry + round_block(DATA_SAMPLES[size]) < arrival + ACK_SAMPLES):
                raise ValueError("unexpected ACK overlap")
            blanked += 1
        if not late and (retry - arrival - round_block(ACK_SAMPLES)) * SAMPLE_US < 1000:
            raise ValueError("less than 1 ms to return to RX")
    heard = attempts - case.losses - blanked
    for i, state in enumerate(stats):
        check(state, "status", backend="virtual", tun="none", phy_profile=8,
              sample_rate=RATE, block_len=BLOCK, queue_len=0, tx_active=0)
        check(state, "timing", block_us=BLOCK * SAMPLE_US, ack_air_us=ACK_SAMPLES * SAMPLE_US,
              rx_latency_us=case.latency, sifs_us=case.sifs, ack_timeout_us=timeout,
              resp_gap_us=case.latency + case.sifs + BLOCK * SAMPLE_US)
        blocks = attempts * round_block(channel.lengths[i]) // BLOCK
        check(state, "phy", blocks=BLOCKS - 1, bursts_tx=attempts, blocks_tx=blocks,
              blocks_blanked=blocks, gaps=0, crc_ok=attempts if i else heard,
              crc_fail=0, header_errors=0)
        check(state, "mac", tx_mpdu=attempts, tx_bytes=attempts * (13 if i else size),
              airtime_tx_samples=attempts * channel.lengths[i], tx_error=0,
              rx_bad=0, resp_late=0, rx_malformed=0)
    tx, rx = stats
    check(tx, "mac", msdu_queued=1, tx_data=attempts, tx_retry=attempts - 1,
          tx_fail=failed, msdu_dropped=failed, msdu_delivered=1 - failed, tx_ack=1 - failed,
          ack_timeout=timeouts, rx_ack=heard, rx_ack_unexpected=heard if late else 0)
    check(rx, "mac", rx_data=attempts, rx_dup=attempts - 1, msdu_received=1,
          msdu_bytes_received=size - 13)
    check(tx, "test", tx=1, tx_bytes=size - 13, tx_refused=0)
    check(rx, "test", rx=1, rx_bytes=size - 13, rx_lost=0, rx_corrupt=0)
    return (f"gap_us={gaps[0]} timeout_us={timeout} lost={case.losses} blanked={blanked} "
            f"unexpected={tx['mac.rx_ack_unexpected']} timeouts={tx['mac.ack_timeout']} "
            f"retries={tx['mac.tx_retry']} acked={tx['mac.tx_ack']} failed={tx['mac.tx_fail']} "
            f"duplicates={rx['mac.rx_dup']} delivered={rx['test.rx']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fartd", type=Path)
    args = parser.parse_args()
    program = args.fartd.resolve(strict=True)
    print(f"backend=virtual hardware_tx=off profile=8 rate={RATE} block={BLOCK} "
          f"retry_limit={RETRIES} noise_seed=1")
    count = 0
    for sender in range(2):
        for size in DATA_SAMPLES:
            for case in CASES:
                label = f"{NAMES[sender]}->{NAMES[1 - sender]} bytes={size} case={case.name}"
                try:
                    result = run(program, sender, size, case)
                except (OSError, ValueError, KeyError, subprocess.TimeoutExpired) as exc:
                    raise SystemExit(f"FAIL {label} {exc}") from exc
                print(f"PASS {label} {result}", flush=True)
                count += 1
    print(f"PASS {count} virtual peer trials")


if __name__ == "__main__":
    main()
