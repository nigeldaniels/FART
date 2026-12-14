/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Only the board opener and the libbladeRF symbols are replaced. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "device.h"
#include "../sdr/device.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
#define TX BLADERF_CHANNEL_TX(0)
static bool armed, on[2], mismatch;
static unsigned closes, writes;
static int gains[2];
static uint64_t tuned[2];
static const uint64_t epoch = UINT64_C(1) << 38;

struct bladerf *brf_device_open(const char *serial, bladerf_frequency hz)
{
    CHECK(!strcmp(serial, "mock") && hz == 438100000);
    return (struct bladerf *)tuned;
}
void bladerf_close(struct bladerf *d)
{
    CHECK(!on[0] && !on[1]);
    closes++;
}
const char *bladerf_strerror(int e) { return "injected fault"; }
int bladerf_set_frequency(struct bladerf *d, bladerf_channel c, bladerf_frequency hz)
{
    CHECK(c == BRF_RX || (armed && c == TX));
    tuned[c] = hz;
    return 0;
}
int bladerf_get_frequency(struct bladerf *d, bladerf_channel c, bladerf_frequency *v)
{
    *v = tuned[c];
    return 0;
}
int bladerf_get_gain_range(struct bladerf *d, bladerf_channel c,
                           const struct bladerf_range **r)
{
    static const struct bladerf_range range = { -23750, 66000, 250, 0.001f };
    *r = &range;
    return 0;
}
int bladerf_set_gain(struct bladerf *d, bladerf_channel c, bladerf_gain g)
{
    CHECK(c == BRF_RX || (armed && c == TX));
    gains[c] = g;
    return 0;
}
int bladerf_get_gain(struct bladerf *d, bladerf_channel c, bladerf_gain *g)
{
    CHECK(on[c]); /* inactive RX0 can still report the previous gain */
    *g = gains[c] + (mismatch && c == TX);
    return 0;
}
int bladerf_set_sample_rate(struct bladerf *d, bladerf_channel c,
                            bladerf_sample_rate r, bladerf_sample_rate *a)
{
    CHECK(armed && c == TX && r == BRF_RATE);
    *a = r;
    return 0;
}
int bladerf_get_sample_rate(struct bladerf *d, bladerf_channel c, bladerf_sample_rate *a)
{
    *a = BRF_RATE;
    return 0;
}
int bladerf_sync_config(struct bladerf *d, bladerf_channel_layout layout,
                        bladerf_format fmt, unsigned count, unsigned size,
                        unsigned transfers, unsigned ms)
{
    CHECK(armed && layout == BLADERF_TX_X1 && fmt == BLADERF_FORMAT_SC16_Q11_META);
    CHECK(count > transfers && size % 1024 == 0 && ms);
    return 0;
}
int bladerf_enable_module(struct bladerf *d, bladerf_channel c, bool enable)
{
    CHECK(c == BRF_RX || (armed && c == TX && on[BRF_RX]));
    CHECK(on[c] != enable);
    on[c] = enable;
    return 0;
}
int bladerf_get_timestamp(struct bladerf *d, bladerf_direction dir, bladerf_timestamp *t)
{
    CHECK(on[BRF_RX] && on[TX]);
    *t = epoch - (dir == BLADERF_TX ? 777 : 0);
    return 0;
}
int bladerf_sync_rx(struct bladerf *d, void *buf, unsigned n,
                    struct bladerf_metadata *m, unsigned ms)
{
    CHECK(n == BRF_RAW && ms && on[BRF_RX] && m->flags == (UINT32_C(1) << 31));
    memset(buf, 0, n * 4);
    ((int16_t *)buf)[1] = -1024;
    m->actual_count = n;
    m->timestamp = epoch;
    return 0;
}
int bladerf_sync_tx(struct bladerf *d, const void *buf, unsigned n,
                    struct bladerf_metadata *m, unsigned ms)
{
    const int16_t *v = buf;
    CHECK(armed && on[TX] && ms && n == 2);
    CHECK(v[0] == 2047 && v[1] == -2048 && v[2] == 512 && v[3] == -512);
    CHECK(m->timestamp == epoch + 2 * writes);
    uint32_t flags = (writes != 1 ? BLADERF_META_FLAG_TX_BURST_START : 0) |
                     (writes ? BLADERF_META_FLAG_TX_BURST_END : 0);
    CHECK(m->flags == flags);
    return ++writes == 3 ? BLADERF_ERR_TIME_PAST : 0;
}

int main(void)
{
    struct sdr_device dev;
    struct sdr_io *io = &dev.io;
    struct sdr_params p = { "mock", 438100000, 20, -12, false };
    fart_cf32_t iq[BRF_RAW];
    const fart_cf32_t data[] = { 1 - I, 0.25f - 0.25f * I };
    uint64_t rx, tx;
    CHECK(!sdr_bladerf(&dev, &p) && !io->start(io->dev));
    CHECK(!io->read(io->dev, iq, &rx) && rx == epoch && iq[0] == -0.5f * I);
    CHECK(io->write(io->dev, epoch, data, 2, true, true) && !writes);
    io->close(io->dev);

    p.armed = armed = true;
    p.tx_gain = -24;
    CHECK(sdr_bladerf(&dev, &p) && closes == 2);
    p.tx_gain = -12;
    mismatch = true;
    CHECK(!sdr_bladerf(&dev, &p) && io->start(io->dev) == EIO);
    io->close(io->dev);
    mismatch = false;
    CHECK(!sdr_bladerf(&dev, &p) && !io->start(io->dev));
    CHECK(!dev.tune(io->dev, p.hz + 10) && tuned[TX] == tuned[BRF_RX]);
    CHECK(!io->time(io->dev, &rx, &tx) && tx == epoch - 777 && rx == epoch);
    CHECK(!io->write(io->dev, epoch, data, 2, true, false));
    CHECK(!io->write(io->dev, epoch + 2, data, 2, false, true));
    CHECK(io->write(io->dev, epoch + 4, data, 2, true, true) == ETIME);
    io->close(io->dev);
    CHECK(writes == 3 && closes == 4);
    return 0;
}
