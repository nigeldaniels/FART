# Two Linux computers, B210 and bladeRF 2.0 micro

**The current bench is ready for steps 1–3 only.** There are no antennas
or verified attenuated paths. Leave the RF ports disconnected for the
receive checks. The example carrier and gain values confer no authorization
to transmit. [Offline results](tx-results.txt) and [test design](TRANSMIT.md)
explain what has been verified.

| Setting | Host A | Host B |
|---|---|---|
| Radio | B210 | bladeRF 2.0 micro |
| Backend | b210 | bladerf |
| Radio port selection | channel 0, RX2 and TX/RX | channel 0, RX1 and TX1 |
| Station address | 1 | 2 |
| IPv4 | 10.73.0.1/24 | 10.73.0.2/24 |
| Peer | 10.73.0.2 | 10.73.0.1 |
| First profile | 8 | 8 |

## 1. Use the same source on both hosts

The new files are in the working tree. A clone of the original revision
alone lacks them. To prepare a local source archive from the repository root
with the two test summaries and without private Codex settings or historical
capture logs, run the following. Copy the archive by your usual trusted method and compare
its SHA-256 on both hosts. Extract into a **new empty directory** on host B.

```sh
OUT=$(mktemp -d)
git ls-files -z --cached --others --exclude-standard -- . \
  ':!.codex' ':!.idea' ':!AGENTS.md' ':!experiments/**/*.txt' |
  tar --null -T - -czf "$OUT/fart-sdr.tar.gz" \
    experiments/sdr-link/tx-results.txt experiments/sdr-link/b210-sdr-rx-results.txt
sha256sum "$OUT/fart-sdr.tar.gz"
```

## 2. Build and check configuration

Use Linux with a C11 compiler, CMake, Python 3, the project's normal build
dependencies, one accessible USB 3 radio per host and matching device
drivers. The build may fetch the LDPC specification if it is not cached.
Run commands from the source root. Choose the appropriate block.

**A** needs [UHD and the B210 images](../../platform/b210/README.md).

```sh
BOARD=b210
LOCAL=10.73.0.1
PEER=10.73.0.2
SIDE=1
B=$(mktemp -d)
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DFART_PLATFORM_B210=ON
```

**B** needs matching libbladeRF 2.6.0 headers and runtime and a configured
FPGA. If the system package is a different version, follow the
[local library build](../../platform/bladerf/README.md) and supply both
`BLADERF_INCLUDE_DIR` and `BLADERF_LIBRARY` to CMake.

```sh
BOARD=bladerf
LOCAL=10.73.0.2
PEER=10.73.0.1
SIDE=2
B=$(mktemp -d)
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DFART_PLATFORM_BLADERF=ON
```

On **both** hosts run the following in the same shell. For a separate
offline simulation build enable both CMake options together on one machine
with both SDKs. Use that build with [the offline tests](TRANSMIT.md).

```sh
cmake --build "$B" -j4
FD="$B/src/daemon/fartd"
CTL="$B/tools/fartctl/fartctl"
INI="$PWD/experiments/sdr-link/$BOARD.ini"
RUN=$(mktemp -d)
SOCK="$RUN/fartd.ctl"
ldd "$FD" | grep -E 'uhd|bladeRF|not found'
ctest --test-dir "$B" -R '^(sdr_|radio_sdr|radio_b210|radio_bladerf|bladerf_|b210_)' --output-on-failure
"$FD" --check-config -c "$INI"
```

Check for missing libraries, driver version errors and failed tests. Stop on
any such error. `--check-config` validates syntax without opening a device.

## 3. Check each receiver without a peer

Use the ordinary account that has USB access. Leave all RF ports disconnected.
On each PC, run the [receiver check](qualify_sdr_rx.py) from the source root
with the variables from step 2. If several matching boards are attached,
add `--serial FULL_SERIAL` after `"$BOARD"`. Allow about two minutes.

```sh
python3 -B experiments/sdr-link/qualify_sdr_rx.py "$B" "$BOARD" >"$RUN/receive.log" 2>&1
result=$?
cat "$RUN/receive.log"
printf 'Receiver check exit code %s, log %s\n' "$result" "$RUN/receive.log"
```

Require exit code 0 and a final `PASS` line. On failure, keep the log and
stop here. Each launch clears the TX device, disables TX, test traffic
and TUN, and uses its own private control socket. The checker allows 35 s
for startup because a cold B210 can load both UHD images.

1. The sweep selects all 13 profiles and returns to 8. It checks profile
   readback, the fixed radio rate, the modem rate and block length, and
   increasing block counts. This exercises live changes in both directions
   between 62.5 and 250 kS/s.
2. Separate launches on 8 and 1 each have to deliver at least 31,250 new
   blocks, or 32 seconds of samples. This tests both rates without profile
   changes masking a stalled stream.
3. All three launches must report `armed=0`, no TX activity, no stream
   faults and clean shutdown. In `state`, `q` gives the largest RX queue
   occupancy in blocks. The `radio.active` field names an activity policy.
   Use the `tx` command for actual transmitter state.

Compare with the [B210 measurements and manual commands](b210-sdr-rx-results.txt)
and the [earlier bladeRF sweep](tx-results.txt). These checks establish
local reception only. **Stop here on the current bench.**

## 4. Establish a safe RF setup before arming

**Never use a bare coax cable from TX to RX. Never arm the present setup.**
The [Ettus B2x0 manual](https://files.ettus.com/manual/page_usrp_b200.html)
specifies at least 30 dB of loopback attenuation and a maximum RF input
of −15 dBm. Those constraints alone do not establish a safe mixed-radio
setup. Verify the applicable Nuand limits for the exact board revision
as well.

Have an RF-qualified operator verify both paths separately with suitable
50 Ω loads, rated attenuators, cables and measurement equipment. The paths
are A TX/RX to B RX1 and B TX1 to A RX2. Establish worst-case source power
including startup, minimum loss at the test frequency, instrument and
receiver ratings, isolation and safety margin. Check actual power into
a load before attaching a receiver. Keep the radios powered down while
changing RF connections. Use only an authorized, controlled test setup.
USB connection, low gain and a small digital level do not qualify the path.

## 5. Prepare private configurations after step 4

Copy the appropriate INI to `$RUN/bench.ini` on each host. Keep the
repository examples unarmed. Set real callsigns, a common authorized
carrier, the correct full hardware serial and the independently established
gain and frequency limits. Keep `safety.tx_enable=no`. Use these field
formats, replacing every placeholder with a measured or approved value.

| Key | A | B |
|---|---|---|
| `radio.rx_device` | `SERIAL,0,RX2,RX_GAIN_DB` | `SERIAL,0,RX1,RX_GAIN_DB` |
| `radio.tx_device` | `arm,0,TX/RX,TX_GAIN_DB,LOW_HZ,HIGH_HZ` | `arm,0,TX1,TX_GAIN_DB,LOW_HZ,HIGH_HZ` |
| `radio.tx_level` | approved digital amplitude in (0,1] | same constraint |

Gain fields are integer driver settings. They do not specify dBm. Limits
must enclose the entire signal for the chosen profile. Use the same
network ID and compatible auth policies. Keep the test link isolated.
An arm string opens the TX hardware when the station starts, even with
the operator switch off. Treat that startup as potential RF activity.
To disarm completely stop the daemon and remove the arm string.

Start with one source into a measured load. Confirm frequency, power,
timing and spectral quality. Test one direction with the other station
unarmed and listening, then reverse. Inspect `neighbours`, `phy` and
`mac` for valid peer frames. Only proceed to both armed after both directions
pass. Start a fresh daemon for each changed configuration.

## 6. Verify bidirectional IP

Use dedicated test hosts with TUN and network administration permission.
Check first that `radio0` and the test subnets are unused. The following
runs the trusted local daemon under sudo to configure TUN. Keep the log,
process and control socket local. Run on both hosts, in the shell with the
variables from step 2.

```sh
"$FD" --check-config -c "$RUN/bench.ini"
sudo "$FD" -c "$RUN/bench.ini" -o control.socket="$SOCK" >"$RUN/link.log" 2>&1 &
PID=$!
```

Once both have started, define this shell function on each host and inspect
the state before enabling traffic.

```sh
fart_control() { sudo "$CTL" -s "$SOCK" "$@"; }
fart_control status
fart_control tx
fart_control timing
ip -br address show dev radio0
ip route get "$PEER"
```

Require the route via `radio0`. With the verified setup still in place
enable both stations using `fart_control tx on`. Automatic control frames
can start immediately. Wait until `fart_control neighbours` shows the
expected partner. Run the following on A, then B.

```sh
for size in 55 56 1459; do
  ping -n -I radio0 -M do -c 10 -i 1 -W 4 -s "$size" "$PEER"
done
fart_control radio
fart_control phy
fart_control mac
fart_control net
```

Require 10/10 replies per size and direction, increasing ACK and delivery
counts, and no watchdog events, hardware errors or TX drops. On A disable
TX with `fart_control tx off` and confirm a new ping fails while both
daemons remain alive. Re-enable for remaining approved tests only.
For narrow profiles allow more time between large packets. Repeat with
matching profiles 1–13 and with a real stock peer when one is available.
Record timestamps, versions, gains, actual rates, retries, timeouts,
queue high-water marks and both logs for every run. Stop on unexpected
power, clipping, a missed deadline, a stream fault or repeated ACK failure.

## 7. Optional isolated Ethernet test

After routed ping passes, verify that `gt`, `brtest` and 192.0.2.0/24 are
unused. Run on each host. Keep the management LAN off this bridge.

```sh
sudo ip link add gt type gretap local "$LOCAL" remote "$PEER" dev radio0
sudo ip link add brtest type bridge
sudo ip link set gt mtu 1400 master brtest up
sudo ip link set brtest mtu 1400 up
sudo ip address add "192.0.2.$SIDE/24" dev brtest
```

Once both bridges exist, run on each host.

```sh
ping -I brtest -M do -s 1372 -c 3 -W 4 "192.0.2.$((3-SIDE))"
ip neigh show dev brtest
```

Expect three replies and a resolved Ethernet neighbour. Remove only
the devices created by this test with `sudo ip link delete gt` and
`sudo ip link delete brtest`. On each station finish with

```sh
fart_control tx off
fart_control quit
wait "$PID"
```

Confirm both processes exited. Retain the logs and secure or remove the
private armed configurations. The unarmed files in this directory remain
the starting point for the next session.
