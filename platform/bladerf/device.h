/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_BLADERF_DEVICE_H
#define FART_BLADERF_DEVICE_H

#include <libbladeRF.h>
#include "../rx_queue.h"

#if LIBBLADERF_API_VERSION != 0x02060000
#error "bladerf-rx requires the libbladeRF 2.6.0 headers"
#endif

#define BRF_RX BLADERF_CHANNEL_RX(0)
enum {
    BRF_RATE = 1000000,
    BRF_DECIM = 4,
    BRF_BLOCK = RX_BLOCK,
    BRF_RAW = BRF_BLOCK * BRF_DECIM,
    BRF_DEPTH = RX_DEPTH,
    BRF_TIMEOUT_MS = 250
};

/* Configure RX0 without starting the stream. The caller owns the handle. */
struct bladerf *brf_device_open(const char *serial, bladerf_frequency hz);

#endif
