# USRP B210 receiver

The experimental `b210-rx` backend runs the FART profile 8 receiver on
Linux using the UHD C API. It uses channel 0, antenna RX2. Leave the RF
ports disconnected for the bench checks. They need one B210 with USB
access for the current user. They require no peer, RF cable, TUN or
transmitter.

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
ctest --test-dir "$BUILD" -R b210 --output-on-failure
"$FD" --check-config -c experiments/sdr-link/b210-rx.ini
```

The option defaults to OFF. Set `UHD_INCLUDE_DIR` and `UHD_LIBRARY` if
CMake cannot find a local installation. The same build can include
[bladeRF support](../bladerf/README.md) by enabling both options.
The CTests and configuration check run without a radio. The sample test
links simulated UHD calls directly into a separate executable.

## Receive

```sh
uhd_find_devices --args type=b200
python3 -B experiments/sdr-link/qualify_b210.py "$FD" --check-control
python3 -B experiments/sdr-link/qualify_b210.py "$FD"
```

The first script invocation checks two seconds of samples with a private
control socket. The second starts three separate 32-second runs with the
socket disabled. UHD may load its standard device images during startup.
Use `--serial FULL_SERIAL` for the scripts or
`-o radio.rx_device=FULL_SERIAL` for a direct daemon run. Automatic
selection requires exactly one B210. The serial field accepts a single
identifier up to 31 characters long using letters, digits, underscores
and hyphens.

The [bench INI](../../experiments/sdr-link/b210-rx.ini) sets 438.1 MHz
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

See the [bench results and test rationale](../../experiments/sdr-link/README.md#native-b210-receive-backend)
and the UHD references for [B2x0 devices](https://files.ettus.com/manual/page_usrp_b200.html),
[RX streaming](https://files.ettus.com/manual/classuhd_1_1rx__streamer.html)
and [receive metadata](https://files.ettus.com/manual/structuhd_1_1rx__metadata__t.html).
