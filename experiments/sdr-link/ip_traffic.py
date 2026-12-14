# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end transport checks for two private Linux network namespaces."""
from contextlib import contextmanager
from dataclasses import dataclass
import errno
from hashlib import shake_256
import os
import select
import socket


@dataclass(frozen=True)
class Endpoint:
    pid: int
    address: str
    interface: str

    @contextmanager
    def bind(self, kind):
        # The socket keeps the network namespace in which it was made.
        # Only enter a test process's namespace to create the socket.
        family = socket.AF_INET6 if ":" in self.address else socket.AF_INET
        with open("/proc/self/ns/net", "rb") as here, \
                open(f"/proc/{self.pid}/ns/net", "rb") as there:
            if os.path.sameopenfile(here.fileno(), there.fileno()):
                raise RuntimeError("refusing to use the runner's network")
            os.setns(there.fileno(), os.CLONE_NEWNET)
            try:
                sock = socket.socket(family, kind)
            finally:
                os.setns(here.fileno(), os.CLONE_NEWNET)
        with sock:
            sock.settimeout(15)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE,
                            self.interface.encode() + b"\0")
            sock.bind((self.address, 0))
            yield sock


def payload(label, size):
    """Generate reproducible binary data, distinct per direction and size."""
    return shake_256(f"{label}/{size}".encode()).digest(size)


def check_datagram(sender, receiver, data):
    if sender.send(data) != len(data) or receiver.recv(65535) != data:
        raise RuntimeError(f"UDP mismatch for {len(data)} bytes")


def check_limit(sender, limit):
    try:
        sender.send(bytes(limit + 1))
    except OSError as error:
        if error.errno == errno.EMSGSIZE:
            return
        raise
    raise RuntimeError(f"UDP exceeded the {limit}-byte payload limit")


def udp(a, b, mtu):
    """Check both ways from empty datagrams through the nonfragmenting limit."""
    with a.bind(socket.SOCK_DGRAM) as x, b.bind(socket.SOCK_DGRAM) as y:
        ipv6 = x.family == socket.AF_INET6
        limit = mtu - (48 if ipv6 else 28)
        sizes = (0, 1, 55, 56, 511, limit - 1, limit)
        for sender, receiver in ((x, y), (y, x)):
            # Linux IP[V6]_MTU_DISCOVER and IP[V6]_PMTUDISC_DO. Some Python
            # builds omit the option names from the socket module.
            if ipv6:
                sender.setsockopt(socket.IPPROTO_IPV6, 23, 2)
            else:
                sender.setsockopt(socket.IPPROTO_IP, 10, 2)
            sender.connect(receiver.getsockname())
        for tag, sender, receiver in (("A", x, y), ("B", y, x)):
            for size in sizes:
                check_datagram(sender, receiver, payload(tag, size))
            check_limit(sender, limit)
        if select.select([x, y], [], [], .15)[0]:
            raise RuntimeError("unexpected extra UDP datagram")
    return 2 * len(sizes)


def receive_stream(sock, expected):
    """Require an exact byte stream followed by EOF, independent of read sizes."""
    offset = 0
    while chunk := sock.recv(4096):
        if chunk != expected[offset:offset + len(chunk)]:
            raise RuntimeError(f"TCP data mismatch at or after byte {offset}")
        offset += len(chunk)
    if offset != len(expected):
        raise RuntimeError(f"short TCP stream, received {offset}/{len(expected)}")


def tcp(a, b, size=4096):
    """Send different multi-segment bodies over both halves of one connection."""
    with a.bind(socket.SOCK_STREAM) as client, b.bind(socket.SOCK_STREAM) as server:
        server.listen(1)
        client.connect(server.getsockname())
        peer, remote = server.accept()
        with peer:
            peer.settimeout(20)
            if remote != client.getsockname():
                raise RuntimeError(f"unexpected TCP peer {remote}")
            for tag, sender, receiver in (("request", client, peer), ("reply", peer, client)):
                data = payload(tag, size)
                sender.sendall(data)
                sender.shutdown(socket.SHUT_WR)
                receive_stream(receiver, data)
    return 2 * size
