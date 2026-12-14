/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <stdlib.h>

#include "device.h"
#include "fart/dsp.h"
#include "log.h"
#include "rx.h"

/* libbladeRF 2.6 defines RX_NOW as (1 << 31), a signed overflow in C.
 * Compare in the preprocessor (intmax_t), use the unsigned bit at runtime. */
#define RX_NOW (UINT32_C(1) << 31)
#if BLADERF_META_FLAG_RX_NOW != RX_NOW
#error "Unexpected libbladeRF RX_NOW flag"
#endif

struct input {
    struct bladerf *dev;
    fart_fir_decim_t *fir;
};

static int stream(void *user, bool start)
{
    struct input *r = user;
    int rc = bladerf_enable_module(r->dev, BRF_RX, start);
    if (rc)
        fd_log(FD_LOG_ERROR, "bladerf-rx: %s RX0: %s",
               start ? "enable" : "disable", bladerf_strerror(rc));
    return rc;
}

static int read_clock(void *user, uint64_t *tick)
{
    struct input *r = user;
    return bladerf_get_timestamp(r->dev, BLADERF_RX, tick);
}

static const char *read_block(void *user, fart_cf32_t *iq, uint64_t *tick)
{
    struct input *r = user;
    int16_t raw[2 * BRF_RAW];
    fart_cf32_t in[BRF_RAW];
    struct bladerf_metadata m = { .flags = RX_NOW };
    int rc = bladerf_sync_rx(r->dev, raw, BRF_RAW, &m, BRF_TIMEOUT_MS);
    if (rc) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: read: %s", bladerf_strerror(rc));
        if (rc == BLADERF_ERR_TIMEOUT) {
            errno = ETIMEDOUT;
            return "timeout";
        }
        errno = rc == BLADERF_ERR_NODEV ? ENODEV : EIO;
        return "device";
    }
    if (m.status & BLADERF_META_STATUS_OVERRUN) {
        errno = EOVERFLOW;
        return "overrun";
    }
    if (m.actual_count != BRF_RAW) {
        errno = EIO;
        return "invalid_count";
    }
    *tick = m.timestamp;
    for (unsigned i = 0; i < BRF_RAW; i++)
        in[i] = (raw[2*i] + I * raw[2*i + 1]) / 2048.0f;
    fart_fir_decim_execute_block(r->fir, in, BRF_BLOCK, iq);
    return NULL;
}

static void close_input(void *user)
{
    struct input *r = user;
    if (r->dev)
        bladerf_close(r->dev);
    fart_fir_decim_destroy(r->fir);
    free(r);
}

fart_radio_t *brf_rx_open(const char *serial, uint64_t hz)
{
    static const struct rx_source source = {
        .name = "bladerf-rx", .radio_rate = BRF_RATE, .ticks_us = 1,
        .stream = stream, .read = read_block, .clock = read_clock,
        .close = close_input
    };
    struct input *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->fir = fart_fir_decim_create(BRF_DECIM, FART_FE_STREAM_FIR_M,
                                    FART_FE_STREAM_FIR_AS);
    if (!r->fir) {
        free(r);
        return NULL;
    }
    /* Measure the DC gain once and keep the filter history across blocks. */
    fart_cf32_t ones[BRF_DECIM] = { 1, 1, 1, 1 }, gain;
    for (unsigned i = 0; i <= 2 * FART_FE_STREAM_FIR_M; i++)
        fart_fir_decim_execute(r->fir, ones, &gain);
    fart_fir_decim_set_scale(r->fir, 1.0f / crealf(gain));
    fart_fir_decim_reset(r->fir);
    r->dev = brf_device_open(serial, hz);
    if (r->dev)
        return rx_queue_open(&source, r);
    int err = errno;
    close_input(r);
    errno = err;
    return NULL;
}
