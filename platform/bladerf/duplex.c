/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include "device.h"
#include "../sdr/device.h"
#include "log.h"

#define TX BLADERF_CHANNEL_TX(0)

struct duplex {
    struct bladerf *board;
    bool armed, rx_on, tx_on;
    int rx_gain, tx_gain;
    int64_t offset;
};

/* libbladeRF clamps gains outside the band-specific range. Do not
 * accept a silently increased TX gain, even on initial configuration. */
static int set_gain(struct duplex *d, bladerf_channel ch, int gain)
{
    const struct bladerf_range *r;
    if (bladerf_get_gain_range(d->board, ch, &r) || !r || !(r->scale > 0) ||
        gain < r->min * r->scale || gain > r->max * r->scale)
        return ERANGE;
    return bladerf_set_gain(d->board, ch, gain) ? EIO : 0;
}

static int check_gain(struct duplex *d, bladerf_channel ch, int expected)
{
    int gain;
    if (bladerf_get_gain(d->board, ch, &gain) || gain != expected) {
        fd_log(FD_LOG_ERROR, "bladerf: cannot verify %s gain %d dB",
               ch == TX ? "TX" : "RX", expected);
        return EIO;
    }
    return 0;
}

static int tune(void *arg, uint64_t hz)
{
    struct duplex *d = arg;
    bladerf_frequency actual;
    if (bladerf_set_frequency(d->board, BRF_RX, hz) ||
        bladerf_get_frequency(d->board, BRF_RX, &actual) || actual != hz ||
        set_gain(d, BRF_RX, d->rx_gain) ||
        (d->rx_on && check_gain(d, BRF_RX, d->rx_gain)))
        return EIO;
    if (d->armed && (bladerf_set_frequency(d->board, TX, hz) ||
        bladerf_get_frequency(d->board, TX, &actual) || actual != hz ||
        set_gain(d, TX, d->tx_gain) ||
        (d->tx_on && check_gain(d, TX, d->tx_gain))))
        return EIO;
    return 0;
}

/* Bracket the TX counter read with RX reads. Use the tightest interval
 * at stream startup. Both clocks advance at 1 MHz. This coarse mapping
 * is for local blanking, never for selecting an absolute host time. */
static int start(void *arg)
{
    struct duplex *d = arg;
    if (bladerf_enable_module(d->board, BRF_RX, true))
        return EIO;
    d->rx_on = true;
    /* Inactive channels may still report the previous gain. */
    if (check_gain(d, BRF_RX, d->rx_gain))
        return EIO;
    if (!d->armed)
        return 0;
    if (bladerf_enable_module(d->board, TX, true))
        return EIO;
    d->tx_on = true;
    if (check_gain(d, TX, d->tx_gain))
        return EIO;
    uint64_t best = UINT64_MAX;
    for (unsigned i = 0; i < 5; i++) {
        uint64_t a, t, b;
        if (bladerf_get_timestamp(d->board, BLADERF_RX, &a) ||
            bladerf_get_timestamp(d->board, BLADERF_TX, &t) ||
            bladerf_get_timestamp(d->board, BLADERF_RX, &b) ||
            b < a || b > INT64_MAX || t > INT64_MAX)
            return EIO;
        if (b - a < best) {
            best = b - a;
            d->offset = (int64_t)t - (int64_t)(a + best / 2);
        }
    }
    fd_log(FD_LOG_INFO, "bladerf: TX-RX offset=%lld ticks span=%llu",
           (long long)d->offset, (unsigned long long)best);
    return best > 1000 ? ETIME : 0;
}

static int now(void *arg, uint64_t *rx, uint64_t *tx)
{
    struct duplex *d = arg;
    if (!d->tx_on || bladerf_get_timestamp(d->board, BLADERF_TX, tx))
        return EIO;
    *rx = *tx - (uint64_t)d->offset;
    return 0;
}

static int receive(void *arg, fart_cf32_t *x, uint64_t *tick)
{
    struct duplex *d = arg;
    int16_t raw[2 * BRF_RAW];
    struct bladerf_metadata md = { .flags = UINT32_C(1) << 31 };
    int rc = bladerf_sync_rx(d->board, raw, BRF_RAW, &md, BRF_TIMEOUT_MS);
    if (rc)
        return rc == BLADERF_ERR_TIMEOUT ? ETIMEDOUT : EIO;
    if (md.actual_count != BRF_RAW || (md.status & BLADERF_META_STATUS_OVERRUN))
        return EOVERFLOW;
    *tick = md.timestamp;
    for (size_t i = 0; i < BRF_RAW; i++)
        x[i] = (raw[2*i] + I * raw[2*i+1]) / 2048.0f;
    return 0;
}

static int16_t q11(float v)
{
    return (int16_t)lrintf(fminf(2047, fmaxf(-2048, v * 2048)));
}

static int transmit(void *arg, uint64_t tick, const fart_cf32_t *x,
                    size_t n, bool first, bool last)
{
    struct duplex *d = arg;
    int16_t raw[2 * 4096];
    if (!d->tx_on || n > 4096)
        return EINVAL;
    for (size_t i = 0; i < n; i++) {
        raw[2*i] = q11(crealf(x[i]));
        raw[2*i+1] = q11(cimagf(x[i]));
    }
    struct bladerf_metadata md = {
        .timestamp = tick,
        .flags = (first ? BLADERF_META_FLAG_TX_BURST_START : 0) |
                 (last ? BLADERF_META_FLAG_TX_BURST_END : 0)
    };
    int rc = bladerf_sync_tx(d->board, raw, n, &md, BRF_TIMEOUT_MS);
    if (rc) {
        fd_log(FD_LOG_ERROR, "bladerf: timed write: %s", bladerf_strerror(rc));
        return rc == BLADERF_ERR_TIME_PAST ? ETIME : EIO;
    }
    /* 2.6 flushes and zero-pads on BURST_END. A successful write
     * means submitted, without a device acknowledgement. */
    return 0;
}

static void release(void *arg)
{
    struct duplex *d = arg;
    if (d->tx_on)
        bladerf_enable_module(d->board, TX, false);
    if (d->rx_on)
        bladerf_enable_module(d->board, BRF_RX, false);
    bladerf_close(d->board);
    free(d);
}

int sdr_bladerf(struct sdr_device *out, const struct sdr_params *p)
{
    struct duplex *d = calloc(1, sizeof(*d));
    if (!d)
        return ENOMEM;
    d->board = brf_device_open(p->serial, p->hz);
    if (!d->board) {
        int e = errno;
        free(d);
        return e;
    }
    d->armed = p->armed;
    d->rx_gain = p->rx_gain;
    d->tx_gain = p->tx_gain;
    unsigned rate;
    if (d->armed && (bladerf_set_sample_rate(d->board, TX, BRF_RATE, &rate) ||
        bladerf_get_sample_rate(d->board, TX, &rate) || rate != BRF_RATE ||
        bladerf_get_sample_rate(d->board, BRF_RX, &rate) || rate != BRF_RATE))
        goto fail;
    if (tune(d, p->hz) ||
        (d->armed && bladerf_sync_config(d->board, BLADERF_TX_X1,
                       BLADERF_FORMAT_SC16_Q11_META, 16, 1024, 8, 1000)))
        goto fail;
    *out = (struct sdr_device){
        .io = { d, BRF_RATE, 1, start, receive, now, transmit, release },
        .tune = tune
    };
    return 0;
fail:
    release(d);
    return EIO;
}
