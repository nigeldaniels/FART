# Set up a two-PC FART link inside a Faraday cage

This guide reproduces the physical **profile 1 IPv4 ping** between two Linux PCs using the code from commit `feb68b7`. Both PCs run the modified daemon. The commands use the normal `fartd` and `fartctl` binaries directly. You can follow them without the experiment runners or files from the original machines.

**Closed Faraday cage only.** Use the four antenna connections below with both radios and antennas inside the enclosure. The original radios were about 6 ft (1.8 m) apart with line of sight. Keep the cage closed from before radio startup until both services have stopped. Power down before changing antennas. Never cable a transmitter directly to a receiver.

The labels `LAB-A` and `LAB-B`, frequency and gains belong to this contained experiment. We did not measure shielding effectiveness or RF output power. The gain values are driver settings in dB. Reassess the RF path if equipment or spacing changes.

| Check | PC A • USRP B210 | PC B • bladeRF 2.0 micro |
| --- | --- | --- |
| Station address and label | 1 · LAB-A | 2 · LAB-B |
| Local address on radio0 | 10.73.0.1/24 | 10.73.0.2/24 |
| Address to ping | **10.73.0.2** | **10.73.0.1** |
| Receive antenna and gain | A RX2, 55 dB | RX1, 38 dB |
| Transmit antenna and gain | A TX/RX, 36 dB | TX1, 12 dB |
| Driver and radio rate | UHD 4.6, 250 kS/s | libbladeRF 2.6.0, 1 MS/s |

**How to follow this guide.** Open one Bash terminal on each PC. Use the ordinary account with USB access and sudo rights. Run the numbered steps on both computers, one block at a time. Stop if a check fails. Keep the terminals open so their variables remain available.

Each PC has a separate network namespace named `fart`. Only the local loopback and `radio0` are up inside it. Run ping **inside** that namespace. Keep SSH and Wi-Fi in the normal host network. No Ethernet bridge, gateway or forwarding is needed.

## 1. Both PCs • Prepare the station

Use Linux with systemd, iproute2, iputils-ping, `/dev/net/tun`, USB 3 and a checkout of the `sdr/link-experiments` branch on both machines. Use the same revision. The [build and receiver checks](TWO_HOST_TEST.md#2-build-and-check-configuration) cover dependencies and unarmed testing. The original receive tests used profile 8 by default. This separate shielded link uses **profile 1** throughout.

### First build only

Start in the repository root. Run only your board's block. If you already have the matching binaries, skip to “Every session” and set `B` there to the absolute path of your existing build.

**A only.** Install the [UHD development files and B210 images](../../platform/b210/README.md).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTING=ON -DFART_PLATFORM_B210=ON
cmake --build build -j4
```

**B only.** Use [matching libbladeRF 2.6.0 headers and library](../../platform/bladerf/README.md) and a configured FPGA. If you built the library locally, add the two `-DBLADERF_...` paths from that guide to the first command.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTING=ON -DFART_PLATFORM_BLADERF=ON
cmake --build build -j4
```

### Every session

**Both PCs**, from the source root, set the paths. Keep the run directory private.

```bash
B="$PWD/build"
FD="$B/src/daemon/fartd"
CTL="$B/tools/fartctl/fartctl"
RUN="$HOME/fart-lab"
umask 077
mkdir -p "$RUN"
ldd "$FD" | grep -E 'uhd|bladeRF|not found'
test -x "$CTL" && test -c /dev/net/tun && echo "Tools and TUN present"
```

Stop if a library is missing. Choose **one** block below. Look up the full serial once with the service stopped. On A use `uhd_find_devices --args type=b200`. On B use `bladeRF-cli -p`. For a local Nuand install use its matching CLI. Enter only the full serial at the prompt. Keep it private.

**A only**

```bash
LOCAL=10.73.0.1
PEER=10.73.0.2
INI="$PWD/platform/b210/configs/fartd.ini"
LABEL=LAB-A
RX=RX2,55
TX=TX/RX,36
read -r -p 'B210 serial > ' SERIAL
```

**B only**

```bash
LOCAL=10.73.0.2
PEER=10.73.0.1
INI="$PWD/platform/bladerf/configs/fartd.ini"
LABEL=LAB-B
RX=RX1,38
TX=TX1,12
read -r -p 'bladeRF serial > ' SERIAL
```

**Both PCs.** These overrides preserve the templates' peer maps, fixed hardware rates, profile timing, 500 µs RX guard and 1,500 ms watchdog. The options stay in this Bash terminal. The check parses them without opening a radio.

```bash
options=(
  -c "$INI" -p 1 -g "$LABEL" -N 0x6b71 -C "$RUN/live.ctl"
  -o radio.center_hz=445925000
  -o "radio.rx_device=$SERIAL,0,$RX"
  -o "radio.tx_device=arm,0,$TX,445875000,445945000"
  -o radio.tx_level=0.20 -o radio.tx_key_lead_us=4000
  -o safety.tx_enable=no -o test.traffic=off
  -o mac.hello=no -o mac.callsign_all=yes -o mac.rate=fixed
  -o mac.retry_limit=1 -o mac.turnaround_us=6500
  -o net.configure_if=no -o net.ipv6=off -o busy.snapshot=no
)
"$FD" --check-config "${options[@]}" && echo "Configuration OK"
```

Require `Configuration OK`. Define the control command and inspect the existing state. If you reopen a terminal, repeat “Every session”.

```bash
fart_lab_ctl() { "$CTL" -r -s "$RUN/live.ctl" "$@"; }
systemctl is-active fart-lab.service
ip netns list
```

| What you see on this PC | Where to continue |
| --- | --- |
| `active` and the namespace `fart` | Skip to step 5. Verify this is the expected station. |
| `inactive` and an existing lab namespace `fart` | Go to step 3. |
| `inactive` and no `fart` entry, as after reboot | Go to step 2. |
| A failed service, another application using the name, or an unexpected setup | Stop and see Troubleshooting. |

## 2. Create the isolated interface if missing

Run this block **only on a PC without the namespace**. It creates the TUN device for the user running the commands. Never move your management interface into it.

```bash
sudo ip netns add fart &&
sudo ip -n fart link set lo up &&
sudo ip netns exec fart ip tuntap add dev radio0 mode tun user "$(id -u)" &&
sudo ip -n fart addr add "$LOCAL/24" dev radio0 &&
sudo ip -n fart link set radio0 mtu 1500 up
```

## 3. Check the route on each stopped station

```bash
sudo ip -n fart -br addr
sudo ip -n fart tuntap show
sudo ip -n fart route get "$PEER"
sudo ip -n fart route show default
```

Check the owner of `radio0` against `id -u`. Before the daemon connects, `DOWN`, `NO-CARRIER` or `linkdown` can appear. The default route command should print nothing.

| PC | Expected route |
| --- | --- |
| A | `10.73.0.2 dev radio0 src 10.73.0.1` |
| B | `10.73.0.1 dev radio0 src 10.73.0.2` |

## 4. Start each stopped station with TX switched off

**Close the cage before this step.** Starting the daemon opens the TX hardware even with the operator switch off. Check the antenna connections first. Use one service per PC. Keep the cage closed while the services are running.

```bash
sudo systemd-run --unit=fart-lab --collect \
  --property=NetworkNamespacePath=/run/netns/fart \
  --property=Restart=no --property=LimitCORE=0 \
  --uid="$(id -un)" --working-directory="$RUN" \
  "$FD" "${options[@]}"
```

Wait for both daemons to finish starting. A cold B210 can take about 35 seconds. The transient services survive SSH disconnects and disappear after shutdown or reboot.

## 5. Both PCs • Check before transmitting

```bash
systemctl is-active fart-lab.service
sudo ip -n fart -br addr show dev radio0
sudo ip -n fart route get "$PEER"
fart_lab_ctl status | grep -E '^status\.(address|backend|backend_state|phy_profile|rf_center_hz)='
fart_lab_ctl status | grep -E '^status\.(network_id|tun|traffic|queue_len)='
fart_lab_ctl tx
fart_lab_ctl busy
fart_lab_ctl phy | grep -F 'phy.cca_busy='
fart_lab_ctl radio
```

Check **both** terminals before going further.

- The service is `active`, `radio0` is UP with the local IP, and the route matches step 3.
- Backend is `b210` on A and `bladerf` on B. Both show profile `1`, center `445925000`, network `0x6b71`, TUN `radio0` and traffic `off`.
- Expect `tx.enable=0` and `tx.active=0`. If resuming a station that still has TX enabled, turn it off on both PCs using step 8 and repeat these checks.
- Require `status.queue_len=0`. If any requests were queued while TX was off, stop their source. Keep TX off, stop the affected service with `sudo systemctl stop fart-lab.service`, then repeat steps 3–5 there to discard the old queue.
- Wait at least three seconds for `busy.state=clear`, `busy.carrier=0` and `phy.cca_busy=0`. If still busy or unknown, leave TX off. Check for activity in the enclosure.
- Run `fart_lab_ctl radio` twice. `radio.blocks` should increase. Stop for stream errors, clipping, dropped bursts or watchdog trips.

## 6. Enable both transmitters

With the enclosure closed and the checks passed, run this on **B first, then A**.

```bash
fart_lab_ctl tx on
fart_lab_ctl tx
```

Require `tx.enable=1` on **both**. An idle transmitter normally shows `tx.active=0`. If one station fails, turn the other one off. The static IPv4 maps let the stations reach each other with HELLO disabled. There is no need to wait for a neighbour announcement.

## 7. Ping the other computer

**From A, the B210 computer**, run

```bash
sudo ip netns exec fart ping -n -I radio0 -c 5 -W 3 -s 24 10.73.0.2
```

**From B, the bladeRF computer**, wait for A to finish, then run

```bash
sudo ip netns exec fart ping -n -I radio0 -c 5 -W 3 -s 24 10.73.0.1
```

Aim for five replies in each direction. The first clean single pings took about 220 ms. Run these checks on both PCs. To measure changes, save a reading before repeating the two pings.

```bash
fart_lab_ctl net | grep -E '^net\.tun_(rx|tx)_pkts='
fart_lab_ctl mac | grep -E '^mac\.(msdu_delivered|msdu_received|msdu_dropped|rx_ack|ack_timeout)='
fart_lab_ctl phy | grep -E '^phy\.crc_(ok|fail)='
fart_lab_ctl radio | grep -E '^radio\.(tx_bursts|tx_dropped|xruns|tx_wd_trips)='
```

Look for increases in delivery, receipt, valid CRC and ACK counters on each PC. A local TX count alone cannot confirm the peer heard it. Record the ping summary, especially packet loss. Compare counter changes because the daemon retains earlier counts.

## 8. Pause or finish on both PCs

**Pause while keeping the interfaces up.** First stop any continuous ping with Ctrl+C. Wait for the last reply and save the ping summary. If you leave ping running after disabling TX, requests will accumulate in the outbound queue. Run the following on **each** PC.

```bash
fart_lab_ctl tx off
fart_lab_ctl tx
fart_lab_ctl status | grep -F 'status.queue_len='
```

Confirm both `tx.enable=0` and `tx.active=0`. The services still own the radios. Resume at step 5 if the shells are still open.

**Finish and release the radios.** Before opening the cage, stop the services on **both** PCs. You can do this from a fresh terminal even if the control socket fails.

```bash
sudo systemctl stop fart-lab.service
systemctl is-active fart-lab.service
sudo ip netns pids fart
```

Expect `inactive` or a collected unit. Investigate any remaining PIDs before removing the namespace. For reuse, leave the namespace in place. After the last process releases `radio0`, it can show `NO-CARRIER` until the next start.

**Optional cleanup.** Only when the lab namespace is unused, run `sudo ip netns del fart` on each PC to remove it and its TUN. Skip this to keep the interfaces.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| Normal `ip addr` has no radio0 | Use `sudo ip -n fart -br addr`. Only the network commands and daemon need the namespace. |
| `fart_lab_ctl: command not found` | Repeat step 1 in Bash, including the function definition. |
| Unit already exists or cannot open the radio | Check `systemctl status fart-lab` and `pgrep -x fartd`. Avoid starting a second daemon. |
| Service exits or the socket never appears | Run `sudo journalctl -u fart-lab -n 50 --no-pager`. Check USB permissions, the board serial, UHD images, the bladeRF FPGA and the actual loaded library. |
| Wrong IP or TUN permission error | Recheck the account, TUN owner and step 3. Stop the service before repairing the lab namespace. |
| Ping times out | Check both TX switches, destination IP, fixed profile, network ID, frequency, antenna ports and `busy`. Look for CRCs on the receiver before changing gain. |
| CRCs rise but replies fail | Compare both MAC ACK and timeout counters and the two IP maps. Verify the matching timing settings. |
| `tx_late` rises | This counter includes scheduled lead and USB backlog. Check drops, overruns, watchdogs and peer ACKs separately. |

## Reference results from 14 December 2026

FART `feb68b7` used 445.925 MHz, fixed profile 1, digital level 0.20, 4 ms TX lead and 6.5 ms turnaround. Both peers included their lab label in every frame. Authentication, generated traffic, HELLO and FART IPv6 were off. The stations used the static IPv4 maps in the board configurations.

| Origin | Destination | One 24-byte echo | Receiver checks on both PCs |
| --- | --- | --- | --- |
| A | B | 222 ms | Two good CRCs, one received ACK, no ACK timeout |
| B | A | 221 ms | Two good CRCs, one received ACK, no ACK timeout |

At the first check after disabling TX, each daemon showed 92 acknowledged outbound packets, 92 inbound packets and zero MAC drops. The B210 counted one CRC failure and one ACK timeout. Both drivers reported zero TX drops, stream overruns and watchdog trips.

A continuous ping on A kept running with TX off. Its queue filled to 32 packets and the local queue recorded 178 drops while the TX burst count stayed at 185. Stopping both services cleared the queue and released the radios. Those later local drops do not measure RF loss. Use the bounded pings above and record their summaries before disabling TX.

This confirmed profile 1 between two modified peers. The other profiles, a physical stock peer and bridged Ethernet still need separate RF tests.
