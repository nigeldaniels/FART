/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <math.h>

#include "backend.h"
#include "device.h"
#include "log.h"

static double rx_lo(const struct fd_config *cfg)
{
    return cfg->center_hz + cfg->freq_corr_hz - cfg->low_if_hz;
}

static const char *validate(const struct fd_config *cfg)
{
    uint32_t rate, block, buffer;
    double hz = rx_lo(cfg);

    if (cfg->tx_enable)
        return "receive only, set safety.tx_enable=no";
    if (cfg->tun)
        return "set net.tun=no or use --no-tun";
    if (cfg->traffic.on)
        return "set test.traffic=off";
    if (cfg->ctl_cmd[0] || cfg->tx_device[0])
        return "leave radio.ctl_cmd and radio.tx_device empty";
    if (cfg->rx_sleep || cfg->rx_conj)
        return "set radio.rx_sleep=no and radio.rx_conj=no";
    if (!b210_serial_valid(cfg->rx_device))
        return "radio.rx_device must be a single B210 serial or empty";
    if (cfg->profile != 8)
        return "requires phy.profile=8";
    fd_radio_stream_start(cfg, &rate, &block, &buffer);
    if (rate && rate != B210_RATE)
        return "requires radio_rate=250000";
    if (block && block != B210_BLOCK)
        return "requires block_len=256";
    if (!isfinite(hz) || hz < 70e6 || hz > 6e9)
        return "set radio.center_hz for an RX LO between 70 MHz and 6 GHz";
    return NULL;
}

static int no_control(const struct fd_config *cfg, fart_radio_ctl_t **ctl)
{
    *ctl = NULL;
    return 0;
}

static fart_radio_t *rx_open(const struct fd_config *cfg, fart_radio_ctl_t *ctl,
                             const struct fart_fe_sink *sink)
{
    const char *why = validate(cfg);
    if (why) {
        fd_log(FD_LOG_ERROR, "b210-rx: %s", why);
        errno = EINVAL;
        return NULL;
    }
    return b210_rx_open(cfg->rx_device, rx_lo(cfg));
}

const struct fd_backend fd_backend_b210_rx = {
    .name = "b210-rx",
    .flags = FD_BACKEND_RX_ONLY | FD_BACKEND_FIXED_PROFILE,
    .ctl_open = no_control,
    .open = rx_open,
    .validate = validate,
};
