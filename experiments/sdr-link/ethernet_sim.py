# SPDX-License-Identifier: GPL-3.0-or-later
"""Check host ICMP or bridged Ethernet over FART's simulated radio medium."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import select
import socket
import subprocess as sp
import sys
import tempfile
import time


MARKER = b"FART-L2-reference-ethernet"
TYPE = 0x88B5
BROADCAST = bytes([255]) * 6


def frame_test(action):
    with socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(TYPE)) as sock:
        sock.bind(("lan0", TYPE))
        if action == "send":
            header = BROADCAST + sock.getsockname()[4] + TYPE.to_bytes(2, "big")
            sock.send((header + MARKER).ljust(60, bytes(1)))
            return
        sock.settimeout(5)
        print("ready", flush=True)
        packet = sock.recv(4096)
        if (packet[:6] != BROADCAST or int.from_bytes(packet[12:14], "big") != TYPE
                or packet[14:14 + len(MARKER)] != MARKER):
            raise RuntimeError(f"Unexpected Ethernet frame {packet.hex()}")
        print(f"Broadcast received, EtherType 0x{TYPE:04x}, payload {MARKER.decode()}")


def stop(process):
    if process.poll() is None:
        process.terminate()
    try:
        process.wait(timeout=2)
    except sp.TimeoutExpired:
        process.kill()
        process.wait()


def check_ping_acks(stack, tmp, count):
    """Wait for the final echo reply's ACK, then check both stations."""
    from qualify_peer_ack import SIFS_US, check, connect, query

    for name, rate in (("A", 250000), ("B", 1000000)):
        ctl = connect(stack, tmp, name)
        status = query(ctl, "status")
        check(status, "status", backend="virtual", radio_rate=rate, sample_rate=250000,
              phy_profile=8, tun="radio0")
        timing = query(ctl, "timing")
        check(timing, "timing", sifs_us=SIFS_US, ack_timeout_us=20480)
        deadline = time.monotonic() + 2
        mac = query(ctl, "mac")
        while int(mac["mac.msdu_delivered"]) < count and time.monotonic() < deadline:
            time.sleep(0.02)
            mac = query(ctl, "mac")
        print(f"{name} sifs_us={timing['timing.sifs_us']} "
              f"timeout_us={timing['timing.ack_timeout_us']} acked={mac['mac.tx_ack']} "
              f"received={mac['mac.msdu_received']} retries={mac['mac.tx_retry']} "
              f"timeouts={mac['mac.ack_timeout']} duplicates={mac['mac.rx_dup']}", flush=True)
        check(mac, "mac", msdu_delivered=count, msdu_received=count, tx_ack=count,
              tx_data=count, rx_data=count, tx_retry=0, tx_fail=0, tx_error=0,
              ack_timeout=0, rx_dup=0, rx_ack_unexpected=0, msdu_dropped=0)


def experiment(build, rate, tmp, stack, mixed_ping=False, blade_rx=False, mixed_ack=False):
    program = str(Path(__file__).resolve())
    nodes = {}
    logs = []

    def start(command, label):
        log = stack.enter_context((tmp / label).open("w+"))
        proc = sp.Popen(command, cwd=tmp, stdout=log, stderr=sp.STDOUT)
        stack.callback(stop, proc)
        logs.append((label, log))
        return proc

    def ns(name, *args):
        return ["nsenter", "-t", str(nodes[name]), "-n", "--", *args]

    def run(name, *args):
        return sp.check_output(ns(name, *args), text=True, timeout=20,
                               env={**os.environ, "LC_ALL": "C"})

    def ping(name, destination, size, count=3):
        interface = ["-I", "radio0"] if name in ("A", "B") else []
        report = run(name, "ping", *interface, "-n", "-q", "-c", str(count),
                     "-i", "0.5", "-W", "3", "-M", "do", "-s", str(size), destination)
        if f"{count} packets transmitted, {count} received," not in report:
            raise RuntimeError(report)
        print(report.strip(), flush=True)

    try:
        outer = os.readlink("/proc/self/ns/net")
        names = ("A", "B") if mixed_ping else ("A", "B", "LA", "LB")
        for name in names:
            proc = start(["unshare", "-n", "--", "sleep", "180"], name)
            nodes[name] = proc.pid
            for _ in range(100):
                if os.readlink(f"/proc/{proc.pid}/ns/net") != outer:
                    break
                time.sleep(0.02)
            else:
                raise RuntimeError(f"Namespace {name} did not start")
            run(name, "ip", "link", "set", "lo", "up")

        if mixed_ping:
            print("Profile 8, virtual radio A at 250 kS/s, B at 1 MS/s", flush=True)
            command = [sys.executable, "-B", Path(program).with_name("mixed_medium.py"), "m.sock"]
            if blade_rx:
                print("Live bladeRF RX clock and background, digital link both ways", flush=True)
                command.append("--blade-rx")
            medium = start(command, "medium")
        else:
            block = 256 if rate == 250000 else 1024
            medium = start([build / "tools/channeld/fart-channeld", "-s", "m.sock", "-C", "none",
                            "-r", str(rate), "-b", str(block), "-m", "realtime", "-w", "2",
                            "-S", "1", "-n", "-75", "-i", "0"], "medium")
        for _ in range(300):
            if medium.poll() is not None:
                raise RuntimeError("Medium exited before station startup")
            if (tmp / "m.sock").is_socket():
                break
            time.sleep(0.05)
        else:
            raise RuntimeError("Virtual medium did not open its socket")
        options = []
        if mixed_ack:
            from qualify_peer_ack import SIFS_US
            options = ["-o", f"mac.sifs_us={SIFS_US}", "-o", "mac.agg_max_frames=1"]
            print(f"Virtual ACK test, sifs_us={SIFS_US}, aggregation off", flush=True)
        for i, name in enumerate(("A", "B"), 1):
            ip = f"10.73.0.{i}/24"
            run(name, "ip", "tuntap", "add", "dev", "radio0", "mode", "tun")
            run(name, "ip", "addr", "add", ip, "dev", "radio0")
            run(name, "ip", "link", "set", "radio0", "mtu", "1500", "up")
            start(ns(name, build / "src/daemon/fartd", "-s", "m.sock", "-n", name,
                     "-a", str(i), "-g", f"N{i-1}CALL", "-i", ip, "-p", "8", "-S", str(i),
                     "-C", f"{name}.sock", "-o", "auth.mode=off", "-o", "auth.sign=no",
                     "-o", "net.ipv6=off", "-o", "net.tun=yes", "-o", "net.configure_if=no",
                     *options),
                  f"station-{name}")

        if mixed_ping:
            time.sleep(2)
            # IP + ICMP + MAC adds 41 bytes. Keep the original 56-byte reference too.
            sizes = (55, 56, 1459) if mixed_ack else (56,)
            for name, destination in (("A", "10.73.0.2"), ("B", "10.73.0.1")):
                route = run(name, "ip", "route", "get", destination)
                if "dev radio0 " not in route:
                    raise RuntimeError(f"Unexpected route on {name}: {route}")
                print(name, route.splitlines()[0], flush=True)
                for size in sizes:
                    ping(name, destination, size, count=10)
            if mixed_ack:
                # Each station sends one DATA per ping, as request or reply.
                check_ping_acks(stack, tmp, 2 * len(sizes) * 10)
                print("PASS mixed-rate ICMP and ACK counters", flush=True)
            if medium.poll() is not None:
                raise RuntimeError("Medium failed during ping")
            if blade_rx:
                print((tmp / "medium").read_text().splitlines()[-1])
            return

        # Allow peer discovery. Count only a complete three-packet baseline as a pass.
        for attempt in range(3):
            time.sleep(2)
            try:
                ping("A", "10.73.0.2", 56)
                break
            except (sp.CalledProcessError, RuntimeError):
                if attempt == 2:
                    raise

        for i, name in enumerate(("A", "B"), 1):
            lan = "L" + name
            run(name, "ip", "link", "add", "gt", "type", "gretap", "local", f"10.73.0.{i}",
                "remote", f"10.73.0.{3-i}", "dev", "radio0")
            run(name, "ip", "link", "add", "brtest", "type", "bridge",
                "stp_state", "0", "forward_delay", "0")
            run(name, "ip", "link", "add", "edge", "type", "veth", "peer", "name", "lan0")
            run(name, "ip", "link", "set", "lan0", "netns", str(nodes[lan]))
            for interface in ("gt", "edge"):
                run(name, "ip", "link", "set", interface, "mtu", "1400", "master", "brtest", "up")
            run(name, "ip", "link", "set", "brtest", "up")
            run(lan, "ip", "link", "set", "lan0", "mtu", "1400", "up")
            run(lan, "ip", "addr", "add", f"192.0.2.{i}/24", "dev", "lan0")
        ping("LA", "192.0.2.2", 56)
        ping("LB", "192.0.2.1", 1372)
        neighbor = run("LA", "ip", "neigh", "show", "192.0.2.2", "dev", "lan0")
        if "lladdr" not in neighbor:
            raise RuntimeError("Remote LAN neighbor was not resolved")
        print("ARP", neighbor.strip(), flush=True)

        listener = sp.Popen(ns("LB", sys.executable, program, "--frame", "receive"),
                            stdout=sp.PIPE, text=True)
        stack.callback(stop, listener)
        if not select.select([listener.stdout], [], [], 5)[0] or listener.stdout.readline().strip() != "ready":
            raise RuntimeError("Raw Ethernet receiver did not start")
        run("LA", sys.executable, program, "--frame", "send")
        output, _ = listener.communicate(timeout=8)
        if listener.returncode:
            raise RuntimeError("Raw Ethernet receiver failed")
        print(output.strip())
    except Exception:
        for label, log in logs:
            log.seek(0)
            print(label, log.read()[-1500:], file=sys.stderr)
        raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--rate", type=int, choices=(250000, 1000000), default=1000000)
    mode.add_argument("--mixed-ping", action="store_true",
                      help="ping both ways on radio0 with 250 kS/s and 1 MS/s endpoints")
    mode.add_argument("--mixed-ack", action="store_true",
                      help="test delayed ACKs and three ICMP sizes on the virtual mixed-rate link")
    mode.add_argument("--blade-rx", action="store_true",
                      help="run mixed-rate ping using live bladeRF RX for timing and background")
    parser.add_argument("--frame", choices=("send", "receive"), help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.frame:
        frame_test(args.frame)
    elif args.build:
        with tempfile.TemporaryDirectory(prefix="fart-ethernet-") as tmp, ExitStack() as stack:
            experiment(args.build.resolve(), args.rate, Path(tmp), stack,
                       mixed_ping=args.mixed_ping or args.blade_rx or args.mixed_ack,
                       blade_rx=args.blade_rx, mixed_ack=args.mixed_ack)
    else:
        parser.error("--build is required for the Ethernet experiment")
