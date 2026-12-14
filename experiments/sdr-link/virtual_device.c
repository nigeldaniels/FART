/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Only in fart-sdr-station. Supply both device entry points here instead
 * of extracting their object files from the daemon archive. The production
 * radio and MAC see a timed SDR. The other end sees a virtual FART peer. */
#include <errno.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "sdr/device.h"

enum { CAP = 2000000 };
static struct {
    fart_radio_t *medium;
    sem_t next;
    atomic_bool closing;
    unsigned tick, raw, stride;
    uint64_t clock, from, to;
    fart_cf32_t burst[CAP];
} sim;

int __real_fart_radio_send(fart_radio_t *, bool, const fart_cf32_t *);
void __real_fart_radio_close(fart_radio_t *);

static int start(void *arg) { return 0; }
static int tune(void *arg, uint64_t hz) { return 0; }

static int capture(void *arg, fart_cf32_t *x, uint64_t *tick)
{
    struct fart_radio_block b;
    struct pollfd p = { .fd = fart_radio_fd(sim.medium), .events = POLLIN };
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 5;
    while (sem_timedwait(&sim.next, &limit))
        if (errno != EINTR)
            return errno;
    if (atomic_load(&sim.closing))
        return ECANCELED;
    if (poll(&p, 1, 5000) <= 0 || fart_radio_recv(sim.medium, &b))
        return EIO;
    *tick = b.sample_index * sim.stride * sim.tick;
    sim.clock = *tick + sim.raw * sim.tick;
    /* Stock narrow profiles can use a 250 kS/s medium. For a 1 MS/s
     * device on that medium use a zero-order hold before its real FIR. */
    for (unsigned i = 0; i < sim.raw; i++)
        x[i] = b.iq[i / sim.stride];
    return 0;
}

static int now(void *arg, uint64_t *rx, uint64_t *tx)
{
    *rx = *tx = sim.clock;
    return 0;
}

static int submit(void *arg, uint64_t tick, const fart_cf32_t *x,
                  size_t n, bool first, bool last)
{
    if (tick % sim.tick || tick < sim.clock)
        return ETIME;
    if (first) {
        if (sim.to > sim.clock)
            return EBUSY;
        sim.from = sim.to = tick;
    }
    size_t pos = (sim.to - sim.from) / sim.tick;
    if (tick != sim.to || n > CAP - pos)
        return EPROTO;
    memcpy(sim.burst + pos, x, n * sizeof(*x));
    sim.to += n * sim.tick;
    return 0;
}

static void release(void *arg)
{
    __real_fart_radio_close(sim.medium);
    sim.medium = NULL;
    sem_destroy(&sim.next);
}

static int open_sim(struct sdr_device *dev, const struct sdr_params *p, unsigned rate)
{
    const char *path = getenv("FART_TEST_CHANNEL");
    if (!path || sim.medium || strncmp(p->serial, "SIM-", 4))
        return EINVAL;
    unsigned link_rate = getenv("FART_TEST_NARROW_MEDIUM") ? 250000 : rate;
    sim.medium = fart_radio_virtual_open_rate(path, p->serial, link_rate);
    if (!sim.medium)
        return errno;
    struct fart_radio_info info;
    sim.raw = rate == 250000 ? 256 : 1024;
    sim.tick = rate == 250000 ? 128 : 1;
    if (fart_radio_get_info(sim.medium, &info) ||
        info.block_len != info.sample_rate * 1024ull / 1000000 ||
        sem_init(&sim.next, 0, 1)) {
        __real_fart_radio_close(sim.medium);
        sim.medium = NULL;
        return EINVAL;
    }
    sim.stride = rate / info.sample_rate;
    *dev = (struct sdr_device){
        .io = { NULL, rate, sim.tick, start, capture, now, submit, release },
        .tune = tune
    };
    return 0;
}

int sdr_b210(struct sdr_device *dev, const struct sdr_params *p)
{ return open_sim(dev, p, 250000); }
int sdr_bladerf(struct sdr_device *dev, const struct sdr_params *p)
{ return open_sim(dev, p, 1000000); }

/* Freeze simulated time until the worker has handed over this burst.
 * The only samples sent to the peer come from the timestamped writes.
 * Advance one block, even while waiting for the scheduled start. */
int __wrap_fart_radio_send(fart_radio_t *r, bool active, const fart_cf32_t *iq)
{
    int rc = __real_fart_radio_send(r, active, iq);
    if (rc || !sim.medium)
        return rc;
    struct sdr_stats s;
    for (unsigned i = 0; ; i++) {
        sdr_stats_get(r, &s);
        if (s.fault || i == 10000) {
            errno = s.fault ? s.fault : ETIMEDOUT;
            return -1;
        }
        if (!s.busy)
            break;
        usleep(100);
    }
    fart_cf32_t block[1024] = {0};
    bool tx = false;
    for (unsigned i = 0; i < sim.raw; i += sim.stride) {
        uint64_t tick = sim.clock + i * sim.tick;
        if (tick >= sim.from && tick < sim.to) {
            block[i / sim.stride] = sim.burst[(tick - sim.from) / sim.tick];
            tx = true;
        }
    }
    if (__real_fart_radio_send(sim.medium, tx, block))
        return -1;
    return sem_post(&sim.next);
}

void __wrap_fart_radio_close(fart_radio_t *r)
{
    if (sim.medium && r) {
        struct sdr_stats s;
        sdr_stats_get(r, &s);
        fprintf(stderr, "simulated SDR: submitted=%llu rejected=%llu fault=%d\n",
                (unsigned long long)s.submitted,
                (unsigned long long)(s.rejected + s.cancelled), s.fault);
        atomic_store(&sim.closing, true);
        sem_post(&sim.next);
    }
    __real_fart_radio_close(r);
}
