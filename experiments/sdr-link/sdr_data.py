#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exchange UDP and TCP through FART and isolated GRETAP bridges. No radios."""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import time

from interop import medium_settings, offline_station, station_command, stop
from ip_traffic import Endpoint, tcp, udp


PAIRS = {"both": ("b210", "bladerf"), "b210": ("b210", "stock"),
         "bladerf": ("stock", "bladerf"), "stock": ("stock", "stock")}


def inside(node, *args):
    return sp.check_output(["nsenter", "-t", str(node.pid), "-n", "--", "ip", *args],
                           text=True, timeout=5)


def wait_for(proc, path):
    for _ in range(250):
        if proc.poll() is not None:
            raise RuntimeError(f"process exited before creating {path.name}")
        if path.is_socket():
            return
        time.sleep(.02)
    raise TimeoutError(path)


def configure(nodes):
    seen = {os.stat("/proc/self/ns/net").st_ino}
    for node in nodes:
        identity = os.stat(f"/proc/{node.pid}/ns/net").st_ino
        if identity in seen:
            raise RuntimeError("both stations need distinct private namespaces")
        seen.add(identity)
    for i, node in enumerate(nodes, 1):
        inside(node, "addr", "add", f"10.73.0.{i}/24", "dev", "radio0")
        inside(node, "-6", "addr", "add", f"fd00:73::ff:fe00:{i}/64", "dev", "radio0", "nodad")
        inside(node, "link", "set", "radio0", "mtu", "1500", "up")


def bridge(nodes):
    for i, node in enumerate(nodes, 1):
        inside(node, "link", "add", "gt", "type", "gretap", "local", f"10.73.0.{i}",
               "remote", f"10.73.0.{3-i}", "dev", "radio0")
        inside(node, "link", "add", "brtest", "type", "bridge")
        inside(node, "link", "set", "gt", "mtu", "1400", "master", "brtest", "up")
        inside(node, "link", "set", "brtest", "mtu", "1400", "up")
        inside(node, "addr", "add", f"192.0.2.{i}/24", "dev", "brtest")
        inside(node, "-6", "addr", "add", f"2001:db8:1::{i}/64", "dev", "brtest", "nodad")


def resolve_bridge(node, peer, remote):
    """Start real ARP or ND before measuring UDP on a newly created bridge."""
    expected = json.loads(inside(peer, "-j", "link", "show", "dev", "brtest"))[0]["address"]
    start = time.monotonic()
    requests = 0
    while time.monotonic() - start < 12:
        rows = json.loads(inside(node, "-j", "neigh", "show", "to", remote, "dev", "brtest"))
        if len(rows) > 1:
            raise RuntimeError(f"ambiguous neighbour {remote}")
        state = set(rows[0]["state"]) if rows else set()
        if state & {"REACHABLE", "STALE", "DELAY", "PROBE"}:
            if rows[0].get("lladdr") != expected:
                raise RuntimeError(f"bridge address mismatch for {remote}")
            elapsed = time.monotonic() - start
            print(f"  neighbour={remote} requests={requests} seconds={elapsed:.2f}", flush=True)
            return
        if not rows or "FAILED" in state:
            # NTF_USE asks Linux to resolve the neighbour. Never insert a MAC.
            inside(node, "neigh", "replace", remote, "dev", "brtest", "nud", "none", "use")
            requests += 1
        time.sleep(.1)
    raise TimeoutError(f"bridge could not resolve {remote}")


def transfers(nodes, dev, prefix, mtu, *, cold=False):
    endpoints = [Endpoint(node.pid, prefix + str(i), dev) for i, node in enumerate(nodes, 1)]
    for node, peer, remote in zip(nodes, reversed(nodes), reversed(endpoints)):
        route = inside(node, "route", "get", remote.address)
        if f"dev {dev} " not in route:
            raise RuntimeError(route)
        if dev == "brtest" and not cold:
            resolve_bridge(node, peer, remote.address)
    packets = udp(*endpoints, mtu)
    length = tcp(*endpoints)
    print(f"  {dev} IPv{6 if ':' in prefix else 4} udp={packets} tcp_bytes={length} "
          f"mtu={mtu} oversized_rejected=2", flush=True)


def run(build, station, stock, pair, profile, cold=False):
    print(f"START profile={profile} pair={','.join(pair)} cold={int(cold)}", flush=True)
    with tempfile.TemporaryDirectory(prefix="fart-data-") as directory, ExitStack() as stack:
        tmp = Path(directory)
        medium = tmp / "medium"
        env, opts = medium_settings(pair, profile, medium)
        logs = {}

        def start(name, args):
            log = logs[name] = stack.enter_context(tempfile.TemporaryFile(mode="w+"))
            proc = sp.Popen(args, cwd=tmp, env=env, stdout=log, stderr=log)
            stack.callback(stop, proc)
            return proc

        try:
            channel = start("medium", [build / "tools/channeld/fart-channeld",
                                       *opts, "-C", "none", "-m", "realtime"])
            wait_for(channel, medium)
            nodes = []
            for i, board in enumerate(pair, 1):
                cmd = station_command(station, stock, board, i, medium, profile)
                if board == "stock":
                    cmd += ["-i", f"10.73.0.{i}/24", "-o", f"net.peer=10.73.0.{3-i} {3-i}"]
                cmd += ["-n", f"node{i}", "-a", str(i), "-S", str(i), "-g", f"N{i}CALL",
                        "-p", str(profile), "-C", f"{i}.ctl", "-o", "net.configure_if=no",
                        "-o", "net.ipv6=fd00:73::/64", "-o", "net.tun=yes",
                        "-o", "auth.mode=off", "-o", "auth.sign=no"]
                nodes.append(start(f"node{i}", ["unshare", "--net", "--", *cmd]))
            for i, node in enumerate(nodes, 1):
                wait_for(node, tmp / f"{i}.ctl")
            configure(nodes)
            transfers(nodes, "radio0", "10.73.0.", 1500)
            transfers(nodes, "radio0", "fd00:73::ff:fe00:", 1500)
            bridge(nodes)
            transfers(nodes, "brtest", "192.0.2.", 1400, cold=cold)
            transfers(nodes, "brtest", "2001:db8:1::", 1400, cold=cold)
            # Let the last TCP ACK clear the link before sending LEAVE.
            time.sleep(.5)
            if any(p.poll() is not None for p in [channel, *nodes]):
                raise RuntimeError("premature exit")
            for node in nodes:
                node.terminate()
            for i, (board, node) in enumerate(zip(pair, nodes), 1):
                if node.wait(timeout=10):
                    raise RuntimeError(f"{board} exited with {node.returncode}")
                log = logs[f"node{i}"]
                log.seek(0)
                report = log.read()
                tx = re.search(r"simulated SDR: submitted=([1-9]\d*) rejected=0 fault=0\b", report)
                if board != "stock" and not tx:
                    raise RuntimeError(f"{board} missing clean SDR shutdown")
            print(f"PASS profile={profile} pair={','.join(pair)}", flush=True)
        except Exception:
            for name, log in logs.items():
                log.seek(0)
                print(name, log.read()[-1600:], file=sys.stderr)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--stock", type=Path, help="independently built original fartd")
    parser.add_argument("--pair", choices=PAIRS, help="both SDRs, one against stock, or two stock peers")
    parser.add_argument("--cold-bridge", action="store_true",
                        help="send immediately, including bridge discovery in the UDP test")
    parser.add_argument("--profiles", type=int, nargs="+", choices=range(1, 14), default=[8])
    args = parser.parse_args()
    if not hasattr(os, "setns"):
        parser.error("requires Python 3.12 or later on Linux")
    if args.pair and args.pair != "both" and not args.stock:
        parser.error("this comparison needs --stock")
    if os.geteuid() != 0:
        os.execvp("unshare", ["unshare", "--user", "--map-root-user", "--net", "--",
                              sys.executable, "-B", *sys.argv])
    build = args.build.resolve(strict=True)
    station = offline_station(build)
    stock = args.stock.resolve(strict=True) if args.stock else None
    pairs = [args.pair] if args.pair else (["both", "b210", "bladerf"] if stock else ["both"])
    for profile in args.profiles:
        for key in pairs:
            run(build, station, stock, PAIRS[key], profile, args.cold_bridge)


if __name__ == "__main__":
    main()
