# USRP B210

The experimental `b210` backend uses the UHD C API on Linux. Its
[station configuration](configs/fartd.ini) runs all 13 FART profiles at
a fixed device rate of 250 kS/s. Channel 0 receives on RX2. The driver
opens a timed TX stream on TX/RX only when explicitly armed. The example
leaves TX disabled. Hardware checks so far cover reception only.

Use the separate `b210-rx` backend for a profile 8 receive check. It
needs USB access for the current user and works without a peer or TUN.

## Build and test

Install the FART build dependencies, UHD development headers and library
(tested with UHD 4.6), and matching B210 images for hardware use. Run
these commands from the repository root.

```sh
BUILD=$(mktemp -d)
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DFART_PLATFORM_B210=ON
cmake --build "$BUILD" -j4
FD="$BUILD/src/daemon/fartd"
ctest --test-dir "$BUILD" -R 'b210|radio_sdr_stream' --output-on-failure
"$FD" --check-config -c platform/b210/configs/fartd.ini
"$FD" --check-config -c platform/b210/configs/fartd-rx.ini
```

The option defaults to OFF. Set `UHD_INCLUDE_DIR` and `UHD_LIBRARY` if
CMake cannot find a local installation. The same build can include
[bladeRF support](../bladerf/README.md) by enabling both options.
The CTests and configuration check run without a radio. The sample test
links simulated UHD calls directly into a separate executable.

## Receive with b210-rx

```sh
uhd_find_devices --args type=b200
"$FD" -c platform/b210/configs/fartd-rx.ini -x 2
"$FD" -c platform/b210/configs/fartd-rx.ini -x 32
```

Run the two-second check first, then inspect the 32-second summary for
`fault=none` and equal `delivered` and `idle` counts. UHD may load its
standard device images during startup. To choose a board, add
`-o radio.rx_device=FULL_SERIAL` to each daemon command. Automatic
selection requires exactly one B210. The serial field accepts a single
identifier up to 31 characters long using letters, digits, underscores
and hyphens.

The [bench INI](configs/fartd-rx.ini) sets 438.1 MHz
and disables TX, HELLO, traffic, TUN, signing and the control socket.
The requested receive frequency is `center_hz + freq_corr_hz - low_if_hz`.
Set it at startup. Leave `ctl_cmd` and `tx_device` empty, with RX sleep
and conjugation off. Profile 8 uses a 250000 S/s stream and blocks of
256 samples. A value of zero selects these defaults. Overrides in
`[profile 8]` take priority over `[radio]`.

## Sample clock and failure behavior

[device.c](device.c) requests a 32 MHz master clock, 25 dB receive gain
and a 1040-byte receive frame. It checks the board, clock, rate, antenna
and tuned frequency and logs the gain and maximum packet length. UHD
converts SC16 to complex floats. A read can span multiple packets.

The [capture thread](../rx_queue.c) starts on the first poll request.
Each block spans 1.024 ms or 32768 master ticks. The adapter converts
whole and fractional seconds separately to retain single-tick precision.
The station sample index is the tick offset from the first block divided
by 128. The host clock is used only for diagnostics.

Missing or invalid timestamps, gaps, repeated ticks, short reads, driver
errors or a full 32-block queue stop reception. The station sees the error
ahead of any backlog. Correct the cause and restart the daemon. Each
delivered block requires one local idle response. Active sends and bursts
return `EPERM`. The backend creates no UHD transmit stream.

See the UHD references for [B2x0 devices](https://files.ettus.com/manual/page_usrp_b200.html),
[RX streaming](https://files.ettus.com/manual/classuhd_1_1rx__streamer.html)
and [receive metadata](https://files.ettus.com/manual/structuhd_1_1rx__metadata__t.html).
