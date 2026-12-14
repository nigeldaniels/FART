#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the two-station channel independently of the daemon."""
import socket
import unittest

import numpy as np

from qualify_peer_ack import (ACK_SAMPLES, BLOCK, DATA_SAMPLES, RX, TX, Case,
                              Channel, header, receive, round_block, verify)


def burst(channel, i, start):
    length = channel.lengths[i]
    samples = np.zeros(round_block(length), dtype="<c8")
    samples[:length] = 1 + 2j
    for offset in range(0, len(samples), BLOCK):
        channel.mix(i, start + offset, samples[offset:offset + BLOCK])
    channel.mix(i, start + len(samples), None)


class PeerTest(unittest.TestCase):
    def test_gaps_from_waveform_end_and_drop_whole_first_ack(self):
        for size, delay in ((96, 2000), (1500, 3000)):
            for sender in range(2):
                with self.subTest(sender=sender, size=size):
                    ch = Channel(sender, size, Case("one", delay=True, losses=1))
                    ch.incoming.fill(0)
                    for start in (BLOCK, 200 * BLOCK):
                        burst(ch, 0, start)
                        burst(ch, 1, round_block(start + DATA_SAMPLES[size]))
                    first = BLOCK + DATA_SAMPLES[size] + delay
                    second = 200 * BLOCK + DATA_SAMPLES[size] + delay
                    self.assertEqual(ch.arrivals, [first, second])
                    self.assertEqual(np.count_nonzero(ch.incoming[0]), ACK_SAMPLES)
                    np.testing.assert_array_equal(ch.incoming[0, second:second + ACK_SAMPLES],
                                                  np.complex64(0.01 + 0.02j))
                    self.assertEqual(np.count_nonzero(ch.incoming[1]), 2 * DATA_SAMPLES[size])

    def test_no_retroactive_ack(self):
        ch = Channel(0, 96, Case("delay", delay=True))
        burst(ch, 0, BLOCK)
        with self.assertRaisesRegex(ValueError, "impossible ACK"):
            burst(ch, 1, 20 * BLOCK)

    def test_incomplete_and_oversized_data(self):
        ch = Channel(0, 96, Case("base"))
        full = np.ones(BLOCK, dtype="<c8")
        ch.mix(0, BLOCK, full)
        with self.assertRaisesRegex(ValueError, "truncated"):
            ch.mix(0, 2 * BLOCK, None)
        ch = Channel(0, 96, Case("base"))
        with self.assertRaisesRegex(ValueError, "padding"):
            for k in range(1, 9):
                ch.mix(0, k * BLOCK, full)

    def test_blanking(self):
        ch = Channel(0, 96, Case("base"))
        ch.mix(0, BLOCK, np.ones(BLOCK, dtype="<c8"))
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with a, b:
            ch.send_rx((a, b), BLOCK)
            self.assertEqual(b.recv(4096), header(RX, 2, 0, BLOCK))
            self.assertEqual(a.recv(4096), header(RX, 0, BLOCK, BLOCK) +
                             ch.incoming[1, BLOCK:2 * BLOCK].tobytes())

    def test_invalid_tx(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with a, b:
            data = np.full(BLOCK, np.nan, dtype="<c8").tobytes()
            for message in (header(TX, index=BLOCK), header(TX, 1, BLOCK),
                            header(TX, 1, BLOCK) + data, header(TX) + b"x"):
                a.sendall(message)
                with self.assertRaises(ValueError):
                    receive(b, 0)

    def test_timeout_on_wrong_tick(self):
        ch = Channel(0, 96, Case("one", latency=12000, delay=True, losses=1))
        for counts in ([1, 1, 1, 1], [0, 0, 1, 1], [0, 1, 1]):
            with self.assertRaisesRegex(ValueError, "around deadlines"):
                verify(ch, 31744, counts, [])


if __name__ == "__main__":
    unittest.main()
