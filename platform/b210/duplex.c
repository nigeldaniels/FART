/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "device.h"
#include "../sdr/device.h"
#include "log.h"

struct duplex {
    const struct rx_source *rx;
    void *input;
    uhd_usrp_handle board;
    uhd_tx_streamer_handle tx;
    uhd_async_metadata_handle event;
    bool started, in_burst;
};

static int start(void *arg)
{
    struct duplex *d = arg;
    d->started = !d->rx->stream(d->input, true);
    return d->started ? 0 : EIO;
}

static int receive(void *arg, fart_cf32_t *x, uint64_t *tick)
{
    struct duplex *d = arg;
    return d->rx->read(d->input, x, tick) ? errno : 0;
}

static int now(void *arg, uint64_t *rx, uint64_t *tx)
{
    struct duplex *d = arg;
    if (d->rx->clock(d->input, rx))
        return EIO;
    *tx = *rx;
    return 0;
}

static int tune(void *arg, uint64_t hz)
{
    struct duplex *d = arg;
    uhd_tune_request_t req = {
        .target_freq = hz, .rf_freq_policy = UHD_TUNE_REQUEST_POLICY_AUTO,
        .dsp_freq_policy = UHD_TUNE_REQUEST_POLICY_AUTO, .args = ""
    };
    uhd_tune_result_t result;
    double actual;
    if (uhd_usrp_set_rx_freq(d->board, &req, 0, &result) ||
        uhd_usrp_get_rx_freq(d->board, 0, &actual) || !(fabs(actual - hz) <= 1))
        return EIO;
    if (d->tx && (uhd_usrp_set_tx_freq(d->board, &req, 0, &result) ||
        uhd_usrp_get_tx_freq(d->board, 0, &actual) || !(fabs(actual - hz) <= 1)))
        return EIO;
    return 0;
}

/* A separate zero-length EOB keeps a partial send from terminating a
 * burst early. Only the first packet carries SOB and the hardware time. */
static int end_burst(struct duplex *d)
{
    uhd_tx_metadata_handle md;
    const fart_cf32_t zero = 0;
    const void *buf[] = { &zero };
    size_t sent;
    if (uhd_tx_metadata_make(&md, false, 0, 0, false, true))
        return EIO;
    int rc = uhd_tx_streamer_send(d->tx, buf, 0, &md, 0.1, &sent);
    uhd_tx_metadata_free(&md);
    if (rc)
        return EIO;
    d->in_burst = false;
    return 0;
}

static int transmit(void *arg, uint64_t tick, const fart_cf32_t *x,
                    size_t n, bool first, bool last)
{
    struct duplex *d = arg;
    if (!d->tx || first == d->in_burst)
        return EPROTO;
    while (n) {
        const void *buf[] = { x };
        uhd_tx_metadata_handle md;
        size_t sent;
        double frac = (tick % B210_MASTER) / (double)B210_MASTER;
        if (uhd_tx_metadata_make(&md, first, tick / B210_MASTER, frac, first, false))
            return EIO;
        d->in_burst = true;
        int rc = uhd_tx_streamer_send(d->tx, buf, n, &md, 0.1, &sent);
        uhd_tx_metadata_free(&md);
        if (rc || !sent || sent > n)
            return EIO;
        first = false;
        n -= sent;
        x += sent;
    }
    if (!last)
        return 0;
    if (end_burst(d))
        return EIO;
    bool valid;
    uhd_async_metadata_event_code_t code;
    if (uhd_tx_streamer_recv_async_msg(d->tx, &d->event, 0.5, &valid))
        return EIO;
    if (!valid)
        return ETIMEDOUT;
    if (uhd_async_metadata_event_code(d->event, &code))
        return EIO;
    if (code == UHD_ASYNC_METADATA_EVENT_CODE_BURST_ACK)
        return 0;
    fd_log(FD_LOG_ERROR, "b210: TX event 0x%x", (unsigned)code);
    return code == UHD_ASYNC_METADATA_EVENT_CODE_TIME_ERROR ? ETIME : EIO;
}

static void release(void *arg)
{
    struct duplex *d = arg;
    if (d->in_burst)
        end_burst(d);
    if (d->started)
        d->rx->stream(d->input, false);
    if (d->event)
        uhd_async_metadata_free(&d->event);
    if (d->tx)
        uhd_tx_streamer_free(&d->tx);
    d->rx->close(d->input);
    free(d);
}

int sdr_b210(struct sdr_device *out, const struct sdr_params *p)
{
    struct duplex *d = calloc(1, sizeof(*d));
    if (!d)
        return ENOMEM;
    d->input = b210_input(p->serial, p->hz, &d->rx, &d->board);
    if (!d->input) {
        int e = errno;
        free(d);
        return e;
    }
    double rx, tx, rate, master;
    char ant[32] = "";
    size_t channel = 0;
    uhd_stream_args_t stream = {
        .cpu_format = "fc32", .otw_format = "sc16", .args = "",
        .channel_list = &channel, .n_channels = 1
    };
    if (uhd_usrp_set_rx_gain(d->board, p->rx_gain, 0, "") ||
        uhd_usrp_get_rx_gain(d->board, 0, "", &rx) || rx != p->rx_gain)
        goto fail;
    if (p->armed && (uhd_usrp_set_tx_rate(d->board, B210_RATE, 0) ||
        uhd_usrp_set_tx_antenna(d->board, "TX/RX", 0) ||
        uhd_tx_streamer_make(&d->tx) || uhd_async_metadata_make(&d->event) ||
        tune(d, p->hz) ||
        uhd_usrp_set_tx_gain(d->board, p->tx_gain, 0, "") ||
        uhd_usrp_get_tx_gain(d->board, 0, "", &tx) || tx != p->tx_gain ||
        uhd_usrp_get_tx_rate(d->board, 0, &rate) || rate != B210_RATE ||
        uhd_usrp_get_rx_rate(d->board, 0, &rate) || rate != B210_RATE ||
        uhd_usrp_get_master_clock_rate(d->board, 0, &master) || master != B210_MASTER ||
        uhd_usrp_get_tx_antenna(d->board, 0, ant, sizeof(ant)-1) ||
        strcmp(ant, "TX/RX") || uhd_usrp_get_tx_stream(d->board, &stream, d->tx)))
        goto fail;
    *out = (struct sdr_device){
        .io = { d, B210_RATE, B210_MASTER / B210_RATE, start, receive,
                now, transmit, release }, .tune = tune
    };
    return 0;
fail:
    release(d);
    return EIO;
}
