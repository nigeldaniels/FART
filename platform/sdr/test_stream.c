/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Drive the production worker threads one input block at a time. After
 * local blanking, play the captured TX into RX as an independent burst. */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "stream.h"
#include "fart/phy.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
enum { CAP = 2000000 };
static fart_cf32_t replay[CAP], burst[150000];
static uint8_t bytes[1500];

struct fake {
    sem_t credit;
    uint64_t tick, target, next;
    size_t n, pos, len;
    unsigned raw, unit, starts, ends, profile, frames;
    bool play, gap, bad_write, late, queried, closed;
};

static int start(void *arg) { return 0; }
static void release(void *arg) { ((struct fake *)arg)->closed = true; }
static void done(fart_radio_ctl_t *c) {}
static const struct fart_radio_ctl_ops ops = { .close = done };
static fart_radio_ctl_t owner = { .ops = &ops };

static int read_block(void *arg, fart_cf32_t *buf, uint64_t *tick)
{
    struct fake *f = arg;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec++;
    if (sem_timedwait(&f->credit, &until))
        return ETIMEDOUT;
    *tick = f->tick + f->gap;
    f->tick += f->raw * f->unit;
    if (f->play) {
        CHECK(f->pos + f->raw < CAP);
        memcpy(buf, replay + f->pos, f->raw * sizeof(*buf));
        f->pos += f->raw;
    }
    return 0;
}

static int now(void *arg, uint64_t *rx, uint64_t *tx)
{
    struct fake *f = arg;
    *rx = f->tick;
    *tx = f->tick + 137;
    if (f->late && f->queried)
        *tx += 1000000;
    f->queried = true;
    return 0;
}

static int write_chunk(void *arg, uint64_t t, const fart_cf32_t *x,
                       size_t n, bool first, bool last)
{
    struct fake *f = arg;
    CHECK(!f->ends && first == !f->starts && n && n + f->n < CAP);
    if (first) {
        f->target = f->next = t;
        f->starts++;
    }
    CHECK(t == f->next);
    f->next += n * f->unit;
    f->ends += last;
    if (f->bad_write)
        return EIO;
    float scale = f->unit == 1 ? 2048 : 32768;
    for (size_t i = 0; i < n; i++)
        replay[f->n++] = (roundf(crealf(x[i]) * scale) +
                          I * roundf(cimagf(x[i]) * scale)) / scale;
    return 0;
}

static void decoded(void *arg, const uint8_t *data, size_t n,
                    const struct fart_phy_rx_meta *m)
{
    struct fake *f = arg;
    CHECK(m->crc_ok && m->phy_id == f->profile);
    CHECK(n == f->len && !memcmp(data, bytes, n));
    f->frames++;
}

static fart_radio_t *make(struct fake *f, unsigned rate, unsigned modem, bool armed)
{
    f->raw = rate == 250000 ? 256 : 1024;
    f->unit = rate == 250000 ? 128 : 1;
    f->tick = (UINT64_C(1) << 45) + 7;
    CHECK(!sem_init(&f->credit, 0, 0));
    struct sdr_io io = { f, rate, f->unit, start, read_block, now, write_chunk, release };
    struct sdr_settings cfg = {
        .sample_rate = modem, .armed = armed, .level = 0.5f,
        .lead_us = 1024, .guard_us = 500, .watchdog_ms = 1500
    };
    fart_radio_t *r = sdr_open(&io, &cfg, &owner);
    CHECK(r && !f->closed);
    return r;
}

static int take(struct fake *f, fart_radio_t *r, struct fart_radio_block *b)
{
    struct pollfd p = { .fd = fart_radio_fd(r), .events = POLLIN };
    CHECK(!sem_post(&f->credit) && poll(&p, 1, 2000) == 1);
    return fart_radio_recv(r, b);
}

static void finish(struct fake *f, fart_radio_t *r)
{
    CHECK(!sem_post(&f->credit));
    fart_radio_close(r);
    CHECK(f->closed && !sem_destroy(&f->credit));
}

static struct sdr_stats wait_tx(fart_radio_t *r)
{
    struct sdr_stats s;
    for (int i = 0; i < 1000; i++) {
        sdr_stats_get(r, &s);
        if (!s.busy)
            return s;
        usleep(1000);
    }
    abort();
}

static void waveform(unsigned rate, unsigned id, size_t len)
{
    unsigned modem = fart_phy_profile_get(id)->sample_rate;
    unsigned block = modem == 62500 ? 64 : 256;
    unsigned ratio = rate / modem;
    unsigned tail = ratio == 16 ? 400 : ratio == 4 ? 80 : 0;
    struct fake f = { .profile = id, .len = len };
    fart_radio_t *r = make(&f, rate, modem, true);
    struct fart_phy_config pc = { modem, id, decoded, &f };
    fart_phy_t *phy = fart_phy_create(&pc);
    CHECK(phy);
    long n = phy->ops->modulate(phy, bytes, len, burst, 150000);
    CHECK(n > 33 && (size_t)n == phy->ops->airtime(phy, len));
    struct fart_radio_block b;
    CHECK(!take(&f, r, &b) && !b.sample_index);
    CHECK(fart_radio_recv(r, &b) < 0 && errno == EINPROGRESS);
    CHECK(fart_radio_send_burst(r, 0, burst, n, true, true) < 0 && errno == EINVAL);
    bool parts = len == 1500;
    int late = fart_radio_send_burst(r, block, burst, parts ? 33 : n, true, !parts);
    CHECK(late == (int)(block + tail / ratio));
    if (parts)
        CHECK(!fart_radio_send_burst(r, block, burst+33, n-33, false, true));
    CHECK(fart_radio_send_burst(r, block, burst, n, true, true) < 0 && errno == EBUSY);
    uint64_t target = f.tick + 137 + f.raw * f.unit;
    CHECK(!fart_radio_send(r, true, burst));
    struct sdr_stats s = wait_tx(r);
    CHECK(!s.fault && s.queued == 1 && s.submitted == 1 && s.rejected == 2);
    CHECK(f.starts == 1 && f.ends == 1 && f.target == target);
    CHECK(f.n == (size_t)n * ratio + tail);
    CHECK(fart_radio_send(r, false, NULL) < 0 && errno == EALREADY);
    for (unsigned i = 1; i < (unsigned)n / block + 6; i++) {
        CHECK(!take(&f, r, &b) && b.sample_index == i * block);
        CHECK(!fart_radio_send(r, i * block < (unsigned)n, burst + i * block));
    }
    sdr_stats_get(r, &s);
    CHECK(s.blanked && sdr_idle(r));
    memset(replay + f.n, 0, 16 * f.raw * sizeof(*replay));
    f.play = true;
    for (unsigned i = 0; i < f.n / f.raw + 10; i++) {
        CHECK(!take(&f, r, &b) && !b.blanked);
        phy->ops->receive(phy, b.iq, block, b.sample_index);
        CHECK(!fart_radio_send(r, false, NULL));
    }
    CHECK(f.frames == 1 && f.starts == 1 && f.ends == 1);
    struct fart_radio_stream next = { .sample_rate = modem == 62500 ? 250000 : 62500 };
    CHECK(!fart_radio_reopen(&r, &next, NULL, NULL));
    struct fart_radio_info info;
    CHECK(!fart_radio_get_info(r, &info) && info.sample_rate == next.sample_rate);
    CHECK(!take(&f, r, &b) && !b.sample_index);
    CHECK(!fart_radio_send(r, false, NULL));
    finish(&f, r);
    phy->ops->destroy(phy);
}

static void reserve_during_guard(void)
{
    struct fake f = {0};
    struct fart_radio_block b;
    fart_radio_t *r = make(&f, 250000, 250000, true);
    CHECK(!take(&f, r, &b));
    CHECK(fart_radio_send_burst(r, 256, burst, 256, true, true) == 256);
    CHECK(!fart_radio_send(r, true, burst) && wait_tx(r).submitted == 1);
    CHECK(!take(&f, r, &b) && !b.blanked);
    CHECK(!fart_radio_send(r, false, NULL));
    CHECK(!take(&f, r, &b) && b.blanked);
    /* First burst just ended. Guard still covers 125 samples, while
     * the next transmission starts 256 samples into the future. */
    f.starts = f.ends = 0;
    CHECK(fart_radio_send_burst(r, 768, burst, 256, true, true) == 256);
    CHECK(!fart_radio_send(r, true, burst) && wait_tx(r).submitted == 2);
    CHECK(!take(&f, r, &b) && b.blanked);
    CHECK(!fart_radio_send(r, false, NULL));
    finish(&f, r);
}

static void faults(void)
{
    struct fart_radio_block b;
    for (int i = 0; i < 6; i++) {
        struct fake f = { .bad_write = i == 1, .late = i == 2 };
        fart_radio_t *r = make(&f, 1000000, 250000, i != 0);
        CHECK(!take(&f, r, &b));
        if (i == 0 || i == 3) {
            CHECK(fart_radio_send_burst(r, 256, burst, 400000, true, true) < 0);
            CHECK(errno == (i == 0 ? EPERM : EMSGSIZE));
            CHECK(!fart_radio_send(r, false, NULL));
            f.gap = true;
            CHECK(take(&f, r, &b) < 0 && errno == EPROTO);
        } else {
            CHECK(fart_radio_send_burst(r, 256, burst, 600, true, true) > 0);
            CHECK(!fart_radio_send(r, i != 4, burst));
            struct sdr_stats s = wait_tx(r);
            if (i == 4)
                CHECK(s.cancelled && !f.starts);
            else if (i == 5) {
                CHECK(!take(&f, r, &b));
                CHECK(fart_radio_send(r, false, NULL) < 0 && errno == ECANCELED);
            } else {
                CHECK(s.tx_errors == 1 && !s.submitted);
                CHECK(s.fault == (i == 1 ? EIO : ETIME));
                CHECK(fart_radio_recv(r, &b) < 0 && errno == s.fault);
            }
        }
        finish(&f, r);
    }
}

int main(void)
{
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = i * 37 + 1;
    faults();
    reserve_during_guard();
    for (unsigned i = 1; i <= 13; i++) {
        for (unsigned rate = 250000; rate <= 1000000; rate *= 4) {
            waveform(rate, i, 96);
            waveform(rate, i, 1500);
        }
        printf("Profile %u passed both rates and lengths\n", i);
    }
    return 0;
}
