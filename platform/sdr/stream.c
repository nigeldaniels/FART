/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hardware paced half duplex. RX keeps running during a burst. The station
 * reserves one burst at send_burst(), then commits it at the first active
 * send(). Later sends account for blocks, never submit the samples again. */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "fart/dsp.h"
#include "radio_internal.h"
#include "stream.h"

enum { DEPTH = 32, MAX_RAW = 1024, CHUNK = 256, M = FART_FE_STREAM_FIR_M };

struct fir {
    fart_fir_decim_t *rx;
    fart_fir_interp_t *tx;
};

struct raw_block {
    uint64_t tick;
    fart_cf32_t iq[MAX_RAW];
};

struct stream {
    struct fart_radio base;
    struct sdr_io io;
    struct sdr_settings cfg;
    fart_radio_ctl_t *owner;

    pthread_mutex_t lock;
    pthread_cond_t work;
    pthread_t rx, tx;
    bool rx_started, tx_started, stop, job;
    int fd;
    struct raw_block ring[DEPTH];
    unsigned head, used;
    struct sdr_stats stats;

    /* Station thread, changed only between exchanges. */
    struct fir fir[2];
    unsigned stages, ratio, block, delay;
    fart_cf32_t iq[CHUNK];
    uint64_t index, boundary, mute_from, mute_to, previous_guard;
    bool pending, assembling, ready;
    size_t remaining;
    /* While busy the worker owns the immutable burst and the TX filters. */
    uint64_t target, rx_target;
    fart_cf32_t *burst;
    size_t len, capacity;
};

static int error(int e)
{
    errno = e;
    return -1;
}

static void signal_fd(struct stream *s)
{
    while (eventfd_write(s->fd, 1) < 0 && errno == EINTR)
        ;
}

static void fail_locked(struct stream *s, int e)
{
    if (!s->stats.fault) {
        s->stats.fault = e == EAGAIN ? EIO : e;
        s->stop = true;
        signal_fd(s);
        pthread_cond_signal(&s->work);
    }
}

static void *capture(void *arg)
{
    struct stream *s = arg;
    int e = s->io.start(s->io.dev);
    uint64_t expected = 0;
    const uint64_t step = (s->io.rate == 250000 ? 256 : 1024) * s->io.ticks_per_sample;
    for (;;) {
        struct raw_block b = {0};
        if (!e)
            e = s->io.read(s->io.dev, b.iq, &b.tick);
        pthread_mutex_lock(&s->lock);
        if (!s->stop && !e && ((expected && expected != b.tick) ||
                               b.tick > UINT64_MAX - step)) {
            e = EPROTO;
            s->stats.gaps++;
        }
        if (!s->stop && !e && s->used == DEPTH)
            e = ENOBUFS;
        if (s->stop || e) {
            if (!s->stop)
                fail_locked(s, e);
            pthread_mutex_unlock(&s->lock);
            break;
        }
        expected = b.tick + step;
        s->ring[(s->head + s->used) % DEPTH] = b;
        if (++s->used > s->stats.high_water)
            s->stats.high_water = s->used;
        signal_fd(s);
        pthread_mutex_unlock(&s->lock);
    }
    return NULL;
}

/* Each 4x stage delays the centre by 4*M samples at its faster rate.
 * Two stages therefore delay by (16+4)*M raw samples in either direction. */
static void set_rate(struct stream *s, unsigned rate)
{
    s->cfg.sample_rate = rate;
    s->block = rate == 62500 ? 64 : 256;
    s->ratio = s->io.rate / rate;
    s->stages = s->ratio == 16 ? 2 : s->ratio == 4 ? 1 : 0;
    s->delay = s->stages == 2 ? 20 * M : s->stages ? 4 * M : 0;
    for (unsigned i = 0; i < s->stages; i++)
        fart_fir_decim_reset(s->fir[i].rx);
}

static int make_filters(struct stream *s)
{
    for (unsigned i = 0; i < 2; i++) {
        struct fir *f = &s->fir[i];
        f->rx = fart_fir_decim_create(4, M, FART_FE_STREAM_FIR_AS);
        f->tx = fart_fir_interp_create(4, M, FART_FE_STREAM_FIR_AS);
        if (!f->rx || !f->tx)
            return ENOMEM;
        const fart_cf32_t ones[] = {1, 1, 1, 1};
        fart_cf32_t a, b[4];
        for (unsigned j = 0; j <= 2 * M; j++) {
            fart_fir_decim_execute(f->rx, ones, &a);
            fart_fir_interp_execute(f->tx, 1, b);
        }
        fart_fir_decim_set_scale(f->rx, 1 / crealf(a));
        fart_fir_interp_set_scale(f->tx, 1 / crealf(b[0]));
    }
    return 0;
}

static void convert_rx(struct stream *s, const fart_cf32_t *in)
{
    fart_cf32_t buf[MAX_RAW / 4];
    if (!s->stages)
        memcpy(s->iq, in, s->block * sizeof(*in));
    else {
        if (s->stages == 2) {
            fart_fir_decim_execute_block(s->fir[1].rx, in, 4 * s->block, buf);
            in = buf;
        }
        fart_fir_decim_execute_block(s->fir[0].rx, in, s->block, s->iq);
    }
    if (s->cfg.rx_conj)
        for (unsigned i = 0; i < s->block; i++)
            s->iq[i] = conjf(s->iq[i]);
}

static int submit(struct stream *s, uint64_t *clips)
{
    fart_cf32_t mid[CHUNK * 4], raw[CHUNK * 16];
    for (unsigned i = 0; i < s->stages; i++)
        fart_fir_interp_reset(s->fir[i].tx);
    /* Flush both filters. Tail zeros are private to this reservation. */
    size_t total = s->len + 2 * s->delay / s->ratio;
    memset(s->burst + s->len, 0, (total - s->len) * sizeof(*s->burst));
    for (size_t pos = 0; pos < total; ) {
        size_t n = total - pos > CHUNK ? CHUNK : total - pos;
        if (!s->stages)
            memcpy(raw, s->burst + pos, n * sizeof(*raw));
        else {
            fart_fir_interp_execute_block(s->fir[0].tx, s->burst + pos, n,
                                          s->stages == 2 ? mid : raw);
            if (s->stages == 2)
                fart_fir_interp_execute_block(s->fir[1].tx, mid, 4*n, raw);
        }
        for (size_t i = 0; i < n * s->ratio; i++) {
            float a = crealf(raw[i]) * s->cfg.level;
            float b = cimagf(raw[i]) * (s->cfg.tx_conj ? -s->cfg.level : s->cfg.level);
            if (!isfinite(a) || !isfinite(b))
                return EDOM;
            if (fabsf(a) > 1 || fabsf(b) > 1)
                ++*clips;
            raw[i] = fmaxf(-1, fminf(1, a)) + I * fmaxf(-1, fminf(1, b));
        }
        pthread_mutex_lock(&s->lock);
        bool stop = s->stop;
        pthread_mutex_unlock(&s->lock);
        if (stop)
            return ECANCELED;
        uint64_t tick = s->target + pos * s->ratio * s->io.ticks_per_sample;
        if (!pos) {
            uint64_t rx, tx;
            int e = s->io.time(s->io.dev, &rx, &tx);
            if (e || tx >= tick)
                return e ? e : ETIME;
        }
        int e = s->io.write(s->io.dev, tick, raw, n * s->ratio,
                            pos == 0, pos + n == total);
        if (e)
            return e;
        pos += n;
    }
    return 0;
}

static void *play(void *arg)
{
    struct stream *s = arg;
    pthread_mutex_lock(&s->lock);
    while (!s->stop) {
        if (!s->job) {
            pthread_cond_wait(&s->work, &s->lock);
            continue;
        }
        s->job = false;
        pthread_mutex_unlock(&s->lock);
        uint64_t clips = 0;
        int e = submit(s, &clips);
        pthread_mutex_lock(&s->lock);
        s->stats.clipped += clips;
        s->stats.busy = false;
        if (e) {
            s->stats.tx_errors++;
            if (!s->stop)
                fail_locked(s, e);
        } else {
            s->stats.submitted++;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static int descriptor(fart_radio_t *r)
{
    struct stream *s = (struct stream *)r;
    pthread_mutex_lock(&s->lock);
    if (!s->rx_started && !s->stop) {
        int rc = pthread_create(&s->rx, NULL, capture, s);
        if (rc)
            fail_locked(s, rc);
        else
            s->rx_started = true;
    }
    pthread_mutex_unlock(&s->lock);
    return s->fd;
}

static int receive(fart_radio_t *r, struct fart_radio_block *out)
{
    struct stream *s = (struct stream *)r;
    if (s->pending)
        return error(EINPROGRESS);
    pthread_mutex_lock(&s->lock);
    if (s->stats.fault || !s->used) {
        int rc = s->stats.fault ? s->stats.fault : EAGAIN;
        pthread_mutex_unlock(&s->lock);
        return error(rc);
    }
    eventfd_t token;
    while (eventfd_read(s->fd, &token) < 0) {
        if (errno != EINTR) {
            pthread_mutex_unlock(&s->lock);
            return -1;
        }
    }
    struct raw_block b = s->ring[s->head];
    s->head = (s->head + 1) % DEPTH;
    s->used--;
    s->boundary = b.tick + s->block * s->ratio * s->io.ticks_per_sample;
    bool blank = b.tick < s->previous_guard ||
                 (b.tick < s->mute_to && s->boundary > s->mute_from);
    s->stats.blocks++;
    s->stats.blanked += blank;
    pthread_mutex_unlock(&s->lock);
    if (blank)
        memset(b.iq, 0, sizeof(b.iq));
    convert_rx(s, b.iq);
    if (blank)
        memset(s->iq, 0, sizeof(s->iq));
    *out = (struct fart_radio_block){ .sample_index = s->index,
                                      .blanked = blank, .iq = s->iq };
    s->pending = true;
    s->index += s->block;
    return 0;
}

/* Schedule relative to the timestamp of the pending RX block. Account for
 * both FIR delays. Report the complete displacement in modem samples once,
 * including USB backlog. Never substitute an immediate transmission. */
static int reserve(struct stream *s, uint64_t *late)
{
    uint64_t rx, tx;
    int e = s->io.time(s->io.dev, &rx, &tx);
    if (e)
        return e;
    unsigned step = s->io.ticks_per_sample;
    uint64_t scale = s->ratio * step;
    uint64_t lead = fart_us_to_samples(s->cfg.lead_us, s->io.rate) * step;
    uint64_t horizon = s->io.rate * (uint64_t)step / 20;
    uint64_t delay = 2 * s->delay * step;
    if (rx < s->boundary || rx - s->boundary > horizon ||
        rx > UINT64_MAX / 2 || tx > UINT64_MAX / 2)
        return ETIME;
    *late = (rx - s->boundary + lead + delay + scale - 1) / scale;
    s->rx_target = s->boundary + *late * scale - delay;
    /* A new reservation can arrive during the last RX guard block.
     * Only its scheduled RF interval must clear the previous guard. */
    if (s->rx_target < s->mute_to)
        return EBUSY;
    s->target = tx + (s->rx_target - rx);
    return 0;
}

static int burst(fart_radio_t *r, fart_sample_t index, const fart_cf32_t *iq,
                 size_t n, bool first, bool last)
{
    struct stream *s = (struct stream *)r;
    uint64_t late = 0;
    int e = 0;
    pthread_mutex_lock(&s->lock);
    if (s->stats.fault)
        e = s->stats.fault;
    else if (!s->cfg.armed)
        e = EPERM;
    else if (!s->pending || index != s->index || first == s->assembling)
        e = EINVAL;
    else if (s->stats.busy || s->remaining || s->ready)
        e = EBUSY;
    else if (n > s->capacity - (first ? 0 : s->len)) {
        e = EMSGSIZE;
        s->stats.watchdog++;
    }
    if (!e && first) {
        s->len = 0;
        e = reserve(s, &late);
    }
    if (e) {
        s->stats.rejected++;
        s->assembling = false;
    } else {
        memcpy(s->burst + s->len, iq, n * sizeof(*iq));
        s->len += n;
        s->assembling = !last;
        s->ready = last;
        if (late) {
            uint64_t us = fart_samples_to_us(late, s->cfg.sample_rate);
            s->stats.late++;
            if (us > s->stats.max_late_us)
                s->stats.max_late_us = us;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return e ? error(e) : (int)late;
}

static int respond(fart_radio_t *r, bool active, const fart_cf32_t *iq)
{
    struct stream *s = (struct stream *)r;
    if (!s->pending)
        return error(EALREADY);
    pthread_mutex_lock(&s->lock);
    int e = s->stats.fault;
    if (!e && active && !s->cfg.armed)
        e = EPERM;
    if (!e && active && !s->ready && !s->remaining)
        e = EPROTO;
    if (!e && active) {
        if (s->ready) {
            s->previous_guard = s->mute_to;
            s->mute_from = s->rx_target;
            s->mute_to = s->rx_target + s->io.ticks_per_sample *
                (s->len * s->ratio + 2 * s->delay +
                 fart_us_to_samples(s->cfg.guard_us, s->io.rate));
            s->remaining = s->len;
            s->ready = false;
            s->stats.queued++;
            s->stats.busy = s->job = true;
            pthread_cond_signal(&s->work);
        }
        s->remaining = s->remaining > s->block ? s->remaining - s->block : 0;
    } else if (!e && (s->ready || s->assembling || s->remaining)) {
        s->ready = s->assembling = false;
        s->stats.cancelled++;
        /* Samples already sent to a USB device cannot be recalled. Stop
         * the stream rather than accept another burst on an uncertain RF path. */
        if (s->remaining) {
            e = ECANCELED;
            fail_locked(s, e);
        }
    }
    if (!e)
        s->pending = false;
    pthread_mutex_unlock(&s->lock);
    return e ? error(e) : 0;
}

void sdr_stats_get(fart_radio_t *r, struct sdr_stats *out)
{
    struct stream *s = (struct stream *)r;
    pthread_mutex_lock(&s->lock);
    *out = s->stats;
    pthread_mutex_unlock(&s->lock);
}

bool sdr_idle(fart_radio_t *r)
{
    struct stream *s = (struct stream *)r;
    pthread_mutex_lock(&s->lock);
    bool ok = !s->stats.busy && !s->stop && !s->assembling && !s->ready &&
              !s->remaining && s->boundary >= s->mute_to;
    pthread_mutex_unlock(&s->lock);
    return ok;
}

static int info(fart_radio_t *r, struct fart_radio_info *out)
{
    struct stream *s = (struct stream *)r;
    *out = (struct fart_radio_info){
        .sample_rate = s->cfg.sample_rate, .block_len = s->block,
        .radio_rate = s->io.rate, .radio_rate_fixed = s->io.rate
    };
    return 0;
}

static int reopen_stream(fart_radio_t **r, const struct fart_radio_stream *p,
                         fart_radio_reopen_hook hook, void *user)
{
    struct stream *s = (struct stream *)*r;
    if (s->pending || !sdr_idle(*r))
        return error(EBUSY);
    if ((p->sample_rate != 62500 && p->sample_rate != 250000) ||
        (p->radio_rate && p->radio_rate != s->io.rate) ||
        (p->block_len && p->block_len != (p->sample_rate == 62500 ? 64u : 256u)))
        return error(EINVAL);
    if (hook && hook(user, s->io.rate))
        return -1;
    /* The hardware stream is unchanged. Queued blocks are raw and have
     * the same duration at both modem rates. Discard stale backlog. */
    pthread_mutex_lock(&s->lock);
    while (s->used) {
        eventfd_t token;
        if (eventfd_read(s->fd, &token) == 0)
            s->used--;
        else if (errno != EINTR) {
            pthread_mutex_unlock(&s->lock);
            return -1;
        }
    }
    s->head = 0;
    s->index = 0;
    set_rate(s, p->sample_rate);
    s->capacity = fart_us_to_samples(1000ull * s->cfg.watchdog_ms, p->sample_rate);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static void finish(fart_radio_t *r)
{
    struct stream *s = (struct stream *)r;
    pthread_mutex_lock(&s->lock);
    s->stop = true;
    pthread_cond_signal(&s->work);
    pthread_mutex_unlock(&s->lock);
    if (s->rx_started)
        pthread_join(s->rx, NULL);
    if (s->tx_started)
        pthread_join(s->tx, NULL);
    if (s->owner) {
        s->io.close(s->io.dev);
        s->owner->ops->close(s->owner);
    }
    for (unsigned i = 0; i < 2; i++) {
        fart_fir_decim_destroy(s->fir[i].rx);
        fart_fir_interp_destroy(s->fir[i].tx);
    }
    if (s->fd >= 0)
        close(s->fd);
    pthread_cond_destroy(&s->work);
    pthread_mutex_destroy(&s->lock);
    free(s->burst);
    free(s);
}

static const struct fart_radio_ops ops = {
    .get_info = info, .fd = descriptor, .recv = receive, .send = respond,
    .send_burst = burst, .close = finish, .reopen = reopen_stream
};

fart_radio_t *sdr_open(const struct sdr_io *io, const struct sdr_settings *cfg,
                       fart_radio_ctl_t *owner)
{
    if (!owner || !io->read || !io->start || !io->close ||
        (cfg->armed && (!io->time || !io->write)) ||
        (cfg->sample_rate != 62500 && cfg->sample_rate != 250000) ||
        (io->rate != 250000 && io->rate != 1000000) ||
        !io->ticks_per_sample || io->ticks_per_sample > 128 ||
        !(cfg->level > 0 && cfg->level <= 1) || !cfg->lead_us ||
        cfg->lead_us > 20000 || cfg->guard_us > 20000 ||
        !cfg->watchdog_ms || cfg->watchdog_ms > 10000) {
        errno = EINVAL;
        return NULL;
    }
    struct stream *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    int e = pthread_mutex_init(&s->lock, NULL);
    if (e) {
        free(s);
        errno = e;
        return NULL;
    }
    e = pthread_cond_init(&s->work, NULL);
    if (e) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        errno = e;
        return NULL;
    }
    s->base.ops = &ops;
    s->io = *io;
    s->cfg = *cfg;
    s->fd = eventfd(0, EFD_CLOEXEC | EFD_SEMAPHORE | EFD_NONBLOCK);
    e = s->fd < 0 ? errno : make_filters(s);
    if (!e) {
        set_rate(s, cfg->sample_rate);
        s->capacity = fart_us_to_samples(1000ull * cfg->watchdog_ms, cfg->sample_rate);
        if (cfg->armed) {
            s->burst = calloc(250u * cfg->watchdog_ms + 4 * M, sizeof(*s->burst));
            e = s->burst ? pthread_create(&s->tx, NULL, play, s) : ENOMEM;
            s->tx_started = !e;
        }
    }
    if (e) {
        finish(&s->base);
        errno = e;
        return NULL;
    }
    s->owner = owner;
    return &s->base;
}
