# bladeRF 2.0 micro receiver

The experimental `bladerf-rx` backend feeds USB samples into the existing
`fartd` PHY and MAC on Linux. It uses RX0 only. Keep the RF ports disconnected
for this bench test. No second radio, cable, RF helper, SoapySDR plugin, TUN
device or root access is needed. The user running the test needs USB access
to the board and the board needs a configured FPGA.

## Build and test

Use matching libbladeRF 2.6.0 headers and runtime. The receive metadata
format changed between the two versions tried on this host. See the
[driver experiments](../../experiments/sdr-link/README.md#bladerf-receive-continuity-and-driver-diagnosis)
for details. With a matching system installation, omit both `-DBLADERF_*`
arguments and the local driver build below.

From the repository root, on a machine with the normal FART build dependencies,
Git, CMake 3.x and libusb development headers, build locally with these commands.

```sh
RUN=$(mktemp -d)
git clone --depth 1 --branch libbladeRF_v2.6.0 --recurse-submodules --shallow-submodules https://github.com/Nuand/bladeRF.git "$RUN/Nuand"
cmake -S "$RUN/Nuand/host" -B "$RUN/host-build" -DBUILD_DOCUMENTATION=OFF
cmake --build "$RUN/host-build" --target libbladerf_shared -j4

BUILD="$RUN/fart-build"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DFART_PLATFORM_BLADERF=ON \
  -DBLADERF_INCLUDE_DIR="$RUN/Nuand/host/libraries/libbladeRF/include" \
  -DBLADERF_LIBRARY="$RUN/host-build/output/libbladeRF.so"
cmake --build "$BUILD" -j4
FD="$BUILD/src/daemon/fartd"
ldd "$FD" | grep bladeRF
ctest --test-dir "$BUILD" -R bladerf --output-on-failure
"$FD" --check-config -c experiments/sdr-link/bladerf-rx.ini
```

The bladeRF CTests run without a board. They check simulated samples, startup
settings and the daemon's control commands. The runtime version check happens
on a real open, before looking for a device. The build option defaults to OFF,
which omits the dependency and the backend.

## Receive

```sh
"$FD" -c experiments/sdr-link/bladerf-rx.ini -x 2
python3 experiments/sdr-link/qualify_bladerf.py "$FD"
```

The [bench configuration](../../experiments/sdr-link/bladerf-rx.ini) tunes
438.1 MHz, requests 20 dB manual gain and disables transmit, HELLO, test traffic,
networking, signing and the control socket. These settings are for this isolated
receiver check. With multiple boards use `-o radio.rx_device=FULL_SERIAL`
for the daemon or `--serial FULL_SERIAL` for the runner. Selection must match
one board exactly. Change tuning at startup with `radio.center_hz`. The LO
includes `radio.freq_corr_hz` and subtracts `phy.low_if_hz`.

The backend accepts profile 8 only. The effective `radio_rate` and `block_len`
must be 1000000 and 256 respectively, or zero for those defaults. A
`[profile 8]` value takes priority over `[radio]`. Leave `ctl_cmd` and
`tx_device` empty and keep RX sleep and conjugation off. Both active
sample blocks and bursts return `EPERM`. An idle reply acknowledges a
received block locally without calling a transmit API.

If you enable the control socket, the daemon refuses `tx on`, starting test
traffic and switching to a different profile. The `bladerf_control` test
loads the bench configuration and sends those commands directly to the
parser. It checks the replies and verifies that TX and traffic stay off
and no profile change is queued, even for another 250 kS/s profile.

## Data path

The first poll descriptor request starts the capture thread after station
setup. The native synchronous RX stream uses 32 buffers of 4096 samples and
16 transfers. Each read must contain 1024 complex SC16 Q11 samples and
start exactly 1024 hardware ticks after the previous read. Dividing both
components by 2048 converts them to complex float. A continuous FIR
decimator produces 256 samples at 250 kS/s every 1.024 ms. The first
sample index is zero, then the hardware tick difference divided by four.

A semaphore eventfd makes queued blocks pollable. The ring holds 32 blocks
(32.768 ms). The station keeps its own copy until the next receive. A
short read, timestamp discontinuity, overrun, full queue or device error
ends the stream. Any queued data gives way to that error. Restart the
daemon after correcting the cause.

See the [qualification procedure and measurements](../../experiments/sdr-link/README.md#native-bladerf-receive-backend)
for the timing definitions and the limits of this test.
