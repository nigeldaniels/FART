/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The worker owns the device during streaming. Only complete, contiguous
 * blocks reach the station. A fault takes precedence over any backlog. */
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "radio_internal.h"
#include "rx_queue.h"

/* Bounded histograms. One microsecond bins, exact maximum in the tail. */
enum { BINS = 65536 };
struct timing {
    uint64_t count, max, bins[BINS];
};

struct block {
    fart_cf32_t iq[RX_BLOCK];
    uint64_t index, ready_us;
    int64_t end_us;
};

struct receiver {
    struct fart_radio base;
    const struct rx_source *source;
    void *dev;
    pthread_t thread;
    atomic_bool stop;
    bool started, pending;
    int fd;
    pthread_mutex_t lock;
    struct block queue[RX_DEPTH], current;
    unsigned head, used, high;
    int error;
    const char *failure;
    uint64_t first_tick, first_us, last_us, captured, delivered, idle;
    uint64_t anchor_span, recv_us, tx_refused;
    struct timing latency, waiting, processing;
};

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void record(struct timing *t, uint64_t us)
{
    t->bins[us < BINS ? us : BINS - 1]++;
    t->count++;
    if (us > t->max)
        t->max = us;
}

static unsigned percentile(const struct timing *t, unsigned pct)
{
    uint64_t n = (t->count * pct + 99) / 100;
    for (unsigned i = 0; i < BINS; i++) {
        if (t->bins[i] >= n)
            return i;
        n -= t->bins[i];
    }
    return BINS - 1;
}

static void report(const char *backend, const char *name, const struct timing *t)
{
    fd_log(FD_LOG_INFO, "%s %s_us samples=%" PRIu64
           " p50=%u p99=%u max=%" PRIu64, backend, name, t->count,
           percentile(t, 50), percentile(t, 99), t->max);
}

/* EFD_SEMAPHORE keeps poll readable until the last queued block. The
 * count is bounded by RX_DEPTH plus one terminal error. */
static void notify(struct receiver *r)
{
    while (eventfd_write(r->fd, 1) < 0 && errno == EINTR)
        ;
}

static void fail(struct receiver *r, int error, const char *why)
{
    pthread_mutex_lock(&r->lock);
    r->error = error;
    r->failure = why;
    notify(r);
    pthread_mutex_unlock(&r->lock);
    fd_log(FD_LOG_ERROR, "%s: %s after %" PRIu64 " blocks",
           r->source->name, why, r->captured);
}

static bool enqueue(struct receiver *r, struct block *b)
{
    pthread_mutex_lock(&r->lock);
    if (r->used == RX_DEPTH) {
        pthread_mutex_unlock(&r->lock);
        fail(r, ENOBUFS, "queue_full");
        return false;
    }
    b->ready_us = mono_us();
    r->queue[(r->head + r->used) % RX_DEPTH] = *b;
    if (++r->used > r->high)
        r->high = r->used;
    notify(r);
    pthread_mutex_unlock(&r->lock);
    return true;
}

static void *capture(void *arg)
{
    struct receiver *r = arg;
    const struct rx_source *s = r->source;
    const uint64_t step = s->ticks_us * (1000000 / RX_RATE);
    struct block b;
    uint64_t expected = 0, anchor = 0, host = 0;

    if (s->stream(r->dev, true)) {
        fail(r, EIO, "enable");
        return NULL;
    }
    while (!atomic_load(&r->stop)) {
        uint64_t tick;
        const char *why = s->read(r->dev, b.iq, &tick);
        int err = errno;
        uint64_t now = mono_us();
        if (atomic_load(&r->stop))
            break;
        if (why) {
            fail(r, err, why);
            break;
        }
        if (!r->captured) {
            r->first_tick = tick;
            r->first_us = now;
        } else if (tick != expected) {
            fd_log(FD_LOG_ERROR, "%s: expected tick %" PRIu64
                   ", got %" PRIu64, s->name, expected, tick);
            fail(r, EIO, "timestamp_gap");
            break;
        }
        expected = tick + RX_BLOCK * step;
        b.index = (tick - r->first_tick) / step;
        /* Map the exclusive end of this block into host time for diagnostics
         * only. Refresh about once per second to limit relative drift. */
        if (r->captured % 1024 == 0) {
            uint64_t start = mono_us();
            int rc = s->clock(r->dev, &anchor);
            uint64_t span = mono_us() - start;
            if (rc) {
                fail(r, EIO, "timestamp_read");
                break;
            }
            host = start + span / 2;
            if (span > r->anchor_span)
                r->anchor_span = span;
        }
        b.end_us = (int64_t)host + (int64_t)(expected - anchor) / s->ticks_us;
        r->last_us = now;
        r->captured++;
        if (!enqueue(r, &b))
            break;
    }
    if (s->stream(r->dev, false) && !r->error)
        fail(r, EIO, "disable");
    return NULL;
}

static int info(fart_radio_t *radio, struct fart_radio_info *out)
{
    struct receiver *r = (struct receiver *)radio;
    *out = (struct fart_radio_info){
        .sample_rate = RX_RATE, .block_len = RX_BLOCK,
        .radio_rate = r->source->radio_rate,
        .radio_rate_fixed = r->source->radio_rate
    };
    return 0;
}

/* Station setup after open can take longer than the entire ring. Start
 * only when the station first asks for its descriptor in the poll loop. */
static int descriptor(fart_radio_t *radio)
{
    struct receiver *r = (struct receiver *)radio;
    if (!r->started && !r->error) {
        int rc = pthread_create(&r->thread, NULL, capture, r);
        if (rc)
            fail(r, rc == EAGAIN ? EIO : rc, "thread");
        else
            r->started = true;
    }
    return r->fd;
}

static int receive(fart_radio_t *radio, struct fart_radio_block *blk)
{
    struct receiver *r = (struct receiver *)radio;
    if (r->pending) {
        errno = EINPROGRESS;
        return -1;
    }
    pthread_mutex_lock(&r->lock);
    if (r->error || !r->used) {
        int err = r->error ? r->error : EAGAIN;
        pthread_mutex_unlock(&r->lock);
        errno = err;
        return -1;
    }
    eventfd_t token;
    while (eventfd_read(r->fd, &token) < 0) {
        if (errno == EINTR)
            continue;
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    /* The station retains this copy until the next successful receive. */
    r->current = r->queue[r->head];
    r->head = (r->head + 1) % RX_DEPTH;
    r->used--;
    pthread_mutex_unlock(&r->lock);
    r->recv_us = mono_us();
    record(&r->waiting, r->recv_us - r->current.ready_us);
    int64_t age = (int64_t)r->recv_us - r->current.end_us;
    record(&r->latency, age > 0 ? (uint64_t)age : 0);
    *blk = (struct fart_radio_block){
        .iq = r->current.iq, .sample_index = r->current.index
    };
    r->pending = true;
    r->delivered++;
    return 0;
}

int64_t rx_queue_block_end_us(fart_radio_t *radio)
{
    const struct receiver *r = (const struct receiver *)radio;
    return r->pending ? r->current.end_us : -1;
}

static int refuse(fart_radio_t *radio, fart_sample_t start,
                  const fart_cf32_t *iq, size_t n, bool first, bool last)
{
    struct receiver *r = (struct receiver *)radio;
    r->tx_refused++;
    errno = EPERM;
    return -1;
}

static int idle(fart_radio_t *radio, bool active, const fart_cf32_t *iq)
{
    struct receiver *r = (struct receiver *)radio;
    if (active)
        return refuse(radio, 0, iq, RX_BLOCK, true, true);
    if (!r->pending) {
        errno = EALREADY;
        return -1;
    }
    record(&r->processing, mono_us() - r->recv_us);
    r->pending = false;
    r->idle++;
    return 0;
}

static void shutdown_rx(fart_radio_t *radio)
{
    struct receiver *r = (struct receiver *)radio;
    atomic_store(&r->stop, true);
    if (r->started)
        pthread_join(r->thread, NULL);
    const struct rx_source *s = r->source;
    s->close(r->dev);
    if (r->started || r->error) {
        double rate = r->last_us > r->first_us ?
            (r->captured - 1) * RX_BLOCK * (double)s->radio_rate / RX_RATE *
            1e6 / (r->last_us - r->first_us) : 0;
        fd_log(FD_LOG_INFO, "%s summary captured=%" PRIu64
               " delivered=%" PRIu64 " idle=%" PRIu64 " tx_refused=%" PRIu64
               " high_water=%u first_tick=%" PRIu64 " rate_sps=%.1f "
               "anchor_max_us=%" PRIu64 " fault=%s",
               s->name, r->captured, r->delivered, r->idle, r->tx_refused, r->high,
               r->first_tick, rate, r->anchor_span, r->failure ? r->failure : "none");
        report(s->name, "queue", &r->waiting);
        report(s->name, "processing", &r->processing);
        report(s->name, "rx_age", &r->latency);
    }
    if (r->fd >= 0)
        close(r->fd);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static const struct fart_radio_ops ops = {
    .get_info = info, .fd = descriptor, .recv = receive,
    .send = idle, .send_burst = refuse, .close = shutdown_rx
};

fart_radio_t *rx_queue_open(const struct rx_source *source, void *dev)
{
    struct receiver *r = calloc(1, sizeof(*r));
    int rc = r ? pthread_mutex_init(&r->lock, NULL) : ENOMEM;
    if (rc) {
        free(r);
        source->close(dev);
        errno = rc;
        return NULL;
    }
    r->source = source;
    r->dev = dev;
    r->base.ops = &ops;
    atomic_init(&r->stop, false);
    r->fd = eventfd(0, EFD_CLOEXEC | EFD_SEMAPHORE | EFD_NONBLOCK);
    if (r->fd < 0) {
        rc = errno;
        shutdown_rx(&r->base);
        errno = rc;
        return NULL;
    }
    return &r->base;
}
