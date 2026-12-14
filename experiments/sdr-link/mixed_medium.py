# SPDX-License-Identifier: GPL-3.0-or-later
"""Two-station, half-duplex I/Q channel for the mixed-rate ping experiment."""
import argparse
from contextlib import closing, ExitStack
import socket
import struct
import time

import numpy as np
from scipy.signal import firwin, lfilter


# include/fart/chan_proto.h. A single clock tick is 1.024 ms at both endpoints.
HEADER = struct.Struct("<4sHHIIQ")
WELCOME = struct.Struct("<IIIIQ")
HELLO, WELCOME_TYPE, RX_BLOCK, TX_BLOCK, BYE = range(1, 6)
TX_ACTIVE = 1
RX_BLANKED = 2
SAMPLES = {b"A": 256, b"B": 1024}
RATE = {b"A": 250_000, b"B": 1_000_000}
BLOCK_NS = 1_024_000


def receive(peer, expected_type):
    message = peer.recv(HEADER.size + 1024 * 8 + 1)
    if not message:
        raise EOFError
    magic, version, kind, flags, count, index = HEADER.unpack_from(message)
    if magic != b"FART" or version != 1:
        raise ValueError("Unexpected channel protocol")
    if kind == BYE:
        raise EOFError
    if kind != expected_type:
        raise ValueError(f"Expected message {expected_type}, got {kind}")
    return flags, count, index, message[HEADER.size:]


def join(listener, stack):
    peers = {}
    for station_id in range(2):
        peer, _ = listener.accept()
        stack.enter_context(peer)
        peer.settimeout(5)
        flags, count, index, name = receive(peer, HELLO)
        if flags or count or index or len(name) != 32:
            raise ValueError("Invalid station greeting")
        name = name.rstrip(b"\0")
        if name not in SAMPLES or name in peers:
            raise ValueError(f"Unexpected station {name!r}")
        peers[name] = peer
        header = HEADER.pack(b"FART", 1, WELCOME_TYPE, 0, 0, 0)
        peer.sendall(header + WELCOME.pack(station_id, RATE[name], SAMPLES[name], 0, 0))
    return peers


def exchange(peers, live_rx):
    # Preserve FIR history across block boundaries in each direction. The
    # interpolation gain of four compensates for inserting three zeros.
    taps = firwin(81, 0.25, window=("kaiser", 7.0)).astype(np.float32)
    up_state = np.zeros(len(taps) - 1, np.complex64)
    down_state = np.zeros_like(up_state)
    expanded = np.zeros(1024, np.complex64)
    silence = np.zeros_like(expanded)
    incoming = {name: np.zeros(n, np.complex64) for name, n in SAMPLES.items()}
    # The automatic carrier detector needs a measurable noise floor.
    rng = np.random.default_rng(1)
    sigma = 10 ** (-75 / 20) / np.sqrt(2)
    blanked = {name: False for name in peers}
    tick = 0
    start = time.monotonic_ns()
    max_lag_ns = 0
    while True:
        # Drain the receiver even while the virtual station is blanked.
        if live_rx is not None:
            incoming[b"B"] += next(live_rx)
            now = time.monotonic_ns()
            if tick == 0:
                start = now
            max_lag_ns = max(max_lag_ns, now - start - tick * BLOCK_NS)
            if (tick + 1) % 1000 == 0:
                print(f"bladeRF continuous samples={(tick + 1) * SAMPLES[b'B']} "
                      f"peak_relative_lag_ms={max_lag_ns / 1e6:.3f}", flush=True)
        for name, peer in peers.items():
            flags = RX_BLANKED if blanked[name] else 0
            count = 0 if blanked[name] else SAMPLES[name]
            if count and (name == b"A" or live_rx is None):
                noise = rng.standard_normal(2 * count, dtype=np.float32)
                incoming[name] += sigma * noise.view(np.complex64)
            header = HEADER.pack(b"FART", 1, RX_BLOCK, flags, count, tick * SAMPLES[name])
            peer.sendall(header + incoming[name][:count].tobytes())

        previous_tx = blanked.copy()
        outgoing = {}
        for name, peer in peers.items():
            flags, count, index, payload = receive(peer, TX_BLOCK)
            if index != tick * SAMPLES[name] or flags not in (0, TX_ACTIVE):
                raise ValueError(f"Invalid TX timing or flags at {name!r} tick {tick}")
            blanked[name] = flags == TX_ACTIVE
            expected = SAMPLES[name] if blanked[name] else 0
            if count != expected or len(payload) != expected * 8:
                raise ValueError(f"Invalid TX block at {name!r} tick {tick}")
            if count:
                outgoing[name] = np.frombuffer(payload, dtype="<c8")

        # One idle block flushes all 80 samples of FIR history. Subsequent
        # idle blocks need only clear the old background before the next RX.
        # Both directions model 40 dB of path loss.
        if blanked[b"A"] or previous_tx[b"A"]:
            expanded[::4] = outgoing.get(b"A", 0)
            up, up_state = lfilter(taps, [1.0], expanded, zi=up_state)
            incoming[b"B"][:] = 0.04 * up
        else:
            incoming[b"B"].fill(0)
        if blanked[b"B"] or previous_tx[b"B"]:
            down, down_state = lfilter(taps, [1.0], outgoing.get(b"B", silence), zi=down_state)
            incoming[b"A"][:] = 0.01 * down[::4]
        else:
            incoming[b"A"].fill(0)
        tick += 1
        wait_ns = start + tick * BLOCK_NS - time.monotonic_ns()
        if live_rx is None and wait_ns > 0:
            time.sleep(wait_ns / 1e9)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("--blade-rx", action="store_true")
    args = parser.parse_args()
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as listener, ExitStack() as stack:
        live_rx = None
        if args.blade_rx:
            from bladerf_rx import configure_device, read_blocks
            # Both daemon processes must finish each tick before we read again.
            live_rx = stack.enter_context(closing(read_blocks(configure_device(), buffers=128)))
        listener.bind(args.socket)
        listener.listen(2)
        listener.settimeout(10)
        peers = join(listener, stack)
        try:
            exchange(peers, live_rx)
        except (EOFError, BrokenPipeError, ConnectionResetError):
            pass
