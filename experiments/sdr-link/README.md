# FART Ethernet between a USRP B210 and a bladeRF 2.0 micro

## Start here

| Goal | Guide |
|---|---|
| Check one physical receiver with TX disabled | [Two-host procedure, steps 1–3](TWO_HOST_TEST.md) |
| Test timed bursts and compare all 13 profiles with stock software | [Offline interoperability](TRANSMIT.md) |
| Verify IPv4, IPv6, TCP and UDP on TUN and a GRETAP bridge | [Application tests](APPLICATIONS.md) |

The runners use the [B210](../../platform/b210/configs/) and
[bladeRF](../../platform/bladerf/configs/) examples supplied with the drivers.
The saved transcripts retain the configuration names used during each run.
With testing enabled, [CMake](CMakeLists.txt) puts the lab executables in
`experiments/sdr-link/` under the build directory.

## Earlier receiver and timing experiments

**All 60 pings returned over the [mixed-rate virtual link with delayed ACKs](#mixed-rate-ping-with-a-12-ms-response-interval).** Two virtual stations also [recovered from a lost ACK](#two-virtual-stations-with-delayed-acks) in both directions. Physical transmission and two-radio ping remain untested.

**Both physical receivers now run inside `fartd`.** The [B210](#native-b210-receive-backend) and the [bladeRF 2.0 micro](#native-bladerf-receive-backend) each passed three consecutive 32-second receive runs on profile 8, tested one at a time. The [live decoder load test](#decoder-load-on-a-live-receiver) verified all 1,536 digitally injected payloads on each receiver. The [two-host ping](#direct-icmp-with-different-sample-rates) and [Ethernet bridging](#ethernet-across-two-fart-stations) results use a simulated link. The [ACK test](#acknowledgements-with-a-live-receive-clock) verified 1,536 software replies per receiver and another 1,536 on a B210 repeat. The [timing analysis](#how-much-time-is-left-for-a-transmitter) shows why collecting three reply blocks before scheduling a transmission leaves little margin in this experiment. The [timed ACK queue](#timed-ack-queue-with-hardware-tx-disabled) checked 1,536 more complete ACK waveforms per receiver. With 1 ms of assumed lead, [separate delays for short and long frames](#comparing-ack-start-times-across-both-receivers) fit both sets of measurements.

The [development roadmap](ROADMAP.md) records the original plan at revision `a0635f5`. Phases 3 and 4 added native libbladeRF and UHD receivers. Both now use the same [pollable queue](../../platform/rx_queue.c) to deliver 256 modem samples per 1.024 ms. Each driver checks its own metadata. The bladeRF path also filters and decimates by four. The earlier experiments below used the original daemons.

[Backend registration](../../CMakeLists.txt) · [Backend contract](../../src/daemon/backend.h) · [Sample clock](../../include/fart/iq.h) · [Radio operations](../../src/radio/radio_internal.h)

## Two virtual stations with delayed ACKs

**FART's existing response timer worked with both virtual radio rates.** On December 13, 2026, the stations exchanged 60 pings over the mixed-rate software link with `mac.sifs_us=12000`. All 60 returned. The sender and receiver also handled one lost ACK for each direction and frame size in a separate test. Both tests used the ordinary `fartd` executable built with both native receivers available. Neither opened a physical radio.

### Reproduce the tests

Use the [Linux build and network prerequisites](#reproduce-the-earlier-experiments) and run from the repository root. The peer test needs Python 3 and NumPy. The two ping commands also need SciPy, TUN and network namespaces. They create temporary networks on one computer.

```sh
TEST=experiments/sdr-link
python3 -B "$TEST/qualify_peer_ack.py" "$BUILD/src/daemon/fartd"
python3 -B -m unittest discover -s "$TEST" -p 'test_qualify*.py' -v
unshare -Urn -- /usr/bin/python3 -B "$TEST/ethernet_sim.py" --build "$BUILD" --mixed-ping
unshare -Urn -- /usr/bin/python3 -B "$TEST/ethernet_sim.py" --build "$BUILD" --mixed-ack
```

### How the sender handles late and missing ACKs

The [peer test](qualify_peer_ack.py) starts a fresh pair of daemons per trial. Both run profile 8 at the common modem rate of 250 kS/s in 256-sample blocks. The [virtual channel](../../include/fart/chan_proto.h) exchanges complex samples in lockstep with seeded noise at −75 dBFS and 40 dB of path loss. Each station's own active TX blocks mute its reception. Sample indices set the timing, so host scheduling can slow down a run without moving a deadline.

The sender queues one unicast test message. Its 83 or 1,487 bytes plus the 13-byte MAC header give a 96 or 1,500-byte DATA frame. HELLO, aggregation and TUN are off to isolate DATA and ACK bursts. Each ACK comes from the peer's own decoder, MAC and modulator. The runner checks airtime, padding, CRCs, sample continuity, ACK matching, retry counts and delivery of one intact message. It reads the sender's [timeout counter](../../src/daemon/ctl_fields.def) one block before the deadline and at the first tick on or after it. The deadline runs from the exclusive end of DATA, before block padding.

| Case | What changes | ACK start after DATA, short / long | Sender timeout | Result without deliberate loss |
|---|---|---:|---:|---|
| `baseline` | Default virtual timing | 0.888 / 0.176 ms | 8.192 ms | First attempt succeeds |
| `late` | Channel shifts ACK arrival to the [candidate times](#comparing-ack-start-times-across-both-receivers) | 8 / 12 ms | 8.192 ms | Three timeouts and sender failure |
| `budget` | Same shift with `mac.phy_rx_latency_us=12000` on both stations | 8 / 12 ms | 31.744 ms | First attempt succeeds |
| `sifs` | Both MACs use `mac.sifs_us=12000` with no channel shift or extra receive latency | 12.152 / 12.464 ms | 20.480 ms | First attempt succeeds |

The ACK waveform lasts **2.584 ms**. Even the 8 ms start leaves only 0.192 ms until the default deadline. For short DATA, all three ACKs arrived too late to match. For long DATA, the sender was already retransmitting when one ACK arrived, so its receiver was muted for that entire ACK. The other two counted as unexpected. The channel shifts arrival at the sender only. The responder's own TX and blanking stay at their original times in the shifted cases.

The `budget` setting changes the MAC's receive latency allowance. The `sifs` setting makes the MAC wait a minimum time before starting the reply, which then starts on a block boundary. The two settings were tested separately. A fixed 12 ms wait works here because the sender waits for the reply. It would overlap the following DATA after short frames in the earlier fixed injection schedule.

For each of `budget` and `sifs`, the runner also removes complete ACK waveforms from the return channel.

- **First ACK lost** (`-one`). The sender times out once, retries once and accepts the second ACK. The receiver discards one duplicate.
- **Every ACK lost** (`-all`). With the test retry limit set to two, three timeouts cause one sender failure. The receiver discards two duplicates. A sender failure can occur even though the receiver already delivered the payload.

All [32 trials](peer-ack-results.txt) matched their expected outcomes across two sizes and two directions. A second run produced identical output. A PASS on a negative control means the expected failure occurred. In the log, `lost` counts intentionally suppressed ACKs, `blanked` counts ACKs hidden by the sender's own transmission, and `delivered` counts intact receiver messages. The [channel unit tests](test_qualify_peer_ack.py) check exact sample placement, whole-burst loss, receive blanking and rejection of malformed blocks, impossible timing, bad padding and incorrect timeout ticks.

### Mixed-rate ping with a 12 ms response interval

The [ping runner](ethernet_sim.py) uses the [mixed-rate channel](mixed_medium.py) with A at 250 kS/s and B at 1 MS/s. Both modems use profile 8. The `--mixed-ack` mode sets the same 12 ms minimum response interval on both stations and disables aggregation. It checks the routes and binds each ping to `radio0` with IP fragmentation disabled. Adding 20 IPv4, 8 ICMP and 13 MAC header bytes to 55 and 1,459 bytes gives the DATA lengths from the peer test. The 56-byte echo payload repeats the earlier ping size.

| Echo payload | Replies A to B / B to A | Mean round trip from A / B |
|---|---:|---:|
| 55 bytes | 10/10 and 10/10 | 42.755 / 42.317 ms |
| 56 bytes | 10/10 and 10/10 | 42.880 / 41.688 ms |
| 1,459 bytes | 10/10 and 10/10 | 204.080 / 203.242 ms |

The [delayed run](mixed-ack-ping-results.txt) recorded 60 acknowledged DATA frames and 60 received messages per station. Each station sent 30 requests and 30 replies. Both reported zero retries, timeouts and duplicates. The [ordinary mixed-rate control](mixed-ack-baseline.txt) returned 10/10 each way with 56-byte payloads averaging 25.836 / 25.490 ms. The modes also differ in aggregation settings and run length.

These tests establish software timing and delivery. A delayed MAC response can also postpone when the waveform becomes available to a driver. The 12 ms interval therefore cannot be counted as 12 ms of USB submission time. The tests share one virtual clock and leave device scheduling, actual RF turnaround and independent clock drift unmeasured.

## Timed ACK queue with hardware TX disabled

Phase 5 asks when the complete ACK could enter a driver's queue. It also checks whether the ACK could fit before the next DATA in this particular experiment. The station runs the original FART decoder, MAC and modulator. The only hardware process opens a single native receiver. No TX stream or RF loopback is involved.

### Run the timed ACK test

Use the same build as the [ACK test](#reproduce-the-ack-test) with either receiver or both enabled. The extra executable uses a linker supporting GNU `--wrap`. Run from the repository root. Leave the RF ports disconnected.

```sh
cmake --build "$BUILD" --target fart-rx-load -j4
ctest --test-dir "$BUILD" -R '^radio_rx_(load|ack|ack_queue|timed_ack)$' --output-on-failure
python3 -B -m unittest discover -s experiments/sdr-link -p 'test_qualify*.py' -v
BENCH="$BUILD/experiments/sdr-link/fart-rx-load"
STATION="$BUILD/experiments/sdr-link/fart-ack-station"
python3 -B experiments/sdr-link/qualify_ack.py "$BENCH" "$STATION" offline --timed
```

For a live measurement, run just the line for the connected board. Each command makes three independent 32-second captures. Append `--serial FULL_SERIAL` to identify one board.

```sh
python3 -B experiments/sdr-link/qualify_ack.py "$BENCH" "$STATION" b210 --timed
python3 -B experiments/sdr-link/qualify_ack.py "$BENCH" "$STATION" bladerf --timed
```

### What each check establishes

- **Capture at the radio interface.** The [test station](ack_capture.c) intercepts [the station's burst call](../../src/daemon/station.c) after modulation. It accepts one complete 646-sample ACK, copies it with zero padding to 768 samples and timestamps the copy using the host monotonic clock. A [private record](ack_capture.h) goes to the bench over a second Unix socket. The wrapper returns the same zero delay as the virtual backend. The normal `fartd` executable and native drivers keep their original behavior.
- **Compare and decode.** The [bench](rx_load.c) checks that the start equals the end of the triggering virtual block and that the timestamp falls between entering that block and receiving the first active response. It checks all three blocks byte for byte, including the padding. The original [ACK replay and receiver checks](#what-the-tests-check) still apply. The [runner](qualify_ack.py) also rejects leftover records.
- **Offline controls.** The [offline run](offline-timed-ack-results.txt) compared and decoded 16 ACKs, then observed zero handoffs or replies at address 3. Offline mode has no device clock, so it omits the deadline sweep. As a separate [missing capture test](offline-missing-handoff.txt), using `"$BUILD/src/daemon/fartd"` in place of `"$STATION"` with `offline --timed` failed on the first active block as expected. This rules out silently accepting ordinary block replies as early submissions.
- **Deadline boundaries.** The [queue test](test_ack_queue.c) checks acceptance at the exact lead and finish limits, release at the end of a reservation, rejection one microsecond late or one sample too long, and preservation of an existing reservation. The [Python tests](test_qualify_ack.py) check socket selection, reject missing handoffs and damage model settings and counts to exercise the verifier.

### Timing assumptions

`end_to_submit_us` measures time from the projected end of the injected DATA to the completed copy. It includes the host's RX path and processing up to that point. The estimate inherits [device clock uncertainty](#how-to-read-the-timing). The paired intervals `submit_to_first_us` and `submit_to_last_us` run from that copy to receipt of the first and third virtual blocks. These differences use the same monotonic clock and include the extra local socket work.

After closing the receiver, the [one-slot queue](ack_queue.h) replays the measured offsets in frame order against the known sample schedule. Each delay starts a fresh queue for each method. `burst` uses the completed copy. `last` waits for all three virtual blocks. The model reserves 3.072 ms, assumes 1 ms of lead and allows zero time to switch back to receive. For the last frame it extends the same pair spacing to the next nominal DATA start.

1. Count an overlap if the padded ACK would extend into the next DATA.
2. Otherwise count a late submission if readiness plus lead exceeds the target start.
3. Count a busy slot if the previous reservation still occupies it at submission. Otherwise accept and hold through the end of this ACK.

Each ACK gets one outcome per method and delay. A successful capture can still show missed deadlines. The simulation leaves station timing and blanking unchanged. It does not measure USB transmission, device scheduling, RF switching, a peer's timeout or independent clock drift.

### B210 timed ACK measurements on December 13, 2026

The [B210 transcript](b210-timed-ack-results.txt) records 1,536 matching handoffs and ACK decodes across three runs. All 93,750 receive blocks got idle responses. There were zero hardware TX requests, stream faults, gaps, bad CRCs or header errors. Peak receive queue use was four of 32 blocks in each run.

The first two timing columns show **median / 99th percentile / maximum** in microseconds from DATA end to the completed ACK copy. The next two show the median additional wait for the last virtual block, computed per ACK. Each series contains 256 frames.

| Run | Handoff, 96 B | Handoff, 1,500 B | Wait, 96 B | Wait, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|
| 1 | 1274 / 1973 / 2107 | 3137 / 4747 / 4887 | 1823 | 572 | 540 |
| 2 | 1226 / 1968 / 1997 | 3159 / 4519 / 4910 | 1820 | 562 | 641 |
| 3 | 1280 / 1960 / 2102 | 3152 / 4802 / 5008 | 1814 | 548 | 673 |

The copy also preceded receipt of the **first** virtual block in every case. The median difference was 91–96 µs for short frames and 117–125 µs for long frames.

| Simulated start after DATA | Late with burst | Late with last block | Overlaps per method |
|---|---:|---:|---:|
| 4 ms | 482 | 1,132 | 0 |
| 6 ms | 1 | 26 | 0 |
| 8, 9, 9.6 and 9.624 ms, each | 0 | 0 | 0 |
| 10 and 12 ms, each | 0 | 0 | 768 |

Each delay used all 1,536 frames. Neither method encountered a busy queue. The lone burst miss at 6 ms was **8 µs** beyond the modeled deadline, much smaller than half the longest clock query (336.5 µs). At 8 ms the slowest handoff left 1.992 ms after the assumed lead, and the shortest DATA gap left 1.624 ms after the padded ACK. At 9.624 ms that second margin vanishes. At 10 and 12 ms every short frame would conflict with the following DATA.

### bladeRF timed ACK measurements on December 13, 2026

The [bladeRF transcript](bladerf-timed-ack-results.txt) records three 32-second captures using RX0 at 1 MS/s with libbladeRF 2.6.0. The test used the same executables and DATA schedule as the B210. We granted the session user access to just the attached bladeRF USB device for the test and restored its original permissions afterward.

All **1,536 ACKs** matched the captured copies and decoded correctly. All 93,750 receive blocks got idle responses. There were zero stream faults, sample gaps, hardware TX requests, failed CRCs or header errors. The receive queue peaked at six, seven and five of 32 blocks. Times below are in microseconds with the same percentiles as in the B210 table.

| Run | Handoff, 96 B | Handoff, 1,500 B | Wait, 96 B | Wait, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|
| 1 | 3816 / 5671 / 5836 | 5733 / 7946 / 8476 | 2960 | 704 | 864 |
| 2 | 3799 / 5893 / 6202 | 5507 / 8416 / 8821 | 2830 | 734 | 1053 |
| 3 | 3775 / 5884 / 5943 | 5705 / 7824 / 8891 | 2956 | 766 | 870 |

| Simulated start after DATA | Late with burst | Late with last block | Overlaps per method |
|---|---:|---:|---:|
| 4 ms | 1,340 | 1,536 | 0 |
| 6 ms | 638 | 1,385 | 0 |
| 8 ms | 94 | 313 | 0 |
| 9 ms | 7 | 30 | 0 |
| 9.6 ms | 3 | 11 | 0 |
| 9.624 ms | 3 | 10 | 0 |
| 10 ms | 0 | 6 | 768 |
| 12 ms | 0 | 0 | 768 |

Each delay used all 1,536 frames. Neither method encountered a busy queue. At 8 ms the completed copy cut the bladeRF late count from 313 to 94. The B210 had zero late ACKs at 8 ms. Much of the difference was already present on receive. Median estimated block age at delivery ranged from 2.924 to 2.944 ms on the bladeRF and 0.272 to 0.310 ms on the B210.

### Comparing ACK start times across both receivers

**No single delay covered every measured frame with 1 ms of lead and the fixed DATA schedule.** At 9.624 ms the bladeRF missed three simulated deadlines after long frames. A later start would overlap the next DATA after every short frame. The injected sender follows a fixed timetable even when a reply would still be in progress.

Run the [offline calculator](ack_budget.py) from the repository root. With `--timed` it checks both timed transcripts, including all six handoff counts and the original queue sweeps. It uses the slowest complete copy for each size and board, adds the assumed lead and rounds up to a 4 µs sample. For the upper limit it subtracts the padded ACK and any return guard from the available gap and rounds down. Changing the assumptions recalculates the bounds. The counts above always refer to the original sweep.

```sh
python3 -B experiments/sdr-link/ack_budget.py --timed
python3 -B experiments/sdr-link/ack_budget.py --timed --lead-us 733
python3 -B experiments/sdr-link/ack_budget.py --timed --guard-us 1000
```

| DATA | Earliest B210 | Earliest bladeRF | Latest on either | Shared range with an extra 1 ms to return to RX |
|---|---:|---:|---:|---:|
| 96 bytes | 3.108 ms | 7.204 ms | 9.624 ms | 7.204–8.624 ms |
| 1,500 bytes | 6.008 ms | 9.892 ms | 13.956 ms | 9.892–12.956 ms |

The table assumes 1 ms of lead. Only the last column includes a return guard. Without that guard, the common lower bound exceeds the upper bound by **268 µs**. The slowest copy took an estimated 8,891 µs, so a lead of 733 µs would leave exactly one start time and 734 µs would leave none. Half the longest bladeRF clock query was 526.5 µs, larger than the shortfall. Clock drift adds uncertainty. These projections cannot establish a hardware deadline.

**8 ms after 96 bytes and 12 ms after 1,500 bytes** fit both sets of observations even with the extra 1 ms return guard. The [regression tests](test_qualify_ack_budget.py) check both candidates, rounding at the boundaries and rejection of incomplete or inconsistent captures. These are two example lengths. The [two-station experiment](#two-virtual-stations-with-delayed-acks) tests those delays and a fixed response interval with a sender that waits for the ACK.

## Acknowledgements with a live receive clock

This test checks how long it takes a FART station to answer a unicast DATA frame while the host keeps up with USB. It exercises the real decoder, MAC and modulator. The [runner](qualify_ack.py) starts `fartd` with the virtual backend on a private Unix socket. The [C experiment](rx_load.c) is the only process that opens a board. It accepts samples from the native receive queue and always returns an idle response to that queue. The daemon has no TUN, control socket or RF helper. Leave the RF ports disconnected.

### Reproduce the ACK test

Use a [bladeRF build](../../platform/bladerf/README.md) or [B210 build](../../platform/b210/README.md) with `BUILD_TESTING=ON`. A build with both receivers enabled also works. Run from the repository root. The CTests and log replay need no board.

```sh
cmake --build "$BUILD" --target fart-rx-load -j4
ctest --test-dir "$BUILD" -R '^radio_rx_(load|ack)$' --output-on-failure
python3 -B -m unittest discover -s experiments/sdr-link -p 'test_qualify*.py' -v
```

For a live run choose the attached board. Use `--serial FULL_SERIAL` if necessary. The runner opens one receiver three times and stops at the first failure.

```sh
BENCH="$BUILD/experiments/sdr-link/fart-rx-load"
FD="$BUILD/src/daemon/fartd"
python3 -B experiments/sdr-link/qualify_ack.py "$BENCH" "$FD" bladerf
python3 -B experiments/sdr-link/qualify_ack.py "$BENCH" "$FD" b210
```

### What the tests check

- **Offline controls** use seeded noise and 16 DATA frames sent to address 2. The station at address 2 must deliver all 16 and generate 16 matching ACKs. Repeating with the station at address 3 must yield 16 decoded frames, zero deliveries and zero replies. The runner checks the expected rejection (`bench_exit=1`) and the complete block counts. A startup failure cannot pass this control. See the [offline transcript](offline-ack-results.txt).
- **Live input** uses the [decoder load schedule](#decoder-load-on-a-live-receiver) with the same calibration, 12 dB target, block alignments and 0 or +500 Hz carrier offset. Now the 96 and 1,500 bytes include the 13-byte MAC DATA header. The remaining bytes carry one-way FART test messages from node 1 to node 2 on network `0x4d17`. There is no contention or sender waiting for a response. All known signals enter in software after USB and any decimation.
- **Response capture** follows the [virtual channel protocol](../../include/fart/chan_proto.h). Each active reply block blanks the next virtual input while physical capture continues. The test records the first and last blocks of each reply in memory. It closes the receiver before replaying the samples through a separate FART decoder. Each ACK must occupy three consecutive blocks in its own gap before the next DATA frame. The 13-byte profile 8 waveform lasts 646 samples (2.584 ms) with padding in the last block.
- **Acceptance** requires 512 matching ACKs per run, 128 per size and offset combination. The replay checks CRC, profile, frame type, length, flags, network, reversed addresses, sequence and fragment, uniqueness and start within eight samples of the first active block. The daemon must also report 512 deliveries, 512 responses and zero bad frames. All 31,250 blocks must have idle hardware responses with no stream faults or TX requests. Timing has no pass threshold. The [log tests](test_qualify_ack.py) corrupt counts, timings, radio settings and stream health to verify rejection.

### How to read the timing

The virtual sample clock advances only when the station finishes a block. `virtual_ack_gap_us` measures the sample interval from DATA end to the start of the first reply block in that model. The live measurements use a different clock. They start at the known exclusive end of the injected waveform, projected into host monotonic time using the [receive queue](../../platform/rx_queue.c). The test keeps that projection for the whole reply. Half the longest device clock query gives a sense of uncertainty, with additional drift between queries.

- `end_to_first_ack_block_us` ends when the first active block returns over the socket. It includes USB receive buffering, waiting for samples, queueing, decoding, MAC processing, modulation and local socket scheduling.
- `end_to_last_ack_block_us` ends when the third block returns. It includes two further exchanges paced by the incoming blocks. The daemon may already have prepared the whole waveform before the first block arrived. Neither series measures a hardware submission deadline or on-air turnaround.

### bladeRF ACK measurements on December 13, 2026

The [three bladeRF runs](bladerf-ack-results.txt) verified 1,536 of 1,536 ACKs. Each run used RX0 with libbladeRF 2.6.0 at 1 MS/s and the shared 250 kS/s modem input. Across 93,750 blocks the queue reported no faults, gaps or hardware TX requests. The replay reported zero failed CRCs and zero header errors. The measured level was 11.82–12.15 dB above background.

Times are in microseconds with **median / 99th percentile / maximum** for each set of 256 observations.

| Run | Peak queue of 32 | Blocks over 1.024 ms | First, 96 B | Last, 96 B | First, 1,500 B | Last, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | 6 | 261 | 3873 / 5878 / 6968 | 5756 / 7597 / 7766 | 5834 / 8357 / 8916 | 6670 / 9015 / 9362 | 1260 |
| 2 | 7 | 263 | 3933 / 5908 / 6133 | 5818 / 7658 / 7752 | 5844 / 8350 / 8423 | 6743 / 8849 / 9133 | 876 |
| 3 | 6 | 256 | 3970 / 6214 / 6476 | 5754 / 7692 / 7764 | 5774 / 8270 / 8313 | 6687 / 8622 / 8754 | 974 |

The virtual gap ranged from 0 to 1.020 ms for both lengths in all three runs, while the first reply block reached the host after an estimated 1.267–6.968 ms for short frames and 2.857–8.916 ms for long frames. The largest clock query took 1.260 ms. The virtual channel can wait while the host catches up. A real transmitter needs a future start time that leaves enough time for processing, USB delivery and radio turnaround. These runs alone cannot establish how much lead time the transmitter requires.

### B210 ACK measurements on December 13, 2026

The [first attempt](b210-ack-timeout.txt) exceeded the original 45-second process timeout and produced no final counts. The kernel recorded the board disconnecting from USB 2 and reconnecting at SuperSpeed at 21:29:14, about three seconds after launch. The original runner allowed 13 seconds for all preparation, device initialization and replay around a 32-second capture. The partial log cannot establish exactly where the extra time went. The failed attempt is excluded from the comparison.

The [next three runs](b210-ack-results.txt) passed without any change to the test. UHD 4.6 reported USB 3 on every open, channel 0 on RX2, a 32 MHz master clock and 250 kS/s directly to the modem. The receiver delivered 93,750 blocks with 93,750 idle responses, no stream faults and zero hardware TX requests. All 1,536 ACKs matched with no gaps, bad CRCs or header errors. The measured injection level was 11.84–11.89 dB above background. The timing columns below use the same units and percentiles as the bladeRF table.

| Run | Peak queue of 32 | Blocks over 1.024 ms | First, 96 B | Last, 96 B | First, 1,500 B | Last, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | 4 | 265 | 1317 / 2109 / 2532 | 3066 / 3688 / 3821 | 3163 / 4555 / 4798 | 3562 / 5194 / 5430 | 516 |
| 2 | 3 | 262 | 1253 / 2067 / 2156 | 3020 / 3650 / 3746 | 3152 / 4420 / 4992 | 3530 / 5009 / 5454 | 530 |
| 3 | 5 | 277 | 1314 / 2086 / 2235 | 3042 / 3723 / 4157 | 3372 / 5664 / 6179 | 3741 / 6540 / 6832 | 448 |

The virtual gap was 0–1.020 ms for both sizes on both boards. The host received the first ACK block sooner with the B210. For 96-byte DATA, the three run medians ranged from 1.253 to 1.317 ms on the B210 and 3.873 to 3.970 ms on the bladeRF. For 1,500-byte DATA the ranges were 3.152–3.372 and 5.774–5.844 ms respectively. Much of the difference was already present at handoff from the receive queue. Median estimated RX age was 0.265–0.290 ms on the B210 and 2.937–2.959 ms on the bladeRF. These observations include driver buffering, filtering and host scheduling.

**Repeat after the timeout change.** The B210 ACK runner now allows 62 seconds for the bench process, including 30 seconds beyond the capture interval. It prints any partial bench diagnostics on timeout and still stops on failure. The stream timeouts, frame checks and 45-second bladeRF limit are unchanged. A [second batch on the initialized B210](b210-ack-repeat.txt) matched another 1,536 ACKs in three runs, with wall times of 34.578–34.938 seconds. The largest last-block delays were 3.889 ms for short frames and 5.824 ms for long frames. This repeat confirms the updated runner works on an initialized board. A fresh USB connection is still needed to check the cold start.

### How much time is left for a transmitter?

The [offline calculation](ack_budget.py) asks whether **one fixed delay from DATA end to ACK start** could cover both boards and both frame sizes in this particular workload. It rechecks every run in the two saved three-run logs. It assumes the host waits for all three reply blocks to come back over the socket, then needs the specified extra time before the first sample can leave. It allows the padded ACK to end exactly when the next DATA starts, with zero time to return to receive. It makes no change to the MAC or either radio.

```sh
python3 -B experiments/sdr-link/ack_budget.py
python3 -B experiments/sdr-link/ack_budget.py --lead-us 1000
python3 -B experiments/sdr-link/ack_budget.py --b210 experiments/sdr-link/b210-ack-repeat.txt
```

The earliest modeled start rounds the slowest observed last block plus the assumed lead up to the next 4 µs sample boundary. The latest start subtracts three blocks (3.072 ms) from the gap before the next DATA. The [schedule](rx_load.c) spaces consecutive DATA starts by 5,000 samples after a short frame and 25,973 after a long frame. Subtracting the waveform lengths gives 12.696 and 17.028 ms of free time respectively. The original logs record only waveform lengths, so the default calculation assumes this spacing for replacement logs. The timed captures also report the spacing.

| DATA | Latest start | Earliest on B210 with 1 ms lead | Earliest on bladeRF with 1 ms lead |
|---|---:|---:|---:|
| 96 bytes | 9.624 ms | 5.160 ms | 8.768 ms |
| 1,500 bytes | 13.956 ms | 7.832 ms | 10.364 ms |

With no extra lead, the common window is **9.364–9.624 ms**. The slowest complete reply arrived after an estimated 9.362 ms, leaving at most 262 µs of lead before the short frame's limit. Half the longest bladeRF clock query alone was 630 µs. The [boundary tests](test_qualify_ack_budget.py) check that 262 µs leaves one candidate and 263 µs leaves none. With an illustrative 1 ms lead, each size fits separately but the two windows have no overlap.

This is a limit of the injected traffic pattern and the decision to collect all three blocks. A real sender can wait for its ACK before sending new DATA. FART's [burst interface](../../include/fart/radio.h) can also hand over the waveform before sending the first block. The [timed queue experiment](#timed-ack-queue-with-hardware-tx-disabled) measures that earlier handoff directly. These logs do not measure device submission, RF switching or the peer's ACK timeout.

## Decoder load on a live receiver

The [load test](rx_load.c) answers two questions. Can the host decode a busy profile 8 stream while it keeps up with USB? How much time passes between the end of a frame and the point when FART can start handling its payload? This experiment uses one radio at a time with the RF ports disconnected. The board supplies live background samples and the clock. The test adds the known waveforms in software after the native receive queue and any decimation. No transmit stream, MAC, TUN or peer is involved.

### Run the test

Use the [UHD build](../../platform/b210/README.md) or the [libbladeRF build](../../platform/bladerf/README.md) with `BUILD_TESTING=ON`. Enabling both boards in the same build also works. From the repository root, run the offline checks first.

```sh
cmake --build "$BUILD" --target fart-rx-load -j4
ctest --test-dir "$BUILD" -R '^radio_rx_load$' --output-on-failure
python3 -B -m unittest discover -s experiments/sdr-link -p 'test_qualify*.py' -v
```

Run only the line for the attached board. Append `--serial FULL_SERIAL` to select one radio explicitly.

```sh
python3 -B experiments/sdr-link/qualify_load.py "$BUILD/experiments/sdr-link/fart-rx-load" b210
python3 -B experiments/sdr-link/qualify_load.py "$BUILD/experiments/sdr-link/fart-rx-load" bladerf
```

- **Offline control.** The CTest decodes 16 frames using deterministic complex noise. This checks the mixer, alignment, modem and payload comparisons without USB. The [Python replay](test_qualify_load.py) checks the runner against both radios’ load logs and deliberately damaged records. It also verifies that a clean bladeRF baseline alone cannot pass the load test.
- **Workload.** Each run prepares 256 pairs of 96-byte and 1,500-byte payloads before opening the board. These exercise short and long decodes. The profile 8 modulator produces 1,826 and 21,716 samples respectively. The frames occupy 75.33% of 32 seconds at 250 kS/s. The 30,973-sample pair spacing cycles each size through all 256 block positions. Both frames in a pair use the same offset, alternating 0 and +500 Hz from pair to pair.
- **Level.** The first 128 blocks allow the receiver to settle. The next 128 measure mean background power. Each injected waveform targets a mean power 12 dB above that measurement. The log also compares the burst level to the mean background over the rest of the run. This measures decoding under load at one digital level. It cannot establish RF sensitivity.
- **Acceptance.** The [runner](qualify_load.py) requires three consecutive opens, each with 31,250 continuous blocks, one idle response per block, no TX requests or stream faults and all 512 payloads present exactly once. Each must pass CRC, match the expected bytes and profile, and start within eight samples of its scheduled position. Extra header errors are recorded separately because a failed header candidate can occur even when every scheduled burst decodes. Timing has no pass threshold.

### Reading the timing results

All times in the tables are **median / 99th percentile / maximum** in microseconds, per run. Each frame timing series has 256 observations.

- `final_block_to_callback_us` starts just after the queue hands off the block that triggers the callback. It includes mixing and decoder work in that block up to callback entry. Earlier blocks also take CPU time.
- `burst_end_to_callback_us` starts at the known exclusive end of the injected waveform on the sample clock. It includes the wait for enough samples, USB buffering, queue wait and decoding. The [queue](../../platform/rx_queue.c) projects the hardware timestamp into host monotonic time using the midpoint of a device clock query every 1,024 blocks. Half the longest query indicates the scale of the uncertainty. Clock drift between queries adds uncertainty. This measurement keeps signed estimates and excludes signal delay through the analog path and bladeRF filter.
- `over_1024us` counts blocks whose processing through the idle response took longer than one 1.024 ms block interval. The queue can absorb a short backlog. Use the gap, fault and payload counts to check for loss.

### B210 under load on December 13, 2026

The [three qualification runs](b210-load-results.txt) delivered 93,750 blocks and verified all 1,536 frames with zero CRC failures, header errors, gaps, stream faults or TX attempts. The measured burst level was 11.75–11.91 dB above background. A separate [pilot](b210-load-pilot.txt) decoded all 512 frames and recorded one failed header candidate. The pilot is excluded from the table.

| Run | Peak queue of 32 | Blocks over 1.024 ms | End to callback, 96 B | End to callback, 1,500 B | Final block to callback, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 6 | 256 | 987 / 1566 / 1718 | 2764 / 4828 / 6963 | 1974 / 3605 / 6341 | 468 |
| 2 | 4 | 256 | 1037 / 1826 / 1956 | 2813 / 4969 / 5209 | 2025 / 3607 / 3854 | 572 |
| 3 | 10 | 258 | 1111 / 2358 / 4396 | 3260 / 5494 / 8176 | 2435 / 4366 / 4844 | 523 |

Even the fastest final block callback for a 1,500-byte frame took 1,189 µs. Every long decode therefore exceeded one block interval. The worker kept capturing while the decoder caught up. The highest estimated delay from burst end was 8.176 ms for long frames and 4.396 ms for short frames. The largest estimated age at handoff across *all* blocks was 9.505 ms. That series includes blocks without a frame ending in them.

### bladeRF under load on December 13, 2026

The [three bladeRF runs](bladerf-load-results.txt) used the same executable, schedule and host settings as the B210. The bladeRF used RX0 at 1 MS/s with libbladeRF 2.6.0 and USB 3. All 1,536 injected frames matched, including 384 of each size at each offset. All 93,750 blocks received idle responses. There were zero CRC failures, header errors, gaps, stream faults or TX attempts. The measured level was 11.88–12.02 dB above background.

| Run | Peak queue of 32 | Blocks over 1.024 ms | End to callback, 96 B | End to callback, 1,500 B | Final block to callback, 1,500 B | Longest clock query |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 4 | 256 | 3264 / 5594 / 5606 | 5196 / 8073 / 8380 | 2082 / 3318 / 3487 | 1138 |
| 2 | 5 | 256 | 3365 / 5707 / 5895 | 5354 / 8132 / 8734 | 2027 / 3511 / 3681 | 1043 |
| 3 | 7 | 256 | 3444 / 5647 / 5798 | 5403 / 8576 / 9167 | 2085 / 3630 / 3798 | 1158 |

The 1,500-byte frames account for all 768 blocks that took longer than 1.024 ms. Even the shortest final block took 1.199 ms to reach its callback. Peak queue depth stayed at seven blocks or fewer.

### What affects acknowledgement timing

For long frames, the median time from final block handoff to callback was similar on the two receivers, 2.027–2.085 ms on the bladeRF and 1.974–2.435 ms on the B210. Much of the difference was already visible at handoff. Under load, the median estimated age of an incoming block was 2.654–2.690 ms on the bladeRF and 0.255–0.311 ms on the B210.

The highest estimated burst end to callback delays were 5.895 ms for short frames and 9.167 ms for long frames on the bladeRF. Half its longest clock query was 0.579 ms. Treat these as observations from short runs. A real acknowledgement also needs MAC processing, modulation, USB delivery to the transmitter and radio turnaround. The [ACK experiment](#acknowledgements-with-a-live-receive-clock) measures when the reply blocks arrive at a software receiver with hardware TX disabled.

## Native B210 receive backend

Follow the [UHD build instructions](../../platform/b210/README.md) to set `BUILD` and `FD`. Run the first two commands without hardware. The last two use the attached B210 with no RF connection.

```sh
ctest --test-dir "$BUILD" -R b210 --output-on-failure
python3 -B -m unittest discover -s experiments/sdr-link -p 'test_qualify*.py' -v
python3 -B experiments/sdr-link/qualify_b210.py "$FD" --check-control
python3 -B experiments/sdr-link/qualify_b210.py "$FD"
```

- **Decoder and clock.** [test_rx.c](../../platform/b210/test_rx.c) passes two different 96-byte frames through the production UHD adapter, queue and FART decoder using simulated UHD calls. Both frames start inside blocks. The test checks every sample, index, CRC and payload. The first block crosses a whole second at a large timestamp. This exposes conversions that lose individual 32 MHz ticks.
- **Fault handling.** The same test injects a one-tick gap, repeated block, short read, missing or invalid timestamp, overrun, sequence error, timeout, disconnect, bad packet, full queue, clock failure and failed start. A fault must remain visible even with pending samples. The test also checks exact board selection, settings, handle cleanup, the poll descriptor, idle responses and rejection of active sends and bursts.
- **Configuration.** The [startup tests](../../platform/b210/CMakeLists.txt) check the [bench INI](../../platform/b210/configs/fartd-rx.ini) and profile overrides. They require refusal of TX, traffic generation, TUN, helpers, TX device selection, invalid serial syntax, sleep, conjugation and incompatible tuning, profile or stream parameters. These checks run before device discovery.
- **Control socket.** The [two-second test](b210-control-results.txt) checks status, confirms TX and traffic are off, selects the current profile and checks status again. The daemon reported profile 8, 250 kS/s, 256 samples per block and no TUN. It delivered 1,954 blocks with 1,954 idle responses and no fault. UHD loaded the B210 FPGA image during this first open. Its register loopback messages describe device initialization. No RF loopback took place.
- **Continuity.** [qualify_b210.py](qualify_b210.py) uses the [same checks](qualify_rx.py) as the bladeRF. Three independent opens each have a 45-second wall timeout to deliver 32 seconds of samples. Every run must exit successfully, deliver at least 31,250 contiguous blocks, pair each block with an idle response, account for each timing series and report no fault or TX attempt. Timing is measured without a pass threshold.
- **Log replay.** [test_qualify_b210.py](test_qualify_b210.py) replays both modes without a device. It checks the backend, serial, sample totals and disabled TX and TUN arguments. It rejects a short or duplicated run, a log from the other radio, a timestamp fault and inconsistent sample counts.

### B210 measurements on December 13, 2026

[Saved console output](b210-rx-results.txt) from UHD 4.6 over USB 3, channel 0 on RX2 at 438.1 MHz, 25 dB gain and a 32 MHz master clock. With a 1,040-byte receive frame request, UHD reported a maximum of 256 samples per packet. The host used normal Linux scheduling, nice 0 and all 16 logical CPUs. Each run delivered 8 million complex samples directly to the modem. All 93,750 blocks got idle responses. There were zero reported gaps, overruns, queue losses or TX attempts. No peer was present and the live runs decoded zero FART frames.

Timing columns give **median / 99th percentile / maximum** in microseconds. Queue wait ends at handoff to the daemon. Processing ends at the idle response. Estimated RX age runs from the exclusive end of the block to handoff and includes queue wait.

| Run | Peak queue of 32 | Queue wait | Station processing | Estimated RX age | Longest clock query |
|---|---:|---:|---:|---:|---:|
| 1 | 2 | 87 / 184 / 1043 | 39 / 108 / 349 | 288 / 588 / 1286 | 633 |
| 2 | 4 | 113 / 197 / 2917 | 44 / 115 / 461 | 296 / 611 / 3225 | 730 |
| 3 | 3 | 112 / 196 / 798 | 42 / 113 / 308 | 322 / 653 / 3049 | 691 |

The estimated 99th percentile was 0.588–0.653 ms on the B210 and 4.517–4.851 ms in the earlier bladeRF runs. The host maps device time to the midpoint of a clock query every 1,024 blocks. Half the longest B210 query was 365 µs, comparable to the medians. Treat the estimates as approximate. These separate runs cannot establish an acknowledgement deadline. The [bladeRF repeat](#bladerf-baseline-with-the-shared-queue) uses the same queue as the B210.

## Native bladeRF receive backend

Phase 3 uses the [native C backend](../../platform/bladerf/README.md)
in a single `fartd` process. Follow the linked build instructions to set
`BUILD` for an enabled build. These checks separate decoder correctness
from live stream continuity.

```sh
ctest --test-dir "$BUILD" -R bladerf --output-on-failure
python3 -B experiments/sdr-link/test_qualify_bladerf.py
python3 experiments/sdr-link/qualify_bladerf.py "$BUILD/src/daemon/fartd" --check-control
python3 experiments/sdr-link/qualify_bladerf.py "$BUILD/src/daemon/fartd"
```

- **Synthetic I/Q.** [test_rx.c](../../platform/bladerf/test_rx.c) links the actual receiver with fake libbladeRF calls. Two distinct 96-byte profile 8 payloads start at different offsets within blocks. The test interpolates to 1 MS/s, quantizes to SC16 Q11 and sends the data through the production FIR and FART decoder. Both frames must pass CRC and match byte for byte. A constant complex input checks amplitude, I/Q order and filter history across blocks.
- **Stream faults and TX refusal.** The same test injects dropped and repeated ticks, a short read, overrun, timeout, disconnect, failed clock read, failed startup and queue saturation. It checks persistent errors, resource cleanup, exact serial selection, version and rate checks, the poll descriptor, one idle response per block and refusal of both forms of transmit. This catches cases where missing samples could otherwise shift FART's clock silently.
- **Configuration.** The startup tests use `--check-config` without a radio. They check the [bench file](../../platform/bladerf/configs/fartd-rx.ini), profile overrides, and rejection of TX, TUN, traffic generation, an RF helper, sleep, invalid tuning and incompatible profiles, rates or block sizes.
- **Runtime restrictions.** [test_control.c](../../platform/bladerf/test_control.c) asks the daemon's command parser to enable TX, start traffic and switch to profiles 7 and 1. Profile 7 shares the modem rate with profile 8, while profile 1 changes it. Each request must fail immediately and leave the station state unchanged. This test runs without opening a radio.
- **Offline log replay.** [test_qualify_bladerf.py](test_qualify_bladerf.py) checks the default daemon arguments, replays all three logs and corrupts seven fields in each run to check that the runner rejects faulty measurements. It also checks that a successful short run cannot pass the full 32-second test. This needs only Python.
- **Live control socket.** `--check-control` runs a separate two-second hardware check with a private Unix socket. It reads status before and after `tx off`, `profile 8`, `traffic off` and `tx` to verify the running daemon reports the expected rates, block length and profile with TX, traffic and TUN disabled. The [bench check](bladerf-control-results.txt) delivered 1,954 blocks with 1,954 idle replies and zero faults. Two additional captured blocks remained in the queue at shutdown. The longer runs below keep the socket disabled.
- **Hardware.** [qualify_bladerf.py](qualify_bladerf.py) opens the attached board in three separate daemon runs. Each must exit normally, deliver at least 31,250 contiguous blocks, return the same number of idle responses, record one timing observation per delivered block in each series and report zero TX attempts or faults. The runner stops at the first failure. The 45-second wall timeout includes initialization. The 32-second target uses the sample clock. The test disables HELLO to avoid a three-second wait for LEAVE frames at shutdown.

### Measurements on December 13, 2026

[Saved console output](bladerf-rx-results.txt) from the bladeRF 2.0 micro with libbladeRF 2.6.0-git-09c8208, 438.1 MHz, gain set to 20 dB, normal Linux scheduling, nice 0 and all 16 logical CPUs available. Each run delivered 32 million raw complex samples as 8 million modem samples. All 93,750 blocks had idle responses. No timestamp gaps, overruns, queue losses or TX attempts were reported. The synthetic test decoded both frames. The live runs had no FART peer and decoded zero frames.

Timing columns show **median / 99th percentile / maximum** in microseconds.

| Run | Peak queue of 32 | Queue wait | Station processing | Estimated RX age | Longest clock query |
|---|---:|---:|---:|---:|---:|
| 1 | 23 | 50 / 382 / 5957 | 34 / 108 / 8234 | 2584 / 4851 / 26690 | 1062 |
| 2 | 4 | 56 / 186 / 635 | 32 / 102 / 541 | 2526 / 4517 / 5232 | 1114 |
| 3 | 4 | 69 / 213 / 2965 | 33 / 122 / 645 | 2544 / 4576 / 7041 | 1063 |

Queue wait runs from enqueue after filtering to handoff. Processing runs from handoff to the idle reply. The estimated RX age covers the end of the raw block through handoff, including buffering and queue wait. Every 1024 blocks the receiver pairs a device timestamp with the midpoint of a host monotonic clock query. Half the query duration indicates the scale of timing uncertainty, and the clocks can drift between queries. Negative estimates clamp to zero. The estimate excludes the FIR group delay relative to the signal. Percentiles use one-microsecond bins with a final bin at 65535 µs. Maxima retain their full value.

The worst observed RX age in the original runs was 26.69 ms even with no loss. This shows why a short run cannot establish the maximum delay for physical acknowledgements.

### bladeRF baseline with the shared queue

On December 13, 2026, the [repeat in `fartd`](bladerf-shared-rx-results.txt) used the same build and board settings as the [load test](#decoder-load-on-a-live-receiver), with only background samples. All three runs passed. The receiver delivered 96 million raw samples as 24 million modem samples across 93,750 blocks, with 93,750 idle responses, zero TX attempts and no faults. The [control check](bladerf-shared-control-results.txt) confirmed that TX, traffic and TUN stayed disabled across another 1,954 blocks.

| Run | Peak queue of 32 | Queue wait | Station processing | Estimated RX age | Longest clock query |
|---|---:|---:|---:|---:|---:|
| 1 | 4 | 83 / 232 / 1603 | 35 / 132 / 424 | 2664 / 4658 / 5877 | 1129 |
| 2 | 4 | 77 / 223 / 885 | 35 / 120 / 400 | 2630 / 4615 / 5241 | 912 |
| 3 | 4 | 49 / 174 / 1532 | 35 / 94 / 2637 | 2582 / 4510 / 7471 | 737 |

Median RX age was 2.582–2.664 ms without injection. The 99th percentile queue wait was 0.174–0.232 ms here and 1.607–1.678 ms during the load test. The trials used different consumer loops, so this comparison includes both the effects of decoding and the differences between the stand-alone test and `fartd`.

## Reproduce the earlier experiments

Run the examples from the repository root on Linux. Use distribution Python with NumPy, UHD Python bindings for the B210, SoapySDR Python bindings and the bladeRF plugin for the bladeRF, and SciPy for the 1 MS/s offline mixer and mixed-rate channel. The network tests use `ip`, `ping`, `unshare`, `nsenter`, `/dev/net/tun` and unprivileged user namespaces. The Ethernet bridge test also needs kernel GRETAP support. Keep the RF ports disconnected for these receiver tests. Each hardware reader opens one RX stream. The network tests exchange all signals in software. Only `--blade-rx` also opens a physical receiver.

```sh
RUN=$(mktemp -d)
BUILD="$RUN/fart-build"
TEST=experiments/sdr-link
/usr/bin/cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DFART_FIELD_UI=OFF -DBUILD_TESTING=ON
/usr/bin/cmake --build "$BUILD" -j4
```

The examples put captures and build products in `$RUN`. Choose a persistent directory for results you want to keep. Capture files hold little-endian interleaved float32 I/Q, eight bytes per complex sample. Keep the rate with the filename. Output captures require a new filename. The scripts print measurements on stdout and driver messages may appear on stderr.

### Discovery and upstream controls

```sh
lsusb -t
uhd_find_devices --args type=b200
bladeRF-cli -p
bladeRF-cli -e info -e version
SoapySDRUtil --probe=driver=bladerf
ctest --test-dir "$BUILD" --output-on-failure -R '^(radio_virtual|radio_alsa_sched|radio_keying|daemon_e2e_basic|phy_frontend|daemon_split_p1|daemon_split_p8)$'
```

Run the discovery command for the attached radio. Enumeration checks that the computer can identify the device. The driver probe also checks access, model, FPGA state and capabilities. The seven upstream controls passed here. They exercise the simulated radio, ALSA scheduling logic, radio keying logic, PHY front end, basic daemon traffic and the split front end on profiles 1 and 8. They provide a software baseline before attributing a failure to either SDR.

### B210 receive continuity and delivery time

```sh
/usr/bin/python3 "$TEST/b210_rx.py" --rate 62500 --seconds 4 --gain 10
/usr/bin/python3 "$TEST/b210_rx.py" --rate 250000 --seconds 10 --output "$RUN/b210-250k.cf32"
for size in 1040 2056 528 1040; do
    /usr/bin/python3 "$TEST/b210_rx.py" --rate 250000 --seconds 10 --frame-size "$size"
done
```

The B210 reader tunes RX2 to 438.1 MHz, selects a 32 MHz master clock and requests 1.024 ms blocks. It checks the exact negotiated rate and each block's start against the preceding block's end in master-clock ticks. Missing timestamps, sequence errors, short reads or tick gaps fail the run. A before/after clock comparison estimates the delay between a block's final sample and the host receiving it. The reported half round-trip time indicates timing uncertainty. FART must turn received frames into timely replies, so delivery latency matters even when every sample arrives.

Earlier bench runs received 250,000 samples in 4 s at 62.5 kS/s and 2.5 million in 10 s at 250 kS/s without a gap. In the 250 kS/s latency sweep, default UHD transfers gave about 4.65 ms median and 8.49 ms at the 99th percentile. Requesting 1,040 bytes gave medians near 0.3 ms and 99th percentiles near 0.55 ms, with an occasional 3.52 ms return. These numbers came from the original bench scripts before the B210 was disconnected. The saved runner consolidates them. Radio-to-radio acknowledgement time still needs measurement. [B210 runner](b210_rx.py)

### bladeRF receive continuity and driver diagnosis

```sh
/usr/bin/python3 "$TEST/bladerf_read_trace.py"
/usr/bin/python3 "$TEST/bladerf_rx.py" --seconds 10 --output "$RUN/bladerf-1m.cf32"
/usr/bin/python3 "$TEST/bladerf_rx.py" --seconds 30
```

The trace records the first 14 responses and counts the return values of 2,050 reads. It continues after overflows so a repeating driver fault is visible. The continuity test requests 1 MS/s at 438.1 MHz with 20 dB manual RX gain. It checks the first-sample timestamp on each successful read and requires the next timestamp to advance by exactly 1,000 ns per sample. Short positive reads are accumulated. A driver error, missing timestamp or discontinuity fails the test. This tests the sample clock FART would use to schedule bursts. [Read trace](bladerf_read_trace.py) · [Continuity test](bladerf_rx.py)

The attached xA4 reported 49 kLE, USB SuperSpeed at 5 Gbit/s, firmware 2.6.0, FPGA 0.16.0 loaded from flash, and a minimum advertised sample rate of 520,834 samples/s. Its USB node initially lacked read/write access for the session user. We granted that user access to the current device node with `setfacl`. That grant expires on disconnect. If this recurs, use the bus and address from `bladeRF-cli -p` to identify the current node before applying a one-device ACL.

| Host software with the same radio | Observation |
| --- | --- |
| System libbladeRF 2.5.0 and packaged SoapyBladeRF 0.4.1 | 1,025 reads of 508 samples alternating with 1,025 overflows. The strict runner reproduced the failure with both 1,024 and 4,096 buffer settings. |
| libbladeRF 2.6.0 and the old plugin binary | The 10 s test returned samples but failed all 9,765 comparisons between successive read timestamps. In the new headers, inserting the packed sample format changed the numeric value of the metadata format expected by the plugin. |
| libbladeRF 2.6.0 and SoapyBladeRF 0.4.1 rebuilt against its headers | With a 4,096 buffer setting, the 10 s capture and 30 s repeat delivered 10 million and 30 million samples with zero gaps or missing timestamps. One other run overflowed after 5,347,104 samples. A further 10 s run with a requested 1,024 setting passed after libbladeRF rounded the hardware buffer to 2,048 samples. The short trace returned 2,050 full 1,024-sample reads. |

The following commands reproduce the matched driver build on this host with a compiler, CMake 3.x, libusb and SoapySDR development headers. The environment applies only to commands prefixed with `blade_env`. The source trees and libraries stay in the run directory. The hardware kept its existing firmware and FPGA image. [Nuand release](https://github.com/Nuand/bladeRF/tree/libbladeRF_v2.6.0) · [SoapyBladeRF source](https://github.com/pothosware/SoapyBladeRF/tree/soapy-bladerf-0.4.1)

```sh
git clone --depth 1 --branch libbladeRF_v2.6.0 --recurse-submodules --shallow-submodules https://github.com/Nuand/bladeRF.git "$RUN/Nuand"
/usr/bin/cmake -S "$RUN/Nuand/host" -B "$RUN/host-build" -DBUILD_DOCUMENTATION=OFF
/usr/bin/cmake --build "$RUN/host-build" --target libbladerf_shared -j4
git clone --depth 1 --branch soapy-bladerf-0.4.1 https://github.com/pothosware/SoapyBladeRF.git "$RUN/SoapyBladeRF"
/usr/bin/cmake -S "$RUN/SoapyBladeRF" -B "$RUN/plugin-build" \
    -DLIBBLADERF_INCLUDE_DIRS="$RUN/Nuand/host/libraries/libbladeRF/include" \
    -DLIBBLADERF_LIBRARIES="$RUN/host-build/output/libbladeRF.so"
/usr/bin/cmake --build "$RUN/plugin-build" -j4
blade_env() {
    env SOAPY_SDR_ROOT="$RUN" SOAPY_SDR_PLUGIN_PATH="$RUN/plugin-build" \
        LD_LIBRARY_PATH="$RUN/host-build/output" "$@"
}
blade_env SoapySDRUtil --info
blade_env /usr/bin/python3 "$TEST/bladerf_read_trace.py"
blade_env /usr/bin/python3 "$TEST/bladerf_rx.py" --seconds 10 --output "$RUN/bladerf-1m.cf32"
blade_env /usr/bin/python3 "$TEST/bladerf_rx.py" --seconds 30
```

### Reference waveform and offline decoder

```sh
/usr/bin/python3 "$TEST/reference.py" --build "$BUILD" "$RUN/reference.cf32"
/usr/bin/python3 "$TEST/mix_decode.py" --build "$BUILD" "$RUN/reference.cf32" "$RUN/b210-250k.cf32"
/usr/bin/python3 "$TEST/mix_decode.py" --build "$BUILD" "$RUN/reference.cf32" "$RUN/bladerf-1m.cf32" --background-rate 1000000
```

The reference generator starts two seeded FART stations in a temporary virtual medium and records station B's input while A generates traffic. It verifies that the upstream decoder finds valid frames and zero bad CRCs before saving the reference. The observed capture spanned 5.480 s and decoded 31 good frames. This gives both hardware-background tests the same known waveform. [Reference generator](reference.py)

The mixer first decodes the reference and the receiver background separately. It filters and downsamples the bladeRF background by four to 250 kS/s, then adds the reference digitally with six signal levels and two carrier offsets. The level compares median active reference burst power to mean background power across the 250 kS/s input. This is an offline decoder experiment. It cannot determine calibrated RF sensitivity, oscillator error, TX quality or radio-to-radio range. [Mixer](mix_decode.py) · [Upstream decoder](../../tools/iqdecode/fart-iq-decode.c)

| Recorded background | Background only | −3 dB at 0 / +500 Hz | 0, +6 and +12 dB, both offsets |
| --- | --- | --- | --- |
| B210 at 250 kS/s, earlier bench run | 0 valid frames | 11 / 13 of 31 | 31 of 31 |
| bladeRF at 1 MS/s, decimated to 250 kS/s | 0 valid frames | 0 / 0 of 31 | 31 of 31 |

### Direct ICMP with different sample rates

Start here for the two-host ping goal. This test isolates IP delivery, rate conversion and modem timing before introducing a bridge. It runs two `fartd` processes in separate network namespaces on one computer. Each has only loopback and a `radio0` TUN interface. The [runner](ethernet_sim.py) checks the route to the peer, binds `ping` to `radio0`, and requires all ten 56-byte echo payloads to return in each direction. It does not retry a failed batch. The example identities and disabled authentication are for these isolated tests only.

| Station | Modeled radio | Address on radio0 | Samples per 1.024 ms at the radio |
| --- | --- | --- | --- |
| A | USRP B210 | `10.73.0.1/24` | 256 at 250 kS/s |
| B | bladeRF 2.0 micro | `10.73.0.2/24` | 1,024 at 1 MS/s |

Both modems use profile 8 at 250 kS/s. The [virtual backend](../../src/radio/virtual.c) converts B's stream by a factor of four. The [test channel](mixed_medium.py) carries complex samples through the [channel protocol](../../include/fart/chan_proto.h). It interpolates A's signal for B and low-pass filters and decimates B's signal for A. It models 40 dB of loss, one block of delay and half-duplex receive blanking. The 81-tap filters process the first idle block after each burst to preserve the tail. Later idle blocks skip filtering to reduce CPU load.

**Software control.** Both receivers use seeded noise at −75 dBFS so the carrier detector has a noise floor. The original run returned 10/10 each way. Mean round trips were 25.9 ms from A and 24.2 ms from B. A [repeat with both native receivers compiled into the modified daemon](mixed-ping-dual-build.txt) returned 10/10 each way with mean round trips of 24.988 ms from A and 22.567 ms from B. Both processes selected the virtual backend for this test.

```sh
unshare -Urn -- /usr/bin/python3 -B "$TEST/ethernet_sim.py" --build "$BUILD" --mixed-ping
```

**Live bladeRF receive clock.** Use the matched `blade_env` build above. The [bladeRF reader](bladerf_rx.py) supplies B's background and paces both stations. A's waveform is added digitally. The B210 remains simulated and no physical transmitter opens. This checks whether both daemons can keep up with a continuous USB input. Missing timestamps, gaps and driver errors stop the live run. A separate three-second capture with the shared reader returned 3,000,000 samples with no gaps or missing timestamps.

```sh
blade_env unshare -Urn -- /usr/bin/python3 -B "$TEST/ethernet_sim.py" --build "$BUILD" --blade-rx
```

Unrestricted runs varied. One returned all replies, while others stopped on RX overflow. Increasing the requested buffer count from 32 to 128 still allowed a 386 ms backlog before one overflow. After the idle-block optimization an unrestricted run overflowed at sample 4,566,296 with seven replies. To check sensitivity to host scheduling, we used one hardware thread per performance core on this laptop and limited OpenBLAS to one thread. Check the local CPU numbering before repeating this variant.

```sh
lscpu --extended=CPU,CORE,MAXMHZ
blade_env OPENBLAS_NUM_THREADS=1 taskset -c 0,2,4,6 unshare -Urn -- \
    /usr/bin/python3 -B "$TEST/ethernet_sim.py" --build "$BUILD" --blade-rx
```

| Consecutive run | Replies A to B / B to A | Mean round trip from A / B | Peak relative lag reported |
| --- | --- | --- | --- |
| 1 | 10/10 and 10/10 | 26.3 / 24.3 ms | 14.0 ms |
| 2 | 10/10 and 10/10 | 26.3 / 24.0 ms | 15.5 ms |
| 3 | 10/10 and 10/10 | 35.8 / 23.5 ms | 61.4 ms |

All three last progress reports showed 10,240,000 continuous samples. Every 1,000 blocks, `peak_relative_lag_ms` reports the largest excess of elapsed host time over elapsed sample time since the first block arrived. It excludes initial delivery latency. Both simulated stations can fall behind together and still exchange acknowledgements. These short runs leave independent clock drift, actual radio turnaround and the cause of intermittent overflows unresolved.

### Ethernet across two FART stations

```sh
unshare -Urn -- /usr/bin/python3 "$TEST/ethernet_sim.py" --build "$BUILD" --rate 250000
unshare -Urn -- /usr/bin/python3 "$TEST/ethernet_sim.py" --build "$BUILD" --rate 1000000
```

Each station and each LAN host runs in its own Linux network namespace. The only connection between the two station networks is FART's virtual I/Q medium. The script configures the IP TUN interfaces using netlink, then attaches a GRETAP tunnel and a private Ethernet interface to each station's bridge. The outer MTU is 1,500 and the inner MTU is 1,400 to leave encapsulation headroom. The test uses profile 8 at both medium rates. [Ethernet test](ethernet_sim.py) · [FART TUN implementation](../../src/daemon/tun.c) · [PHY profiles](../../src/phy/fe/profiles.c)

| Check | Why it matters | Result at both medium rates |
| --- | --- | --- |
| Direct station-to-station IP ping | Establishes that FART carries IP before adding the tunnel | 3/3 replies |
| Ethernet LAN small ping and ARP | Verifies that the remote host is reached through the bridge and its MAC address resolves | 3/3 replies and a learned neighbor |
| Reverse ping with a 1,400-byte IP packet and fragmentation disabled | Exercises the chosen inner MTU and the reverse data path | 3/3 replies |
| Raw Ethernet broadcast with EtherType `0x88b5` | Verifies broadcast destination, EtherType and payload on the far LAN independently of IP | Matched at the remote host |

In the saved runner's 1 MS/s run, small and full-size LAN pings averaged 39.4 and 191.1 ms. At 250 kS/s they averaged 43.5 and 188.3 ms. These timings include simulated airtime and host scheduling. They provide a baseline for a later paired-radio trial.

## What remains for a physical link

1. Measure how much lead remains when the MAC schedules a delayed ACK. With hardware TX disabled, compare the intended device timestamp to the device clock when the complete burst becomes available. Check both radios separately and include the time to return to receive. Use the [virtual peer results](#two-virtual-stations-with-delayed-acks) as a comparison.
2. Verify the [timed burst implementation](TRANSMIT.md) on hardware. With one radio per computer and a verified RF test path, decode a known frame in each direction separately. Then check that each peer returns acknowledgements on time.
3. Give the two physical stations distinct addresses as in the ICMP table, using an unused subnet. Verify `ip route get 10.73.0.2` on A and `ip route get 10.73.0.1` on B both select `radio0`. Run `ping -I radio0 -c 10 10.73.0.2` on A and `ping -I radio0 -c 10 10.73.0.1` on B. Compare replies with the daemon counters. Add GRETAP only if the goal extends to Ethernet devices behind the two hosts.

Start with profile 8, which uses QPSK at 250 kS/s in the modem. The B210 uses that rate directly, while the bladeRF streams at 1 MS/s with a four-to-one converter. For profile 1 the [shared stream](../../platform/sdr/stream.c) uses two four-to-one stages to reach 62.5 kS/s on the bladeRF.

One radio at a time is sufficient for the receiver checks above. At the proposed rates, single-channel 16-bit I and Q amount to about 1 MB/s for the B210 and 4 MB/s for the bladeRF per streaming direction, before USB overhead. Simultaneous operation, host scheduling, independent clock drift, timed bursts, turnaround, packet loss and Ethernet goodput still need measurement with both endpoints live. Separate USB controllers or two computers are valid configurations for that trial. A physical RF test also needs an appropriate RF path. No hardware transmit stream was opened in these experiments.
