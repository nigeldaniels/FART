/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_SDR_DEVICE_H
#define FART_SDR_DEVICE_H
#include "stream.h"

struct sdr_device {
    struct sdr_io io;
    int (*tune)(void *, uint64_t hz);
};

struct sdr_params {
    const char *serial;
    uint64_t hz;
    int rx_gain, tx_gain;
    bool armed;
};

int sdr_b210(struct sdr_device *, const struct sdr_params *);
int sdr_bladerf(struct sdr_device *, const struct sdr_params *);
#endif
