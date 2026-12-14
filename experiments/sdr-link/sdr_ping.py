#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Two private Linux network stacks with simulated SDRs. Run unprivileged."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

from interop import HERE, stop


def test(build, tmp, stack, profile):
    station = build / "platform/fart-sdr-station"
    ctl = build / "tools/fartctl/fartctl"
    if sp.check_output([station, "--version"], text=True).splitlines()[0] != "fartd offline-sdr-test":
        raise RuntimeError("requires the isolated offline SDR test station")
    env = dict(os.environ, LC_ALL="C", FART_TEST_CHANNEL=str(tmp / "medium"))
    env.pop("FART_TEST_NARROW_MEDIUM", None)
    nodes = {}
    logs = []

    def start(cmd):
        log = stack.enter_context(tempfile.TemporaryFile(mode="w+"))
        logs.append(log)
        proc = sp.Popen(cmd, cwd=tmp, env=env, stdout=log, stderr=sp.STDOUT)
        stack.callback(stop, proc)
        return proc

    def inside(i, *cmd, check=True):
        return sp.run(["nsenter", "-t", str(nodes[i].pid), "-n", "--", *cmd],
                      env=env, cwd=tmp, check=check, text=True, timeout=30,
                      stdout=sp.PIPE, stderr=sp.STDOUT)

    def control(i, *cmd):
        return sp.check_output([ctl, "-s", tmp / f"{i}.ctl", "-r", *cmd],
                               text=True, timeout=4)

    def ping(i, iface, host, size, n):
        route = inside(i, "ip", "route", "get", host).stdout
        if f"dev {iface} " not in route:
            raise RuntimeError(route)
        result = inside(i, "ping", "-n", "-I", iface, "-q", "-M", "do",
                        "-c", str(n), "-s", str(size), "-i", "2" if profile <= 2 and size > 1000 else "0.5",
                        "-W", "4", host,
                        check=False)
        if result.returncode or f"{n} packets transmitted, {n} received," not in result.stdout:
            raise RuntimeError(result.stdout)
        print(f"{i} -> {host} via {iface} size={size} {n}/{n}", flush=True)

    try:
        channel = start([build / "tools/channeld/fart-channeld", "-s", "medium", "-C", "none",
                         "-r", "1000000", "-b", "1024", "-m", "realtime", "-w", "2",
                         "-S", "1", "-n", "-70", "-i", "0"])
        for _ in range(200):
            if (tmp / "medium").is_socket():
                break
            time.sleep(.02)
        else:
            raise RuntimeError("no medium socket")
        for i, (board, port) in enumerate((("b210", "TX/RX"), ("bladerf", "TX1")), 1):
            nodes[i] = start(["unshare", "--net", "--", station, "-c", HERE / (board + ".ini"),
                              "-o", f"radio.rx_device=SIM-{i}",
                              "-o", f"radio.tx_device=arm,0,{port},1,437000000,439000000",
                              "-o", "net.configure_if=no", "-o", "net.ipv6=off",
                              "-o", "safety.tx_enable=yes", "-S", str(i), "-p", str(profile),
                              "-C", f"{i}.ctl", "-g", f"N{i}CALL"])
        for i, proc in nodes.items():
            for _ in range(200):
                if proc.poll() is not None:
                    raise RuntimeError(f"station {i} exited")
                if (tmp / f"{i}.ctl").is_socket():
                    break
                time.sleep(.025)
            else:
                raise RuntimeError(f"station {i} did not start")
            if os.stat(f"/proc/{proc.pid}/ns/net").st_ino == os.stat("/proc/self/ns/net").st_ino:
                raise RuntimeError("missing network isolation")
            # SIOCSIFTXQLEN can require privileges outside our user
            # namespace. Let the kernel choose the queue length here.
            inside(i, "ip", "addr", "add", f"10.73.0.{i}/24", "dev", "radio0")
            inside(i, "ip", "link", "set", "radio0", "mtu", "1500", "up")
        time.sleep(2)
        for i in nodes:
            for size in (55, 56, 1459):
                ping(i, "radio0", f"10.73.0.{3-i}", size, 10)
        # Use only a private bridge. No physical LAN or default route.
        for i in nodes:
            inside(i, "ip", "link", "add", "gt", "type", "gretap", "local", f"10.73.0.{i}",
                   "remote", f"10.73.0.{3-i}", "dev", "radio0")
            inside(i, "ip", "link", "add", "brtest", "type", "bridge")
            inside(i, "ip", "link", "set", "gt", "mtu", "1400", "master", "brtest", "up")
            inside(i, "ip", "link", "set", "brtest", "mtu", "1400", "up")
            inside(i, "ip", "addr", "add", f"192.0.2.{i}/24", "dev", "brtest")
        for i in nodes:
            ping(i, "brtest", f"192.0.2.{3-i}", 1372, 3)
            if "lladdr" not in inside(i, "ip", "neigh", "show", "dev", "brtest").stdout:
                raise RuntimeError("no ARP neighbour")
        time.sleep(.5)
        for i in nodes:
            radio = dict(line.split("=", 1) for line in control(i, "radio").splitlines()
                         if "=" in line)
            print(i, {k: v for k, v in radio.items() if k in (
                "radio.backend", "radio.tx_bursts", "radio.tx_dropped", "radio.xruns")})
            if (int(radio["radio.tx_bursts"]) < 1 or int(radio["radio.tx_dropped"])
                    or int(radio["radio.tx_wd_trips"]) or int(radio["radio.xruns"])):
                raise RuntimeError(radio)
        control(1, "tx", "off")
        result = inside(1, "ping", "-I", "radio0", "-c", "1", "-W", "1",
                        "10.73.0.2", check=False)
        if result.returncode != 1 or "0 received" not in result.stdout:
            raise RuntimeError(f"expected no reply with TX off: {result.stdout}")
        if channel.poll() is not None or any(p.poll() is not None for p in nodes.values()):
            raise RuntimeError("a process exited during the negative control")
        print("PASS: disabling simulated TX stopped ping")
    except Exception:
        for log in logs:
            log.seek(0)
            print(log.read()[-1200:], file=sys.stderr)
        raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--profile", type=int, choices=range(1, 14), default=8)
    args = parser.parse_args()
    if os.geteuid() != 0:
        os.execvp("unshare", ["unshare", "--user", "--map-root-user", "--net", "--",
                              sys.executable, "-B", *sys.argv])
    with tempfile.TemporaryDirectory(prefix="fart-sdr-ping-") as directory, ExitStack() as resources:
        test(args.build.resolve(), Path(directory), resources, args.profile)
