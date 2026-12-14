# FART SDR development roadmap for the USRP B210 and bladeRF 2.0 micro

**Current status.** Native B210 and bladeRF receive and timed transmit
backends are implemented in the working tree. All 13 profiles exchanged
traffic with stock software in simulation. Both physical receivers passed
unarmed sweeps through all 13 profiles on one PC, one board at a time.
The [B210](b210-sdr-rx-results.txt) also passed two sets of 32-second
checks on profiles 8 and 1. See the [bladeRF and offline results](tx-results.txt),
[two-host guide](TWO_HOST_TEST.md) and [test design](TRANSMIT.md).

## Earlier feasibility snapshot

*The notes below describe the earlier experiments at revision `a0635f5`.
Their proposed implementation steps have since been superseded.*

At that point we had enough evidence to move from feasibility testing into development.

The good news is that FART already supports the IP networking we need for ICMP ping.

## 1. Our target architecture

```text
        Host A                         Host B
    ┌──────────────┐               ┌──────────────┐
    │ Linux        │               │ Linux        │
    │ 10.73.0.1    │               │ 10.73.0.2    │
    ├──────────────┤               ├──────────────┤
    │ radio0 (TUN) │               │ radio0 (TUN) │
    ├──────────────┤               ├──────────────┤
    │ Modified     │               │ Modified     │
    │ FART daemon  │               │ FART daemon  │
    ├──────────────┤               ├──────────────┤
    │ UHD backend  │               │ bladeRF      │
    │              │               │ backend      │
    └──────┬───────┘               └──────┬───────┘
           │ USB                          │ USB
    ┌──────┴───────┐               ┌──────┴───────┐
    │ USRP B210    │◄──── RF ─────►│ bladeRF 2.0  │
    │ 250 kS/s     │               │ 1 MS/s       │
    └──────────────┘               └──────────────┘
```

Using two computers also eliminates our concern about both radios competing for the same USB controller.

## 2. What we have proven

I performed additional experiments specifically targeting your ping objective.

| Test | Result |
|---|---|
| B210 continuous reception | ✅ Passed |
| bladeRF continuous reception | ✅ Passed with matched drivers |
| FART decoding against recorded B210 samples | ✅ Passed |
| FART decoding against recorded bladeRF samples | ✅ Passed |
| Simulated Ethernet bridging | ✅ Passed |
| Mixed sample-rate ICMP ping | ✅ Passed |
| ICMP simulation using live bladeRF receive samples | ✅ Passed with scheduling adjustments |
| Physical radio-to-radio communication | ⏳ Untested |

### Latest ping results

I ran two actual FART daemons in isolated Linux network namespaces, modeling the different sample rates of our radios.

| Direction | Sent | Received | Average latency |
|---|---:|---:|---:|
| B210 → bladeRF | 10 | 10 | 25.9 ms |
| bladeRF → B210 | 10 | 10 | 24.2 ms |

I also completed three consecutive successful runs using the physical bladeRF as the receive clock and noise source.

**These are genuine ICMP packets traveling through FART, with the radio link simulated digitally.** No physical RF transmission occurred.

We did encounter intermittent receive overflows and processing delays, which we need to address in the hardware implementation.

## 3. Development roadmap

| Phase | Objective | Status |
|---|---|---|
| 1 | Establish hardware compatibility | ✅ Complete |
| 2 | Validate mixed-rate FART networking | ✅ Complete in simulation |
| 3 | Implement bladeRF receive backend | Implemented |
| 4 | Implement B210 receive backend | Implemented |
| 5 | Implement timed transmission and turnaround | Implemented, tested in software |
| 6 | Demonstrate physical frame delivery in each direction | Pending |
| 7 | Establish bidirectional FART acknowledgements | Pending |
| 8 | Ping between two physical computers | Pending |
| 9 | Establish transparent Ethernet bridging | Pending |

## 4. Next hardware milestone

Repeat the [unarmed receiver check](TWO_HOST_TEST.md#3-check-each-receiver-without-a-peer)
on each intended PC. Use the B210 on host A and the bladeRF on host B.
Leave RF disconnected until both paths have been qualified. Then verify
frame delivery one direction at a time before testing ACKs and IP.

## 5. Our eventual success criterion

### On Host A

```bash
ping -I radio0 -c 10 10.73.0.2
```

### On Host B

```bash
ping -I radio0 -c 10 10.73.0.1
```

Both should receive replies exclusively through the physical FART radio link.

## 6. Saved experiments

I've saved the additional test code and detailed documentation in [experiments/sdr-link/](README.md).

- [Mixed-rate radio simulator](mixed_medium.py)
- [ICMP and Ethernet test runner](ethernet_sim.py)
- [bladeRF receive tests](bladerf_rx.py)
- [Detailed results and reproduction instructions](README.md#direct-icmp-with-different-sample-rates)

The largest remaining uncertainty is whether the USB-connected radios
meet the stock ACK deadlines consistently under load.
