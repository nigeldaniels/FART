# Native SDR transmission and FART compatibility

[Two-host procedure](TWO_HOST_TEST.md) · [Recorded results](tx-results.txt) · [Historical experiments](README.md)

**Experimental. Both example configurations start unarmed.** The
[B210](b210-sdr-rx-results.txt) and [bladeRF](tx-results.txt) passed
unarmed profile sweeps on the same PC in separate sessions. The new
transmitters have been exercised in software. Physical burst delivery, turnaround and stock radio
interoperability remain open. Do not connect a transmitter directly to a
receiver or enable TX on the present unconnected bench.

## What runs in the daemon

Enable one or both CMake options `FART_PLATFORM_B210` and
`FART_PLATFORM_BLADERF`. Both default to OFF. Each registers two backends.
The existing `b210-rx` and `bladerf-rx` remain dedicated profile 8 receivers.
Use [b210.ini](b210.ini) or [bladerf.ini](bladerf.ini) for the new code.

| Backend | Driver and channel | Device rate | Profiles 1–6 | Profiles 7–13 |
|---|---|---:|---:|---:|
| `b210` | UHD, channel 0, RX2 and TX/RX | 250 kS/s | 4× | 1× |
| `bladerf` | libbladeRF 2.6.0, channel 0, RX1 and TX1 | 1 MS/s | 16× | 4× |

The factors are samples at the USB interface per complex modem sample. The
station receives 64 samples at 62.5 kS/s or 256 at 250 kS/s every 1.024 ms.
Use the fixed device `radio_rate` in the templates and leave `block_len`
automatic. Switching modem rate drains the raw backlog, resets the FIRs and
restarts the local index. No custom radio firmware is required.

[The backend](../../platform/sdr/backend.c) supplies a radio to the existing
station. FART still handles modulation, decoding, addressing, MAC timing,
retransmission, authentication, role selection and TUN networking. Ethernet
is optional GRETAP over IP. There is no additional on-air wrapper.
The two example stations are isolated peers with signing off. Configure
real identities, keys and the same authentication policy before deployment.
The tests here establish bidirectional peer operation. They do not qualify
all role, security, rate adaptation, HARQ or impairment combinations.

## Timing and failure handling

1. [The stream](../../platform/sdr/stream.c) starts capture on first poll.
   A worker checks consecutive hardware ticks and queues up to 32 raw blocks.
   A timestamp gap, full queue or failed read ends this stream.
2. The station hands over a complete waveform or ordered parts. The first
   part reserves a future device time based on the last RX block, the current
   device clock, the lead time and both filter delays. The reported shift
   is in modem samples. The stock MAC and station use it for completion.
3. The first active block commits that reservation once. A worker interpolates,
   scales, optionally conjugates, bounds the I/Q components and flushes the
   filters. Later active blocks only account for duration. A pre-commit idle
   response cancels the reservation. A committed USB transfer cannot be
   recalled reliably. Interrupting it mid-burst stops the stream.
4. RX keeps running. Blocks overlapping local TX or its guard are blanked.
   A subsequent burst may be scheduled during the guard if it will start
   beyond the guard. The worker rejects elapsed deadlines. No fallback sends
   a late burst immediately.
5. The [UHD adapter](../../platform/b210/duplex.c) uses a 32 MHz clock,
   the timestamp on the first packet, partial-write handling, a separate
   end-of-burst and an asynchronous burst acknowledgement. The
   [bladeRF adapter](../../platform/bladerf/duplex.c) brackets TX time
   with RX timestamps, checks the tightest interval and uses timed Q11
   metadata. It checks gain after module enable because the inactive RX
   reported the previous gain on the bench. libbladeRF 2.6.0 does not
   report TX underruns through the metadata status bit. A successful
   submission alone cannot prove RF delivery. Check the remote CRC and ACK.

The templates use 2,000 µs lead and 500 µs RX guard. The MAC uses the
[stock Raspberry Pi timing](../../platform/rpi-sx1255/configs/fartd.ini),
including the per-profile retransmission latency. The lead is an initial
test value. USB backlog, RF settling, hardware clocks and host load must
be measured on both computers. Changing the on-air protocol or making
special timeout changes at the stock peer would invalidate a compatibility run.

Use `fartctl radio` to record blocks, blanking, TX submissions, drops,
watchdog refusals and stream errors. `tx_late` counts positive scheduled
displacement, including intentional lead. Use `status` for the short
backend state (error, queue high-water mark, clipping, gaps, TX errors and
maximum displacement in µs). Correlate with `phy`, `mac`, `timing` and
`net`. A failed reservation can terminate the daemon on its next active
block. Correct the cause before restarting. The software duration limit
is not an independent hardware power cutoff. SX1255-specific calibration,
helper, PA and sleep settings are unsupported.

## Repeat the offline tests

For TCP and UDP over IPv4, IPv6 and bridged Ethernet, see the
[application tests against original FART](APPLICATIONS.md). They cover
all 13 profiles and include a separate cold bridge startup check.

Use a dual-driver build from [the build procedure](TWO_HOST_TEST.md).
Full Python test discovery needs the original experiment logs for replay.
The two-host archive omits those logs. In that archive, use
`python3 -B experiments/sdr-link/test_qualify_sdr_rx.py` for the
standalone receiver checks in place of the discovery command.
From the project root with `B` set to the absolute build directory, run

```sh
ctest --test-dir "$B" --output-on-failure -R '^(sdr_|radio_sdr|radio_b210|radio_bladerf|bladerf_|b210_)'
python3 -B experiments/sdr-link/sdr_ping.py "$B"
(cd experiments/sdr-link && python3 -B -m unittest discover -p 'test_*.py')
```

- The configuration tests exercise both templates across every profile and
  reject invalid rates, channel arguments and attempts to start unarmed TX.
- Each native `test_duplex.c` links driver stubs. The bladeRF test checks
  metadata flags, timestamp offset, conversion, gain limits and cleanup.
  The B210 test forces partial packets, missing acknowledgements, late
  metadata, underflow, zero progress and mismatched rate.
- [test_stream.c](../../platform/sdr/test_stream.c) sends 96 and 1,500
  byte payloads across both rates on profiles 1–13 and verifies the
  decoded CRC, bytes and single delivery. It injects faults, including
  timestamp gaps, clock overruns, cancellation and driver errors.
- [interop.py](interop.py) connects two actual daemon processes via
  [virtual_device.c](virtual_device.c) and `fart-channeld`. The separate
  `fart-sdr-station` test binary supplies the two device entry points at
  link time. Only samples taken from the timed TX worker reach the other
  station. The virtual clock waits for the worker. This tests framing and
  scheduling in sample time and cannot measure USB deadline reliability.
- [sdr_ping.py](sdr_ping.py) uses that same test executable with two
  isolated Linux network namespaces. Run as an ordinary user with user
  namespaces enabled, TUN, iproute2, iputils, util-linux, bridge and GRETAP
  support. It configures IPv4 inside the namespaces because the daemon's
  queue-length ioctl may need extra privileges. It checks routes, three
  packet sizes, bridged ARP and ICMP, radio counters and a negative control
  with one transmitter disabled. No physical NIC joins either bridge.

To compare with the unmodified source revision, use a fresh temporary tree
from the local Git object database. The test adds a stock virtual station
with the hardware MAC timing, same network and profile. The virtual
backend's default zero turnaround failed the initial comparison. A stock
narrow profile requires the 250 kS/s medium, since the stock virtual
receiver permits at most 8× decimation. The simulated bladeRF repeats
each of those samples four times and selects every fourth TX sample.
All other pairings use a 1 MS/s medium.

```sh
W=$(mktemp -d)
mkdir "$W/stock"
git archive a0635f5 | tar -xf - -C "$W/stock"
cmake -S "$W/stock" -B "$W/ref" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build "$W/ref" -j4 --target fartd
python3 -B experiments/sdr-link/interop.py "$B" --stock "$W/ref/src/daemon/fartd"
```

There are 39 rows. Each must have nonzero deliveries and acknowledgements in
both directions, successful process exits, simulated TX submissions, zero
rejections and zero stream faults. Inspect the counts for lost messages.
Use `--profiles 1 8 13` for a short run.
