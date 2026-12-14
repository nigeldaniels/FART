/* SPDX-License-Identifier: GPL-3.0-or-later */
/* One process owns both directions of a serial-selected USB device. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend.h"
#include "ctl_doc.h"
#include "device.h"
#include "log.h"

struct control {
    fart_radio_ctl_t base;
    struct sdr_device dev;
    fart_radio_t *radio;
    struct sdr_params p;
    char serial[64];
    uint64_t low, high, span;
};

static bool in_range(const struct control *c, uint64_t hz, uint64_t span)
{
    uint64_t half = (span + 1) / 2;
    return span && hz >= c->low && hz <= c->high &&
           hz - c->low >= half && c->high - hz >= half;
}

/* rx_device = SERIAL[,0,PORT,GAIN_DB]
 * tx_device = arm,0,PORT,GAIN_DB,LOW_HZ,HIGH_HZ
 * Empty tx_device never opens a TX channel. The operator switch is
 * independent and cannot change this configuration during a session. */
static const char *parse(const struct fd_config *cfg, struct control *c)
{
    bool b210 = !strcmp(cfg->backend, "b210");
    const struct fart_phy_profile *pr = fart_phy_profile_get(cfg->profile);
    uint32_t rate, block, buf;
    double hz = cfg->center_hz + cfg->freq_corr_hz - cfg->low_if_hz;
    if (!pr || !(hz >= 70e6 && hz <= 6e9) || !isfinite(cfg->low_if_hz) ||
        fabs(cfg->low_if_hz) > 125000)
        return "invalid PHY profile or LO frequency";
    if (cfg->ctl_cmd[0] || cfg->rx_sleep || cfg->txpower_levels[0] ||
        cfg->pa_allow || cfg->tx_dc_every || cfg->die_temp_s ||
        cfg->att1_db >= 0 || cfg->att2_db >= 0)
        return "disable RX sleep, helper, PA, attenuators and SX1255 calibration (tx_dc_every=0)";
    if (cfg->tx_key_lead_us > 20000 || cfg->rx_guard_us > 20000 ||
        cfg->tx_watchdog_ms > 10000 || cfg->max_burst_ms > 9000)
        return "invalid scheduling lead, guard or watchdog";
    unsigned fixed = b210 ? 250000 : 1000000;
    fd_radio_stream_start(cfg, &rate, &block, &buf);
    if (rate != fixed || (block && block != (pr->sample_rate == 62500 ? 64u : 256u)))
        return "set radio_rate to the device rate and leave block_len automatic";
    for (unsigned i = 1; i < FD_PROFILE_IDS; i++) {
        const struct fd_profile_params *pp = &cfg->profile_params[i];
        if (((pp->set & FD_PP_RADIO_RATE) && pp->radio_rate != fixed) ||
            ((pp->set & FD_PP_BLOCK_LEN) && pp->block_len != (i <= 6 ? 64u : 256u)))
            return "incompatible profile stream override";
    }
    c->p.hz = llround(hz);
    c->span = ceil(pr->occupied_bw_hz + 2 * fabs(cfg->low_if_hz));
    c->low = 70000000;
    c->high = 6000000000ull;
    strcpy(c->serial, cfg->rx_device);
    c->p.serial = c->serial;
    c->p.rx_gain = b210 ? 25 : 20;
    char *spec = strchr(c->serial, ',');
    char tail;
    if (spec) {
        *spec++ = '\0';
        if (sscanf(spec, b210 ? "0,RX2,%4d%c" : "0,RX1,%4d%c",
                   &c->p.rx_gain, &tail) != 1 ||
            c->p.rx_gain < -100 || c->p.rx_gain > 100)
            return "invalid RX channel, port or gain";
    }
    if (strlen(c->serial) > (b210 ? 31u : 32u) ||
        c->serial[strspn(c->serial, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                   "abcdefghijklmnopqrstuvwxyz-_")])
        return "invalid serial number";
    if (cfg->tx_device[0]) {
        unsigned long long low, high;
        if (!c->serial[0] || !(cfg->tx_level > 0 && cfg->tx_level <= 1) ||
            sscanf(cfg->tx_device, b210 ? "arm,0,TX/RX,%4d,%10llu,%10llu%c" :
                                         "arm,0,TX1,%4d,%10llu,%10llu%c",
                   &c->p.tx_gain, &low, &high, &tail) != 3 ||
            c->p.tx_gain < -100 || c->p.tx_gain > 100 ||
            low < c->low || high > c->high || low >= high)
            return "TX requires exact serial, explicit tx_level and arm,0,PORT,GAIN_DB,LOW_HZ,HIGH_HZ";
        c->p.armed = true;
        c->low = low;
        c->high = high;
    } else if (cfg->tx_enable || cfg->traffic.on) {
        return "unarmed SDR requires safety.tx_enable=no and test.traffic=off";
    }
    return in_range(c, c->p.hz, c->span) ? NULL : "signal outside configured range";
}

static const char *validate(const struct fd_config *cfg)
{
    struct control c = {0};
    return parse(cfg, &c);
}

static int request(fart_radio_ctl_t *base, const char *cmd, char *reply, size_t cap)
{
    struct control *c = (struct control *)base;
    unsigned long long n;
    char tail;
    if (!strcmp(cmd, "status")) {
        if (reply && cap)
            snprintf(reply, cap, "armed=%u rx_gain=%d tx_gain=%d",
                     c->p.armed, c->p.rx_gain, c->p.tx_gain);
        return 0;
    }
    if (!strncmp(cmd, "active ", 7) || !strncmp(cmd, "link ", 5))
        return 0;
    if (!sdr_idle(c->radio)) {
        errno = EBUSY;
        return -1;
    }
    if (sscanf(cmd, "rate %llu%c", &n, &tail) == 1) {
        if (n == c->dev.io.rate)
            return 0;
    } else if (sscanf(cmd, "span %llu%c", &n, &tail) == 1) {
        if (n <= 1000000 && in_range(c, c->p.hz, n)) {
            c->span = n;
            return 0;
        }
    } else if (sscanf(cmd, "freq %llu%c", &n, &tail) == 1) {
        if (in_range(c, n, c->span)) {
            if (c->dev.tune(c->dev.io.dev, n)) {
                c->dev.tune(c->dev.io.dev, c->p.hz);
                errno = EIO;
                return -1;
            }
            c->p.hz = n;
            return 0;
        }
    } else {
        errno = ENOTSUP;
        return -1;
    }
    errno = ERANGE;
    return -1;
}

static void release(fart_radio_ctl_t *base)
{
    free(base);
}

static int control_open(const struct fd_config *cfg, fart_radio_ctl_t **out)
{
    static const struct fart_radio_ctl_ops ops = { .request = request, .close = release };
    struct control *c = calloc(1, sizeof(*c));
    if (!c)
        return -1;
    if (parse(cfg, c)) {
        free(c);
        errno = EINVAL;
        return -1;
    }
    c->base.ops = &ops;
    *out = &c->base;
    return 0;
}

static fart_radio_t *open_device(const struct fd_config *cfg, fart_radio_ctl_t *base,
                                 const struct fart_fe_sink *sink)
{
    struct control *c = (struct control *)base;
    int rc = ENOTSUP;
#if HAVE_B210
    if (!strcmp(cfg->backend, "b210"))
        rc = sdr_b210(&c->dev, &c->p);
#endif
#if HAVE_BLADERF
    if (!strcmp(cfg->backend, "bladerf"))
        rc = sdr_bladerf(&c->dev, &c->p);
#endif
    if (rc) {
        fd_log(FD_LOG_ERROR, "%s: device setup failed: %s", cfg->backend, strerror(rc));
        errno = rc;
        return NULL;
    }
    struct sdr_settings opts = {
        .sample_rate = fart_phy_profile_get(cfg->profile)->sample_rate,
        .armed = c->p.armed, .rx_conj = cfg->rx_conj, .tx_conj = cfg->tx_conj,
        .level = cfg->tx_level ? cfg->tx_level : 0.5f,
        .lead_us = cfg->tx_key_lead_us ? cfg->tx_key_lead_us : 2000,
        .guard_us = cfg->rx_guard_us ? cfg->rx_guard_us : 500,
        .watchdog_ms = cfg->tx_watchdog_ms ? cfg->tx_watchdog_ms :
                       (cfg->max_burst_ms ? cfg->max_burst_ms : 1000u) * 11 / 10
    };
    c->radio = sdr_open(&c->dev.io, &opts, base);
    if (!c->radio) {
        int e = errno;
        c->dev.io.close(c->dev.io.dev);
        errno = e;
        return NULL;
    }
    fd_log(FD_LOG_INFO, "%s: armed=%d rate=%u lead_us=%u guard_us=%u rx_gain=%d tx_gain=%d",
           cfg->backend, opts.armed, c->dev.io.rate, opts.lead_us, opts.guard_us,
           c->p.rx_gain, c->p.tx_gain);
    return c->radio;
}

static void show(fart_radio_t *radio, struct obuf *out)
{
    struct sdr_stats s;
    sdr_stats_get(radio, &s);
#define COUNT(k,v) FD_RADIO_F(out, k, "%llu", (unsigned long long)(v))
    COUNT(blocks, s.blocks);
    COUNT(blocks_blanked, s.blanked);
    COUNT(tx_bursts, s.submitted);
    COUNT(tx_dropped, s.rejected + s.cancelled);
    COUNT(tx_wd_trips, s.watchdog);
    COUNT(tx_late, s.late);
    COUNT(xruns, s.tx_errors + s.gaps);
#undef COUNT
}

static const char *state(fart_radio_t *radio, char *buf, size_t len)
{
    struct sdr_stats s;
    sdr_stats_get(radio, &s);
    snprintf(buf, len, "e%d,q%llu,clip%llu,gap%llu,err%llu,us%llu",
             s.fault, (unsigned long long)s.high_water, (unsigned long long)s.clipped,
             (unsigned long long)s.gaps, (unsigned long long)s.tx_errors,
             (unsigned long long)s.max_late_us);
    return buf;
}

static unsigned faults(fart_radio_t *r, struct fd_fault *f, unsigned max)
{
    struct sdr_stats s;
    sdr_stats_get(r, &s);
    if (max < 4)
        return 0;
    f[0] = (struct fd_fault){ "gap", s.gaps };
    f[1] = (struct fd_fault){ "txerr", s.tx_errors };
    f[2] = (struct fd_fault){ "txdrop", s.rejected + s.cancelled };
    f[3] = (struct fd_fault){ "clip", s.clipped };
    return 4;
}

#define BACKEND(id) { .name = id, .ctl_open = control_open, .open = open_device, \
    .validate = validate, .show = show, .state = state, .faults = faults }
#if HAVE_B210
const struct fd_backend fd_backend_b210 = BACKEND("b210");
#endif
#if HAVE_BLADERF
const struct fd_backend fd_backend_bladerf = BACKEND("bladerf");
#endif
