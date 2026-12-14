/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test UHD burst packetization against local C symbols, without libuhd. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "device.h"
#include "../sdr/device.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
static const uint64_t epoch = UINT64_C(1700000000) * B210_MASTER - 7;
static bool armed, running, eob, timed, missing, stall, bad_rate;
static unsigned handles, ends, calls, count;
static double rx_hz, tx_hz;
static uhd_async_metadata_event_code_t event;
static const fart_cf32_t data[] = { 1, 2, 3, 4, 5, 6 };

static int stream(void *arg, bool on)
{
    CHECK(on != running);
    running = on;
    return 0;
}
static int now(void *arg, uint64_t *t) { *t = epoch; return 0; }
static void close_input(void *arg) { CHECK(!running && !handles); }

void *b210_input(const char *serial, double hz, const struct rx_source **out,
                 uhd_usrp_handle *h)
{
    static const struct rx_source input = {
        .stream = stream, .clock = now, .close = close_input
    };
    CHECK(!strcmp(serial, "mock"));
    *out = &input;
    *h = (uhd_usrp_handle)&rx_hz;
    return &rx_hz;
}

#define MAKE() do { CHECK(armed); *h = malloc(1); CHECK(*h); handles++; return 0; } while (0)
#define FREE() do { CHECK(*h); free(*h); *h = NULL; handles--; return 0; } while (0)
uhd_error uhd_tx_streamer_make(uhd_tx_streamer_handle *h) { MAKE(); }
uhd_error uhd_tx_streamer_free(uhd_tx_streamer_handle *h) { FREE(); }
uhd_error uhd_async_metadata_make(uhd_async_metadata_handle *h) { MAKE(); }
uhd_error uhd_async_metadata_free(uhd_async_metadata_handle *h) { FREE(); }
uhd_error uhd_tx_metadata_free(uhd_tx_metadata_handle *h) { FREE(); }
uhd_error uhd_usrp_set_tx_rate(uhd_usrp_handle h, double r, size_t c)
{ CHECK(armed && !c && r == B210_RATE); return 0; }
uhd_error uhd_usrp_get_tx_rate(uhd_usrp_handle h, size_t c, double *v)
{ *v = B210_RATE + bad_rate; return 0; }
uhd_error uhd_usrp_get_rx_rate(uhd_usrp_handle h, size_t c, double *v)
{ *v = B210_RATE; return 0; }
uhd_error uhd_usrp_get_master_clock_rate(uhd_usrp_handle h, size_t c, double *v)
{ *v = B210_MASTER; return 0; }
uhd_error uhd_usrp_set_tx_antenna(uhd_usrp_handle h, const char *s, size_t c)
{ CHECK(armed && !c && !strcmp(s, "TX/RX")); return 0; }
uhd_error uhd_usrp_get_tx_antenna(uhd_usrp_handle h, size_t c, char *s, size_t n)
{ snprintf(s, n, "TX/RX"); return 0; }
uhd_error uhd_usrp_set_rx_gain(uhd_usrp_handle h, double g, size_t c, const char *s)
{ CHECK(!c && g == 25); return 0; }
uhd_error uhd_usrp_get_rx_gain(uhd_usrp_handle h, size_t c, const char *s, double *v)
{ *v = 25; return 0; }
uhd_error uhd_usrp_set_tx_gain(uhd_usrp_handle h, double g, size_t c, const char *s)
{ CHECK(armed && !c && g == 5); return 0; }
uhd_error uhd_usrp_get_tx_gain(uhd_usrp_handle h, size_t c, const char *s, double *v)
{ *v = 5; return 0; }
uhd_error uhd_usrp_set_rx_freq(uhd_usrp_handle h, uhd_tune_request_t *r, size_t c,
                               uhd_tune_result_t *result)
{ CHECK(!c); rx_hz = r->target_freq; return 0; }
uhd_error uhd_usrp_set_tx_freq(uhd_usrp_handle h, uhd_tune_request_t *r, size_t c,
                               uhd_tune_result_t *result)
{ CHECK(armed && !c); tx_hz = r->target_freq; return 0; }
uhd_error uhd_usrp_get_rx_freq(uhd_usrp_handle h, size_t c, double *v)
{ *v = rx_hz; return 0; }
uhd_error uhd_usrp_get_tx_freq(uhd_usrp_handle h, size_t c, double *v)
{ *v = tx_hz; return 0; }
uhd_error uhd_usrp_get_tx_stream(uhd_usrp_handle h, uhd_stream_args_t *a,
                                 uhd_tx_streamer_handle tx)
{
    CHECK(tx && a->n_channels == 1 && !a->channel_list[0]);
    CHECK(!strcmp(a->cpu_format, "fc32") && !strcmp(a->otw_format, "sc16"));
    return 0;
}
uhd_error uhd_tx_metadata_make(uhd_tx_metadata_handle *h, bool time, int64_t sec,
                               double frac, bool start, bool end)
{
    CHECK(time == start && !(start && end));
    if (time)
        CHECK(sec * (uint64_t)B210_MASTER + llround(frac * B210_MASTER) == epoch);
    timed = time;
    eob = end;
    MAKE();
}
uhd_error uhd_tx_streamer_send(uhd_tx_streamer_handle h, const void **buf, size_t n,
                               uhd_tx_metadata_handle *md, double timeout, size_t *sent)
{
    CHECK(h && *md && running && timeout > 0 && eob == !n);
    CHECK(timed == (!calls && n));
    if (!n) {
        ++ends;
        *sent = 0;
    } else {
        CHECK(buf[0] == data + count && count + n <= 6);
        *sent = stall ? 0 : n > 2 ? 2 : n;
        count += *sent;
        ++calls;
    }
    return 0;
}
uhd_error uhd_tx_streamer_recv_async_msg(uhd_tx_streamer_handle h,
    uhd_async_metadata_handle *md, double timeout, bool *valid)
{
    CHECK(ends == 1 && *md && timeout > 0);
    *valid = !missing;
    return 0;
}
uhd_error uhd_async_metadata_event_code(uhd_async_metadata_handle h,
                                        uhd_async_metadata_event_code_t *code)
{ *code = event; return 0; }

int main(void)
{
    struct sdr_device dev;
    struct sdr_params p = { "mock", 438100000, 25, 5, false };
    struct sdr_io *io = &dev.io;
    CHECK(!sdr_b210(&dev, &p) && !io->start(io->dev));
    CHECK(io->write(io->dev, epoch, data, 1, true, true) && !calls);
    io->close(io->dev);
    p.armed = armed = bad_rate = true;
    CHECK(sdr_b210(&dev, &p) && !handles);
    bad_rate = false;
    for (int i = 0; i < 5; i++) {
        uint64_t rx, tx;
        calls = ends = count = 0;
        missing = i == 3;
        stall = i == 4;
        event = i == 1 ? UHD_ASYNC_METADATA_EVENT_CODE_UNDERFLOW :
                i == 2 ? UHD_ASYNC_METADATA_EVENT_CODE_TIME_ERROR :
                         UHD_ASYNC_METADATA_EVENT_CODE_BURST_ACK;
        CHECK(!sdr_b210(&dev, &p) && !io->start(io->dev));
        CHECK(!dev.tune(io->dev, p.hz + 100) && rx_hz == tx_hz);
        CHECK(!io->time(io->dev, &rx, &tx) && rx == epoch && tx == rx);
        CHECK(io->ticks_per_sample == 128);
        int rc = io->write(io->dev, tx, data, 4, true, false);
        if (stall)
            CHECK(rc == EIO && !count);
        else {
            CHECK(!rc && calls == 2 && !ends);
            rc = io->write(io->dev, tx + 512, data + 4, 2, false, true);
            CHECK(rc == (missing ? ETIMEDOUT : i == 2 ? ETIME : i == 1 ? EIO : 0));
            CHECK(count == 6 && calls == 3);
        }
        io->close(io->dev);
        CHECK(ends == 1 && !handles && !running);
    }
    return 0;
}
