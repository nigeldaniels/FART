# SPDX-License-Identifier: GPL-3.0-or-later
"""Negative controls for the transport checks, without TUN or namespace privileges."""
import errno
import os
import socket
import unittest
from unittest.mock import Mock

import ip_traffic as ip


class TransportTest(unittest.TestCase):
    def test_runner_namespace_refused(self):
        with self.assertRaisesRegex(RuntimeError, "runner"):
            with ip.Endpoint(os.getpid(), "127.0.0.1", "lo").bind(socket.SOCK_DGRAM):
                self.fail("opened a socket in the host namespace")

    def test_datagram_bytes_and_lengths(self):
        x, y = socket.socketpair(type=socket.SOCK_DGRAM)
        with x, y:
            y.settimeout(1)
            for n in (0, 1, 1472):
                ip.check_datagram(x, y, ip.payload("A", n))
            x.send(b"wrong")
            with self.assertRaisesRegex(RuntimeError, "UDP mismatch"):
                ip.check_datagram(x, y, b"right")

    def test_limit_requires_message_too_large(self):
        sender = Mock()
        sender.send.side_effect = OSError(errno.EMSGSIZE, "MTU exceeded")
        ip.check_limit(sender, 1452)
        sender.send.assert_called_once_with(bytes(1453))
        sender.send.side_effect = OSError(errno.ENETUNREACH, "no route")
        with self.assertRaises(OSError):
            ip.check_limit(sender, 1452)
        with self.assertRaises(RuntimeError):
            ip.check_limit(Mock(), 1452)

    def test_stream_requires_exact_contents_and_eof(self):
        expected = ip.payload("request", 8193)
        for body in (expected, expected[:-1], expected + b"x", ip.payload("reply", 8193)):
            with self.subTest(length=len(body)):
                x, y = socket.socketpair()
                with x, y:
                    y.settimeout(1)
                    x.sendall(body)
                    x.shutdown(socket.SHUT_WR)
                    if body == expected:
                        ip.receive_stream(y, expected)
                    else:
                        with self.assertRaises(RuntimeError):
                            ip.receive_stream(y, expected)


if __name__ == "__main__":
    unittest.main()
