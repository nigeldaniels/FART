/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pollable profile 8 receive queue for the experimental USB receivers. */
#ifndef FART_RX_QUEUE_H
#define FART_RX_QUEUE_H

#include "fart/radio.h"

enum { RX_RATE = 250000, RX_BLOCK = 256, RX_DEPTH = 32 };

struct rx_source {
    const char *name;
    uint32_t radio_rate;  /* complex samples/s before host decimation */
    uint32_t ticks_us;    /* whole hardware timestamp ticks per us */
    int (*stream)(void *dev, bool start);
    /* One complete RX_BLOCK of modem samples and its first hardware tick.
     * Return NULL on success or a static fault name and set errno. */
    const char *(*read)(void *dev, fart_cf32_t *iq, uint64_t *tick);
    int (*clock)(void *dev, uint64_t *tick);
    void (*close)(void *dev);
};

/* Takes ownership of dev even on failure. source must have static lifetime.
 * Only the worker makes streaming calls, and close runs after it joins. */
fart_radio_t *rx_queue_open(const struct rx_source *source, void *dev);

/* For timing experiments on this queue only. Between recv and its idle
 * response, the estimated exclusive block end in CLOCK_MONOTONIC us.
 * Returns -1 when there is no pending block. */
int64_t rx_queue_block_end_us(fart_radio_t *radio);

#endif
