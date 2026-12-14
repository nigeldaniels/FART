/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Select exactly one board. Even an empty serial is never a wildcard
 * when more than one device is attached. */
#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include "device.h"
#include "log.h"

static int select_device(struct bladerf **dev, const char *serial)
{
    struct bladerf_devinfo *list = NULL;
    int n = bladerf_get_device_list(&list);
    if (n < 0)
        return n;
    int match = -1;
    for (int i = 0; i < n; i++) {
        if (*serial && strcmp(serial, list[i].serial))
            continue;
        if (match >= 0) {
            fd_log(FD_LOG_ERROR, "bladerf-rx: ambiguous selection, set "
                   "radio.rx_device to the full serial");
            bladerf_free_device_list(list);
            return BLADERF_ERR_INVAL;
        }
        match = i;
    }
    int rc = match < 0 ? BLADERF_ERR_NODEV :
             bladerf_open_with_devinfo(dev, &list[match]);
    bladerf_free_device_list(list);
    return rc;
}

struct bladerf *brf_device_open(const char *serial, bladerf_frequency hz)
{
    struct bladerf *dev = NULL;
    struct bladerf_version v;
    bladerf_sample_rate actual;
    bladerf_frequency tuned;
    bladerf_version(&v);
    if (v.major != 2 || v.minor != 6 || v.patch != 0) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: need libbladeRF 2.6.0, loaded "
               "%u.%u.%u", v.major, v.minor, v.patch);
        errno = ENOTSUP;
        return NULL;
    }
    int rc = select_device(&dev, serial);
    if (rc != 0) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: open: %s", bladerf_strerror(rc));
        errno = rc == BLADERF_ERR_NODEV ? ENODEV : EIO;
        return NULL;
    }
    const char *board = bladerf_get_board_name(dev);
    if (!board || strcmp(board, "bladerf2") ||
        bladerf_is_fpga_configured(dev) != 1) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: need a configured bladeRF 2.0");
        goto fail;
    }
    if ((rc = bladerf_set_sample_rate(dev, BRF_RX, BRF_RATE, &actual)) ||
        (rc = bladerf_get_sample_rate(dev, BRF_RX, &actual)) ||
        (rc = bladerf_set_frequency(dev, BRF_RX, hz)) ||
        (rc = bladerf_get_frequency(dev, BRF_RX, &tuned)) ||
        (rc = bladerf_set_gain_mode(dev, BRF_RX, BLADERF_GAIN_MGC)) ||
        (rc = bladerf_set_gain(dev, BRF_RX, 20)) ||
        (rc = bladerf_sync_config(dev, BLADERF_RX_X1,
                                  BLADERF_FORMAT_SC16_Q11_META,
                                  32, 4096, 16, 1000))) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: configure RX0: %s", bladerf_strerror(rc));
        goto fail;
    }
    if (actual != BRF_RATE) {
        fd_log(FD_LOG_ERROR, "bladerf-rx: RX0 returned %u S/s", actual);
        goto fail;
    }
    fd_log(FD_LOG_INFO, "bladerf-rx: libbladeRF=%s channel=RX0 rate=%u "
           "frequency_hz=%" PRIu64 " gain_db=20", v.describe, actual,
           (uint64_t)tuned);
    return dev;
fail:
    bladerf_close(dev);
    errno = EIO;
    return NULL;
}
