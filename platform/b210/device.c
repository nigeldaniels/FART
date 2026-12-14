/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Native UHD C interface. The capture worker owns the RX streamer. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uhd.h>

#include "device.h"
#include "log.h"

struct b210 {
    uhd_usrp_handle usrp;
    uhd_rx_streamer_handle rx;
    uhd_rx_metadata_handle md;
};

static void driver_error(const char *operation)
{
    char message[384] = "";
    uhd_get_last_error(message, sizeof(message) - 1);
    fd_log(FD_LOG_ERROR, "b210-rx: %s: %s", operation, message);
}

static void b210_close(void *user)
{
    struct b210 *d = user;
    if (d->md)
        uhd_rx_metadata_free(&d->md);
    if (d->rx)
        uhd_rx_streamer_free(&d->rx);
    if (d->usrp)
        uhd_usrp_free(&d->usrp);
    free(d);
}

/* A serial is a single value, never a free-form UHD argument list. */
enum { SERIAL_LEN = 32 };

bool b210_serial_valid(const char *serial)
{
    return strlen(serial) < SERIAL_LEN &&
           serial[strspn(serial, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                 "abcdefghijklmnopqrstuvwxyz-_")] == '\0';
}

static int select_board(const char *wanted, char *serial)
{
    uhd_string_vector_handle found = NULL;
    size_t count;
    int err = EIO;

    if (uhd_string_vector_make(&found) ||
        uhd_usrp_find("type=b200", &found) ||
        uhd_string_vector_size(found, &count))
        goto done;
    for (size_t i = 0; i < count; i++) {
        char address[512] = "", *save, *id = NULL;
        bool b210 = false;
        if (uhd_string_vector_at(found, i, address, sizeof(address) - 1))
            goto done;
        for (char *kv = strtok_r(address, ",", &save); kv;
             kv = strtok_r(NULL, ",", &save)) {
            if (!strcmp(kv, "product=B210"))
                b210 = true;
            if (!strncmp(kv, "serial=", 7))
                id = kv + 7;
        }
        if (!b210 || !id || !*id || !b210_serial_valid(id) ||
            (*wanted && strcmp(id, wanted)))
            continue;
        if (*serial) {
            fd_log(FD_LOG_ERROR, "b210-rx: ambiguous selection, set "
                   "radio.rx_device to the full serial");
            err = EINVAL;
            goto done;
        }
        strcpy(serial, id);
    }
    err = *serial ? 0 : ENODEV;
    if (err)
        fd_log(FD_LOG_ERROR, "b210-rx: no matching B210");
done:
    if (err == EIO)
        driver_error("discovery");
    if (found)
        uhd_string_vector_free(&found);
    return err;
}

static int b210_stream(void *user, bool start)
{
    struct b210 *d = user;
    uhd_stream_cmd_t cmd = {
        .stream_mode = start ? UHD_STREAM_MODE_START_CONTINUOUS :
                               UHD_STREAM_MODE_STOP_CONTINUOUS,
        .stream_now = true
    };
    if (uhd_rx_streamer_issue_stream_cmd(d->rx, &cmd)) {
        driver_error(start ? "start RX" : "stop RX");
        return -1;
    }
    return 0;
}

/* Keep whole seconds out of the floating-point conversion. A sample is
 * exactly 128 ticks, so even a one-tick discontinuity is detectable. */
static int ticks(int64_t sec, double frac, uint64_t *tick)
{
    if (sec < 0 || (uint64_t)sec >= UINT64_MAX / B210_MASTER ||
        !(frac >= 0 && frac < 1))
        return -1;
    *tick = (uint64_t)sec * B210_MASTER + llround(frac * B210_MASTER);
    return 0;
}

static int b210_clock(void *user, uint64_t *tick)
{
    struct b210 *d = user;
    int64_t sec;
    double frac;
    if (uhd_usrp_get_time_now(d->usrp, 0, &sec, &frac)) {
        driver_error("read clock");
        return -1;
    }
    return ticks(sec, frac, tick);
}

static const char *b210_read(void *user, fart_cf32_t *iq, uint64_t *tick)
{
    struct b210 *d = user;
    void *buffers[] = { iq };
    size_t n;
    bool sequence, timestamp;
    int64_t sec;
    double frac;
    uhd_rx_metadata_error_code_t code;

    if (uhd_rx_streamer_recv(d->rx, buffers, B210_BLOCK, &d->md, 0.25, false, &n) ||
        uhd_rx_metadata_error_code(d->md, &code) ||
        uhd_rx_metadata_out_of_sequence(d->md, &sequence) ||
        uhd_rx_metadata_has_time_spec(d->md, &timestamp))
        goto fail;
    if (sequence || code == UHD_RX_METADATA_ERROR_CODE_OVERFLOW) {
        errno = EOVERFLOW;
        return sequence ? "sequence" : "overrun";
    }
    if (code == UHD_RX_METADATA_ERROR_CODE_TIMEOUT) {
        errno = ETIMEDOUT;
        return "timeout";
    }
    if (code != UHD_RX_METADATA_ERROR_CODE_NONE) {
        fd_log(FD_LOG_ERROR, "b210-rx: metadata error 0x%x", code);
        errno = EIO;
        return "metadata";
    }
    if (!timestamp || n != B210_BLOCK) {
        errno = EIO;
        return timestamp ? "invalid_count" : "missing_timestamp";
    }
    if (uhd_rx_metadata_time_spec(d->md, &sec, &frac))
        goto fail;
    if (ticks(sec, frac, tick)) {
        errno = EIO;
        return "invalid_timestamp";
    }
    return NULL;
fail:
    driver_error("receive");
    errno = EIO;
    return "device";
}

void *b210_input(const char *serial, double hz, const struct rx_source **out,
                 uhd_usrp_handle *handle)
{
    static const struct rx_source source = {
        .name = "b210-rx", .radio_rate = B210_RATE,
        .ticks_us = B210_MASTER / 1000000,
        .stream = b210_stream, .read = b210_read, .clock = b210_clock,
        .close = b210_close
    };
    char selected[SERIAL_LEN] = "", args[160], model[64] = "", ant[64] = "";
    char version[128] = "";
    double master, rate, tuned, gain;
    size_t channel = 0, packet;
    uhd_tune_request_t tune = {
        .target_freq = hz, .rf_freq_policy = UHD_TUNE_REQUEST_POLICY_AUTO,
        .dsp_freq_policy = UHD_TUNE_REQUEST_POLICY_AUTO, .args = ""
    };
    uhd_tune_result_t result;
    uhd_stream_args_t stream = {
        .cpu_format = "fc32", .otw_format = "sc16", .args = "",
        .channel_list = &channel, .n_channels = 1
    };
    int err = b210_serial_valid(serial) ? select_board(serial, selected) : EINVAL;
    if (err) {
        errno = err;
        return NULL;
    }
    struct b210 *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    snprintf(args, sizeof(args), "type=b200,serial=%s,master_clock_rate=%u,"
             "recv_frame_size=1040", selected, B210_MASTER);
    if (uhd_usrp_make(&d->usrp, args) ||
        uhd_usrp_get_mboard_name(d->usrp, 0, model, sizeof(model) - 1)) {
        driver_error("open");
        goto fail;
    }
    if (strcmp(model, "B210")) {
        fd_log(FD_LOG_ERROR, "b210-rx: unexpected motherboard %s", model);
        goto fail;
    }
    if (uhd_usrp_set_rx_rate(d->usrp, B210_RATE, 0) ||
        uhd_usrp_set_rx_antenna(d->usrp, "RX2", 0) ||
        uhd_usrp_set_rx_freq(d->usrp, &tune, 0, &result) ||
        uhd_usrp_set_rx_gain(d->usrp, 25, 0, "") ||
        uhd_usrp_get_master_clock_rate(d->usrp, 0, &master) ||
        uhd_usrp_get_rx_rate(d->usrp, 0, &rate) ||
        uhd_usrp_get_rx_antenna(d->usrp, 0, ant, sizeof(ant) - 1) ||
        uhd_usrp_get_rx_freq(d->usrp, 0, &tuned) ||
        uhd_usrp_get_rx_gain(d->usrp, 0, "", &gain)) {
        driver_error("configure RX0");
        goto fail;
    }
    if (master != B210_MASTER || rate != B210_RATE || strcmp(ant, "RX2") ||
        !isfinite(tuned) || fabs(tuned - hz) > 1.0) {
        fd_log(FD_LOG_ERROR, "b210-rx: unexpected RX settings master=%g "
               "rate=%g antenna=%s frequency_hz=%.2f", master, rate, ant, tuned);
        goto fail;
    }
    if (uhd_rx_metadata_make(&d->md) || uhd_rx_streamer_make(&d->rx) ||
        uhd_usrp_get_rx_stream(d->usrp, &stream, d->rx) ||
        uhd_rx_streamer_max_num_samps(d->rx, &packet)) {
        driver_error("create RX stream");
        goto fail;
    }
    uhd_get_version_string(version, sizeof(version) - 1);
    fd_log(FD_LOG_INFO, "b210-rx: UHD=%s channel=0 antenna=%s rate=%.0f "
           "master_hz=%.0f frequency_hz=%.1f gain_db=%.1f max_packet_samples=%zu",
           version, ant, rate, master, tuned, gain, packet);
    *out = &source;
    *handle = d->usrp;
    return d;
fail:
    b210_close(d);
    errno = EIO;
    return NULL;
}

fart_radio_t *b210_rx_open(const char *serial, double hz)
{
    const struct rx_source *source;
    uhd_usrp_handle handle;
    void *d = b210_input(serial, hz, &source, &handle);
    return d ? rx_queue_open(source, d) : NULL;
}
