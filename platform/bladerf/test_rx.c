/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Link the production device and stream against these libbladeRF functions
 * only. No USB access, TX symbols, or test mode in the installed daemon. */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "device.h"
#include "fart/dsp.h"
#include "fart/phy.h"
#include "rx.h"

#define REQUIRE(x) do { if (!(x)) { \
    fprintf(stderr, "failed at %s:%d: %s\n", __FILE__, __LINE__, #x); \
    abort(); \
} } while (0)

enum scenario {
    SIGNAL, CONSTANT, GAP, REPEAT, SHORT_READ, OVERRUN, TIMEOUT, DISCONNECT,
    SATURATE, BAD_CLOCK, BAD_RATE, BAD_VERSION, BAD_START
};
enum { HZ = 438100000, BLOCKS = 64, N = BLOCKS * BRF_BLOCK };
static int16_t samples[BLOCKS][2 * BRF_RAW];
static const uint64_t origin = (UINT64_C(1) << 35) + 7;
static enum scenario mode;
static unsigned reads, opens, closes, starts, stops;
static sem_t credit, stopped;
static struct bladerf_devinfo boards[2] = { { .serial = "A" }, { .serial = "B" } };

void bladerf_version(struct bladerf_version *v)
{
    *v = (struct bladerf_version){ 2, mode == BAD_VERSION ? 5 : 6, 0, "fake" };
}
int bladerf_get_device_list(struct bladerf_devinfo **list)
{
    *list = boards;
    return 2;
}
void bladerf_free_device_list(struct bladerf_devinfo *list) { REQUIRE(list == boards); }
int bladerf_open_with_devinfo(struct bladerf **d, struct bladerf_devinfo *entry)
{
    REQUIRE(entry == &boards[1]);
    *d = (struct bladerf *)entry;
    opens++;
    return 0;
}
void bladerf_close(struct bladerf *d) { closes++; }
const char *bladerf_get_board_name(struct bladerf *d) { return "bladerf2"; }
const char *bladerf_strerror(int code) { return "injected error"; }
int bladerf_is_fpga_configured(struct bladerf *d) { return 1; }
int bladerf_set_sample_rate(struct bladerf *d, bladerf_channel c,
                            bladerf_sample_rate rate, bladerf_sample_rate *actual)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0) && rate == 1000000);
    *actual = rate;
    return 0;
}
int bladerf_get_sample_rate(struct bladerf *d, bladerf_channel c, bladerf_sample_rate *v)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0));
    *v = mode == BAD_RATE ? 999999 : 1000000;
    return 0;
}
int bladerf_set_frequency(struct bladerf *d, bladerf_channel c, bladerf_frequency hz)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0) && hz == HZ);
    return 0;
}
int bladerf_get_frequency(struct bladerf *d, bladerf_channel c, bladerf_frequency *hz)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0));
    *hz = HZ;
    return 0;
}
int bladerf_set_gain_mode(struct bladerf *d, bladerf_channel c, bladerf_gain_mode m)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0) && m == BLADERF_GAIN_MGC);
    return 0;
}
int bladerf_set_gain(struct bladerf *d, bladerf_channel c, bladerf_gain g)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0) && g == 20);
    return 0;
}
int bladerf_sync_config(struct bladerf *d, bladerf_channel_layout layout,
                        bladerf_format fmt, unsigned buffers, unsigned size,
                        unsigned transfers, unsigned timeout)
{
    REQUIRE(layout == BLADERF_RX_X1 && fmt == BLADERF_FORMAT_SC16_Q11_META);
    REQUIRE(buffers > transfers && size % 1024 == 0 && timeout);
    return 0;
}
int bladerf_enable_module(struct bladerf *d, bladerf_channel c, bool enable)
{
    REQUIRE(c == BLADERF_CHANNEL_RX(0));
    if (enable && mode == BAD_START)
        return BLADERF_ERR_IO;
    if (enable)
        starts++;
    else {
        stops++;
        REQUIRE(sem_post(&stopped) == 0);
    }
    return 0;
}
int bladerf_get_timestamp(struct bladerf *d, bladerf_direction dir, bladerf_timestamp *t)
{
    REQUIRE(dir == BLADERF_RX);
    *t = origin + reads * BRF_RAW;
    return mode == BAD_CLOCK ? BLADERF_ERR_IO : 0;
}
int bladerf_sync_rx(struct bladerf *d, void *iq, unsigned n,
                    struct bladerf_metadata *m, unsigned timeout)
{
    REQUIRE(n == 1024 && timeout && m->flags == UINT32_C(0x80000000));
    if (mode == TIMEOUT)
        return BLADERF_ERR_TIMEOUT;
    if (mode == DISCONNECT)
        return BLADERF_ERR_NODEV;
    if (mode == SIGNAL || mode == CONSTANT) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += timeout * 1000000L;
        until.tv_sec += until.tv_nsec / 1000000000L;
        until.tv_nsec %= 1000000000L;
        if (sem_timedwait(&credit, &until))
            return BLADERF_ERR_TIMEOUT;
    }
    REQUIRE(reads < BLOCKS);
    m->timestamp = origin + reads * n;
    if (reads && mode == GAP)
        m->timestamp++;
    if (reads && mode == REPEAT)
        m->timestamp -= n;
    m->actual_count = mode == SHORT_READ ? n - 1 : n;
    m->status = mode == OVERRUN ? BLADERF_META_STATUS_OVERRUN : 0;
    memcpy(iq, samples[reads++], sizeof(samples[0]));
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
    fart_radio_t *r = brf_rx_open("B", HZ);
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
        REQUIRE(reads == BRF_DEPTH + 1);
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
    static fart_cf32_t stream[N], raw[N * BRF_DECIM];
    /* Stagger both starts across block boundaries and let the FIR settle. */
    for (unsigned i = 0; i < 2; i++) {
        unsigned off = 1001 + i * (N / 2 + 47);
        for (unsigned j = 0; j < sizeof(payload[i]); j++)
            payload[i][j] = j * 17 + i;
        long n = phy->ops->modulate(phy, payload[i], sizeof(payload[i]),
                                    stream + off, N - off);
        REQUIRE(n > 0 && n < N / 2 - 2000);
    }
    fart_fir_interp_t *up = fart_fir_interp_create(4, 10, 70);
    REQUIRE(up);
    fart_fir_interp_execute_block(up, stream, N, raw);
    fart_fir_interp_destroy(up);
    for (unsigned i = 0; i < N * BRF_DECIM; i++) {
        int16_t *pair = &samples[i / BRF_RAW][2 * (i % BRF_RAW)];
        pair[0] = lrintf(1024 * crealf(raw[i]));
        pair[1] = lrintf(1024 * cimagf(raw[i]));
    }
    fart_radio_t *r = start(SIGNAL);
    struct fart_radio_info info;
    REQUIRE(fart_radio_get_info(r, &info) == 0 && info.sample_rate == 250000 &&
            info.block_len == 256 && info.radio_rate == 1000000 &&
            info.radio_rate_fixed == info.radio_rate && info.start_index == 0);
    for (unsigned k = 0; k < BLOCKS; k++) {
        if (!(k % 4))
            for (int j = 0; j < 4; j++)
                REQUIRE(sem_post(&credit) == 0);
        struct fart_radio_block b;
        REQUIRE(next(r, &b) == 0 && b.iq && !b.blanked && !b.keyed);
        REQUIRE(b.sample_index == k * BRF_BLOCK);
        phy->ops->receive(phy, b.iq, BRF_BLOCK, b.sample_index);
        REQUIRE(fart_radio_send(r, false, NULL) == 0);
    }
    REQUIRE(decoded == 2);
    phy->ops->destroy(phy);
    fart_radio_close(r);
    REQUIRE(sem_wait(&stopped) == 0);
    puts("profile 8: 2/2 CRC and payload matches through SC16 Q11 and 4:1 FIR");
}

static void block_test(void)
{
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < BRF_RAW; i++) {
            samples[j][2*i] = 512;
            samples[j][2*i + 1] = -1024;
        }
    fart_radio_t *r = start(CONSTANT);
    struct fart_radio_block b;
    REQUIRE(fart_radio_recv(r, &b) < 0 && errno == EAGAIN);
    REQUIRE(fart_radio_send(r, false, NULL) < 0 && errno == EALREADY);
    for (int j = 0; j < 2; j++) {
        REQUIRE(sem_post(&credit) == 0 && next(r, &b) == 0);
        for (int i = j ? 0 : 32; i < BRF_BLOCK; i++)
            REQUIRE(cabsf(b.iq[i] - (0.25f - 0.5f * I)) < 1e-5f);
        REQUIRE(fart_radio_recv(r, &b) < 0 && errno == EINPROGRESS);
        REQUIRE(fart_radio_send_burst(r, b.sample_index + BRF_BLOCK, b.iq,
                                      BRF_BLOCK, true, true) < 0 && errno == EPERM);
        REQUIRE(fart_radio_send(r, true, b.iq) < 0 && errno == EPERM);
        REQUIRE(fart_radio_send(r, false, NULL) == 0);
        REQUIRE(fart_radio_send(r, false, NULL) < 0 && errno == EALREADY);
    }
    fart_radio_close(r);
    REQUIRE(sem_wait(&stopped) == 0);
}

int main(void)
{
    REQUIRE(sem_init(&credit, 0, 0) == 0 && sem_init(&stopped, 0, 0) == 0);
    REQUIRE(!brf_rx_open("", HZ) && !brf_rx_open("unknown", HZ));
    mode = BAD_VERSION;
    REQUIRE(!brf_rx_open("B", HZ) && opens == 0);
    mode = BAD_RATE;
    REQUIRE(!brf_rx_open("B", HZ) && opens == 1 && closes == 1);
    fart_radio_close(start(CONSTANT));
    REQUIRE(starts == 0);
    block_test();
    signal_test();
    fault(GAP, EIO);
    fault(REPEAT, EIO);
    fault(SHORT_READ, EIO);
    fault(OVERRUN, EOVERFLOW);
    fault(TIMEOUT, ETIMEDOUT);
    fault(DISCONNECT, ENODEV);
    fault(SATURATE, ENOBUFS);
    fault(BAD_CLOCK, EIO);
    fault(BAD_START, EIO);
    REQUIRE(starts == stops && opens == closes);
    sem_destroy(&stopped);
    sem_destroy(&credit);
    puts("PASS: RX0 only, stream contract, fault handling and cleanup");
    return 0;
}
