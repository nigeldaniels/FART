# TCP and UDP against original FART

[Offline test design](TRANSMIT.md) · [Two-PC procedure](TWO_HOST_TEST.md)

On 14 December 2026 all 39 profile and peer combinations passed the
application test after Ethernet neighbour discovery. The test used real
Linux TCP/IP stacks on one PC with a simulated sample path. No radio was
opened. The unmodified peer was built separately from `a0635f5`.
The runner was `515731e` on Linux 6.8 with Python 3.12 and GCC 13.

| Peers | Profiles passed | UDP datagrams matched | TCP bytes matched | Oversize sends rejected locally |
| --- | ---: | ---: | ---: | ---: |
| B210 and original FART | 13/13 | 728 | 425,984 | 104 |
| Original FART and bladeRF | 13/13 | 728 | 425,984 | 104 |
| B210 and bladeRF | 13/13 | 728 | 425,984 | 104 |
| **All pairs** | **39/39** | **2,184** | **1,277,952** | **312** |

## What each case checks

[The runner](sdr_data.py) places a daemon in each of two separate network
namespaces. It checks both routes and [binds each socket](ip_traffic.py)
to the intended address and device. Only the two test processes own the
TUN interfaces. No physical network interface joins either bridge.

| Path | MTU | Largest IPv4 UDP payload | Largest IPv6 UDP payload |
| --- | ---: | ---: | ---: |
| FART TUN (`radio0`) | 1500 | 1472 | 1452 |
| Ethernet bridge (`brtest`) over GRETAP over IPv4 | 1400 | 1372 | 1352 |

- **UDP** sends 0, 1, 55, 56 and 511 bytes, then one byte below the
  payload limit and exactly at it. Both directions must deliver the exact
  bytes. With fragmentation disabled, Linux must reject the next byte
  with `EMSGSIZE`. This last check tests the local MTU boundary.
- **TCP** transfers a 4,096-byte binary request and a different 4,096-byte
  response. Each receiver verifies every byte and the end of its stream.
  These counts describe application data. TCP may retransmit internally.
- **Shutdown** requires both stations to exit cleanly. Each simulated SDR
  must report submitted bursts, zero rejections and zero stream faults.

The [shared launcher](interop.py) selects the original virtual backend
with the [Raspberry Pi MAC timing](../../platform/rpi-sx1255/configs/fartd.ini).
The mixed-rate path runs the real SDR stream workers with a virtual clock.
The tests use fixed profiles, peer mode, disabled signing and a clean medium.
They do not qualify USB timing, RF range, physical stock radios, sustained
throughput, authentication or every station role.

## Why the bridge waits

In the first run, direct IPv4 and IPv6 passed on profile 1 but the first
UDP datagram sent immediately after bridge creation timed out on all
three pairs. Two unmodified daemons reproduced it. A trace showed ARP
requests and replies during bridge startup. Linux marked the first
lookup failed after about 3.1 seconds in a diagnostic run.

The runner now asks Linux to resolve each peer with ARP or IPv6 neighbour
discovery. It checks the learned address against the other bridge before
sending measured data. It never supplies a static MAC or retries a measured
UDP datagram. A failed lookup can trigger another discovery request within
a 12-second budget. Missing or incorrect mappings fail the test.

The profile 1 runs required a second IPv4 discovery request. The first
station learned its peer’s MAC after 4.79 seconds for B210 and stock, 4.57 seconds for
stock and bladeRF, 4.90 seconds for the two SDRs and 4.60 seconds for the
two-stock control. The control passed all four data paths after discovery.
The original cold-start loss remains reproducible with `--cold-bridge`.

## Repeat locally

Use a full Git checkout, a [dual-driver test build](TWO_HOST_TEST.md#2-build-and-check-configuration)
and Python 3.12 or newer with `os.setns`. Run as an ordinary user on Linux
with unprivileged user and network namespaces, TUN, IPv6, GRETAP, bridge,
iproute2 and util-linux available. Set `B` to the absolute test build path.
From the repository root, build a separate original daemon and run

```sh
W=$(mktemp -d)
mkdir "$W/src"
git archive a0635f569f3564ac333123755a12044d1f39cecd | tar -xf - -C "$W/src"
cmake -S "$W/src" -B "$W/build" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=OFF
cmake --build "$W/build" -j4 --target fartd
STOCK="$W/build/src/daemon/fartd"
python3 -B experiments/sdr-link/sdr_data.py "$B" --stock "$STOCK" --profiles 1 2 3 4 5 6 7 8 9 10 11 12 13
```

Expect 39 `PASS` lines and exit status zero. For a short check, omit
`--profiles` to use profile 8. Use `--pair b210` or `--pair bladerf` to
compare just that backend to the original. Omitting `--stock` tests the
two SDRs together. The following control uses two original daemons.
The second command deliberately includes the startup race and may fail.

```sh
python3 -B experiments/sdr-link/sdr_data.py "$B" --stock "$STOCK" --pair stock --profiles 1
python3 -B experiments/sdr-link/sdr_data.py "$B" --stock "$STOCK" --pair stock --profiles 1 --cold-bridge
```
