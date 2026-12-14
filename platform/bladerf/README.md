# bladeRF 2.0 micro

The experimental `bladerf` backend uses libbladeRF on Linux. Its
[station configuration](configs/fartd.ini) runs all 13 FART profiles at
a fixed device rate of 1 MS/s. The driver receives on RX0 and sets up
timed bursts on TX0 only when explicitly armed. The example leaves TX
disabled. Hardware checks so far cover reception only.

Use the separate `bladerf-rx` backend for a profile 8 receive check.
It needs a configured FPGA and USB access for the current user and works
without a peer or TUN.

## Build and test

Use matching libbladeRF 2.6.0 headers and runtime. The driver checks
both versions because it relies on timestamped receive metadata.
With a matching system installation, omit both `-DBLADERF_*` arguments
and the local driver build below.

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
ctest --test-dir "$BUILD" -R 'bladerf|radio_sdr_stream' --output-on-failure
"$FD" --check-config -c platform/bladerf/configs/fartd.ini
"$FD" --check-config -c platform/bladerf/configs/fartd-rx.ini
```

The bladeRF CTests run without a board. They check simulated samples, startup
settings and the daemon's control commands. The runtime version check happens
on a real open, before looking for a device. The build option defaults to OFF,
which omits the dependency and the backend.

## Receive with bladerf-rx

```sh
"$FD" -c platform/bladerf/configs/fartd-rx.ini -x 2
"$FD" -c platform/bladerf/configs/fartd-rx.ini -x 32
```

Run the two-second check first, then inspect the 32-second summary for
`fault=none` and equal `delivered` and `idle` counts.
The [bench configuration](configs/fartd-rx.ini) tunes
438.1 MHz, requests 20 dB manual gain and disables transmit, HELLO, test traffic,
networking, signing and the control socket. These settings are for this isolated
receiver check. With multiple boards use `-o radio.rx_device=FULL_SERIAL`
on both daemon commands. Selection must match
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
