/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test the production UHD adapter and worker without a board or libuhd.
 * Only the RX calls below resolve in this executable. */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "device.h"
#include <uhd.h>
#include "fart/phy.h"

#define REQUIRE(x) do { if (!(x)) { \
    fprintf(stderr, "failed at %s:%d: %s\n", __FILE__, __LINE__, #x); \
    abort(); \
} } while (0)

enum scenario {
    SIGNAL, GAP, REPEAT, SHORT_READ, NO_TIME, INVALID_TIME, OVERRUN, SEQUENCE,
    TIMEOUT, DISCONNECT, PACKET_ERROR, SATURATE, BAD_CLOCK, BAD_RATE, BAD_MASTER,
    BAD_MODEL, BAD_STREAM, BAD_START
};
enum { HZ = 438100000, BLOCKS = 64, N = BLOCKS * RX_BLOCK, TICKS = 32768 };
static fart_cf32_t samples[N];
/* Cross a whole second on the first read. Floating point seconds alone
 * at this epoch would lose individual master ticks. */
static const uint64_t origin = UINT64_C(1700000000) * 32000000 - 7;
static enum scenario mode;
static unsigned reads, handles, opens, starts, stops;
static sem_t credit, stopped;

#define MAKE_HANDLE() do { *h = malloc(1); REQUIRE(*h); handles++; return 0; } while (0)
#define FREE_HANDLE() do { REQUIRE(*h); free(*h); *h = NULL; handles--; return 0; } while (0)

uhd_error uhd_string_vector_make(uhd_string_vector_handle *h) { MAKE_HANDLE(); }
uhd_error uhd_string_vector_free(uhd_string_vector_handle *h) { FREE_HANDLE(); }
uhd_error uhd_rx_metadata_make(uhd_rx_metadata_handle *h) { MAKE_HANDLE(); }
uhd_error uhd_rx_metadata_free(uhd_rx_metadata_handle *h) { FREE_HANDLE(); }
uhd_error uhd_rx_streamer_make(uhd_rx_streamer_handle *h) { MAKE_HANDLE(); }
uhd_error uhd_rx_streamer_free(uhd_rx_streamer_handle *h) { FREE_HANDLE(); }
uhd_error uhd_usrp_free(uhd_usrp_handle *h) { FREE_HANDLE(); }

uhd_error uhd_usrp_find(const char *args, uhd_string_vector_handle *found)
{
    REQUIRE(!strcmp(args, "type=b200") && *found);
    return 0;
}

uhd_error uhd_string_vector_size(uhd_string_vector_handle h, size_t *n)
{
    *n = 3;
    return 0;
}

uhd_error uhd_string_vector_at(uhd_string_vector_handle h, size_t i, char *out, size_t n)
{
    const char *boards[] = { "serial=AB1,product=B210", "serial=X,product=B200",
                             "type=b200,product=B210,serial=AB" };
    REQUIRE(i < 3);
    snprintf(out, n, "%s", boards[i]);
    return 0;
}

uhd_error uhd_usrp_make(uhd_usrp_handle *h, const char *args)
{
    REQUIRE(!strcmp(args, "type=b200,serial=AB,master_clock_rate=32000000,"
                          "recv_frame_size=1040"));
    opens++;
    MAKE_HANDLE();
}

uhd_error uhd_get_last_error(char *out, size_t n)
{
    snprintf(out, n, "injected error");
    return 0;
}
uhd_error uhd_get_version_string(char *out, size_t n)
{
    snprintf(out, n, "mock");
    return 0;
}
uhd_error uhd_usrp_get_mboard_name(uhd_usrp_handle h, size_t i, char *out, size_t n)
{
    REQUIRE(!i);
    snprintf(out, n, "%s", mode == BAD_MODEL ? "B200" : "B210");
    return 0;
}
uhd_error uhd_usrp_get_master_clock_rate(uhd_usrp_handle h, size_t i, double *v)
{
    REQUIRE(!i);
    *v = mode == BAD_MASTER ? 16000000 : 32000000;
    return 0;
}
uhd_error uhd_usrp_set_rx_freq(uhd_usrp_handle h, uhd_tune_request_t *req,
                               size_t i, uhd_tune_result_t *result)
{
    REQUIRE(!i && req->target_freq == HZ);
    return 0;
}
uhd_error uhd_usrp_get_rx_freq(uhd_usrp_handle h, size_t i, double *v)
{
    REQUIRE(!i);
    *v = HZ;
    return 0;
}
uhd_error uhd_usrp_set_rx_rate(uhd_usrp_handle h, double rate, size_t i)
{
    REQUIRE(!i && rate == 250000);
    return 0;
}
uhd_error uhd_usrp_get_rx_rate(uhd_usrp_handle h, size_t i, double *v)
{
    REQUIRE(!i);
    *v = mode == BAD_RATE ? 249999 : 250000;
    return 0;
}
uhd_error uhd_usrp_set_rx_gain(uhd_usrp_handle h, double gain, size_t i, const char *name)
{
    REQUIRE(!i && gain == 25);
    return 0;
}
uhd_error uhd_usrp_get_rx_gain(uhd_usrp_handle h, size_t i, const char *name, double *v)
{
    REQUIRE(!i);
    *v = 25;
    return 0;
}
uhd_error uhd_usrp_set_rx_antenna(uhd_usrp_handle h, const char *ant, size_t i)
{
    REQUIRE(!i && !strcmp(ant, "RX2"));
    return 0;
}
uhd_error uhd_usrp_get_rx_antenna(uhd_usrp_handle h, size_t i, char *out, size_t n)
{
    REQUIRE(!i);
    snprintf(out, n, "RX2");
    return 0;
}
uhd_error uhd_usrp_get_rx_stream(uhd_usrp_handle h, uhd_stream_args_t *a,
                                 uhd_rx_streamer_handle out)
{
    REQUIRE(a->n_channels == 1 && !a->channel_list[0]);
    REQUIRE(!strcmp(a->cpu_format, "fc32") && !strcmp(a->otw_format, "sc16"));
    return mode == BAD_STREAM ? UHD_ERROR_IO : 0;
}
uhd_error uhd_rx_streamer_max_num_samps(uhd_rx_streamer_handle h, size_t *n)
{
    *n = 254; /* deliberately different from a modem block */
    return 0;
}
uhd_error uhd_rx_streamer_issue_stream_cmd(uhd_rx_streamer_handle h,
                                            const uhd_stream_cmd_t *cmd)
{
    REQUIRE(cmd->stream_now);
    if (cmd->stream_mode == UHD_STREAM_MODE_START_CONTINUOUS) {
        if (mode == BAD_START)
            return UHD_ERROR_IO;
        starts++;
    } else {
        REQUIRE(cmd->stream_mode == UHD_STREAM_MODE_STOP_CONTINUOUS);
        stops++;
        REQUIRE(sem_post(&stopped) == 0);
    }
    return 0;
}

static void split_ticks(uint64_t tick, int64_t *sec, double *frac)
{
    *sec = tick / 32000000;
    *frac = (tick % 32000000) / 32000000.0;
}

uhd_error uhd_usrp_get_time_now(uhd_usrp_handle h, size_t i, int64_t *sec, double *frac)
{
    REQUIRE(!i);
    split_ticks(origin + reads * TICKS, sec, frac);
    return mode == BAD_CLOCK ? UHD_ERROR_IO : 0;
}
uhd_error uhd_rx_metadata_time_spec(uhd_rx_metadata_handle h, int64_t *sec, double *frac)
{
    uint64_t tick = origin + (reads - 1) * TICKS;
    if (reads > 1 && mode == GAP)
        tick++;
    if (reads > 1 && mode == REPEAT)
        tick -= TICKS;
    split_ticks(tick, sec, frac);
    if (mode == INVALID_TIME)
        *frac = NAN;
    return 0;
}
uhd_error uhd_rx_metadata_has_time_spec(uhd_rx_metadata_handle h, bool *v)
{
    *v = mode != NO_TIME;
    return 0;
}
uhd_error uhd_rx_metadata_out_of_sequence(uhd_rx_metadata_handle h, bool *v)
{
    *v = mode == SEQUENCE;
    return 0;
}
uhd_error uhd_rx_metadata_error_code(uhd_rx_metadata_handle h, uhd_rx_metadata_error_code_t *v)
{
    *v = mode == OVERRUN ? UHD_RX_METADATA_ERROR_CODE_OVERFLOW :
         mode == TIMEOUT ? UHD_RX_METADATA_ERROR_CODE_TIMEOUT :
         mode == PACKET_ERROR ? UHD_RX_METADATA_ERROR_CODE_BAD_PACKET :
         UHD_RX_METADATA_ERROR_CODE_NONE;
    return 0;
}
uhd_error uhd_rx_streamer_recv(uhd_rx_streamer_handle h, void **buffers, size_t n,
                               uhd_rx_metadata_handle *md, double timeout,
                               bool one_packet, size_t *actual)
{
    REQUIRE(*md && !one_packet && timeout > 0 && n == 256);
    if (mode == DISCONNECT)
        return UHD_ERROR_USB;
    if (mode == SIGNAL) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec++;
        if (sem_timedwait(&credit, &until)) {
            *actual = 0; /* bounded wait while close joins the worker */
            return 0;
        }
    }
    REQUIRE(reads < BLOCKS);
    memcpy(buffers[0], samples + reads * n, n * sizeof(*samples));
    reads++;
    *actual = mode == SHORT_READ ? n - 1 : n;
    return 0;
}

static int next(fart_radio_t *r, struct fart_radio_block *b)
{
    struct pollfd p = { .fd = fart_radio_fd(r), .events = POLLIN };
    REQUIRE(p.fd >= 0 && poll(&p, 1, 2000) == 1 && p.revents == POLLIN);
    return fart_radio_recv(r, b);
}

static fart_radio_t *start(enum scenario test)
{
    reads = 0;
    mode = test;
    fart_radio_t *r = b210_rx_open("AB", HZ);
    REQUIRE(r && starts == stops);
    return r;
}

static void fault(enum scenario test, int err)
{
    struct fart_radio_block b;
    fart_radio_t *r = start(test);
    REQUIRE(fart_radio_fd(r) >= 0);
    /* Wait for the simulated device to stop before draining any backlog. */
    if (test != BAD_START)
        REQUIRE(sem_wait(&stopped) == 0);
    REQUIRE(next(r, &b) < 0 && errno == err);
    REQUIRE(fart_radio_recv(r, &b) < 0 && errno == err);
    fart_radio_close(r);
    if (test == SATURATE)
        REQUIRE(reads == RX_DEPTH + 1);
    if (test == GAP || test == REPEAT)
        REQUIRE(reads == 2);
}

static uint8_t payload[2][96];
static unsigned decoded;
static void frame(void *user, const uint8_t *data, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    REQUIRE(m->crc_ok && m->phy_id == 8 && decoded < 2);
    REQUIRE(len == sizeof(payload[0]) && !memcmp(data, payload[decoded], len));
    decoded++;
}

static void signal_test(void)
{
    struct fart_phy_config cfg = { .profile = 8, .sample_rate = 250000, .rx_cb = frame };
    fart_phy_t *phy = fart_phy_create(&cfg);
    REQUIRE(phy);
    /* Stagger both starts across block boundaries. */
    for (unsigned i = 0; i < 2; i++) {
        unsigned off = 1001 + i * (N / 2 + 47);
        for (unsigned j = 0; j < sizeof(payload[i]); j++)
            payload[i][j] = j * 17 + i;
        long n = phy->ops->modulate(phy, payload[i], sizeof(payload[i]),
                                    samples + off, N - off);
        REQUIRE(n > 0 && n < N / 2 - 2000);
    }
    fart_radio_t *r = start(SIGNAL);
    struct fart_radio_info info;
    REQUIRE(fart_radio_get_info(r, &info) == 0 && info.sample_rate == 250000 &&
            info.block_len == 256 && info.radio_rate == 250000 &&
            info.radio_rate_fixed == info.radio_rate && info.start_index == 0);
    struct fart_radio_block b;
    REQUIRE(fart_radio_recv(r, &b) < 0 && errno == EAGAIN);
    REQUIRE(fart_radio_send(r, false, NULL) < 0 && errno == EALREADY);
    for (unsigned k = 0; k < BLOCKS; k++) {
        if (!(k % 4))
            for (int j = 0; j < 4; j++)
                REQUIRE(sem_post(&credit) == 0);
        REQUIRE(next(r, &b) == 0 && b.iq && !b.blanked && !b.keyed);
        REQUIRE(b.sample_index == k * RX_BLOCK);
        REQUIRE(!memcmp(b.iq, samples + b.sample_index, RX_BLOCK * sizeof(*samples)));
        REQUIRE(fart_radio_recv(r, &b) < 0 && errno == EINPROGRESS);
        if (!k) {
            REQUIRE(fart_radio_send_burst(r, RX_BLOCK, b.iq, RX_BLOCK,
                                          true, true) < 0 && errno == EPERM);
            REQUIRE(fart_radio_send(r, true, b.iq) < 0 && errno == EPERM);
        }
        phy->ops->receive(phy, b.iq, RX_BLOCK, b.sample_index);
        REQUIRE(fart_radio_send(r, false, NULL) == 0);
    }
    REQUIRE(decoded == 2);
    REQUIRE(fart_radio_send(r, false, NULL) < 0 && errno == EALREADY);
    phy->ops->destroy(phy);
    fart_radio_close(r);
    REQUIRE(sem_wait(&stopped) == 0);
    puts("profile 8: 2/2 CRC and payload matches through UHD adapter and queue");
}

int main(void)
{
    REQUIRE(sem_init(&credit, 0, 0) == 0 && sem_init(&stopped, 0, 0) == 0);
    REQUIRE(!b210_rx_open("", HZ) && !b210_rx_open("X", HZ));
    REQUIRE(!b210_rx_open("A", HZ) && !b210_rx_open("AB,addr=x", HZ));
    REQUIRE(!opens && !handles);
    for (mode = BAD_RATE; mode <= BAD_STREAM; mode++)
        REQUIRE(!b210_rx_open("AB", HZ) && !handles);
    fart_radio_close(start(SIGNAL));
    REQUIRE(!starts && !handles);
    signal_test();
    fault(GAP, EIO);
    fault(REPEAT, EIO);
    fault(SHORT_READ, EIO);
    fault(NO_TIME, EIO);
    fault(INVALID_TIME, EIO);
    fault(OVERRUN, EOVERFLOW);
    fault(SEQUENCE, EOVERFLOW);
    fault(TIMEOUT, ETIMEDOUT);
    fault(DISCONNECT, EIO);
    fault(PACKET_ERROR, EIO);
    fault(SATURATE, ENOBUFS);
    fault(BAD_CLOCK, EIO);
    fault(BAD_START, EIO);
    REQUIRE(starts == stops && !handles);
    sem_destroy(&stopped);
    sem_destroy(&credit);
    puts("PASS: RX2 only, stream contract, fault handling and cleanup");
    return 0;
}
