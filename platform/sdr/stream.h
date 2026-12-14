/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_SDR_STREAM_H
#define FART_SDR_STREAM_H

#include <stdatomic.h>
#include "fart/radio.h"

/* All timestamps here are device ticks. A read is exactly 1024 us.
 * RX and TX may have different epochs but must run at the same rate.
 * The stream owns the device on success. stop/close run after both joins.
 * Driver callbacks return 0 or a positive errno and use finite timeouts. */
struct sdr_io {
    void *dev;
    unsigned rate, ticks_per_sample;
    int (*start)(void *);
    int (*read)(void *, fart_cf32_t *, uint64_t *rx);
    int (*time)(void *, uint64_t *rx, uint64_t *tx);
    int (*write)(void *, uint64_t tx, const fart_cf32_t *, size_t,
                 bool first, bool last);
    void (*close)(void *);
};

struct sdr_settings {
    unsigned sample_rate, lead_us, guard_us, watchdog_ms;
    float level;
    bool armed, rx_conj, tx_conj;
};

struct sdr_stats {
    uint64_t blocks, blanked, gaps, high_water, queued, submitted, rejected;
    uint64_t late, max_late_us, clipped, watchdog, cancelled, tx_errors;
    int fault;
    bool busy;
};

fart_radio_t *sdr_open(const struct sdr_io *, const struct sdr_settings *,
                       fart_radio_ctl_t *owner);
void sdr_stats_get(fart_radio_t *, struct sdr_stats *);
bool sdr_idle(fart_radio_t *);

#endif
