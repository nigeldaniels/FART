/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Load the profile 8 decoder with reproducible bursts added to the modem
 * input, after any radio-specific decimation. Optional virtual ACKs, no hardware TX. */
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

#include "ack_capture.h"
#include "ack_queue.h"
#include "fart/chan_proto.h"
#include "mac_frame.h"
#include "testmsdu.h"

#include "fart/phy.h"
#include "log.h"
#include "rx_queue.h"
#if HAVE_B210
#include "b210/device.h"
#endif
#if HAVE_BLADERF
#include "bladerf/rx.h"
#endif

enum {
    HZ = 438100000, TARGET_DB = 12, SAMPLES = 32 * RX_RATE, PAIRS = 256,
    WARMUP = 128 * RX_BLOCK, FIRST = WARMUP * 2, PERIOD = 30973, SECOND = 5000,
    SHORT = 96, LONG = 1500, TEST_PAIRS = 8, NET = 0x4D17
};
_Static_assert(SAMPLES % RX_BLOCK == 0 && FIRST + PAIRS * PERIOD <= SAMPLES,
               "the full schedule must fit");

struct burst {
    uint8_t payload[LONG];
    unsigned len, start, end;
    bool matched;
    int64_t decode_us, ready_us;
    unsigned reply_index, reply_blocks;
    int64_t end_us, submit_us, first_us, last_us;
};

struct trial {
    struct burst frames[2 * PAIRS];
    unsigned count, matched, invalid, blocks, slow_blocks;
    int64_t block_end_us, entered_us;
    double calibration, background;
    float gain;
    bool live, blanked, timed;
    struct ack_capture handoff;
    unsigned compared;
    int peer;
    unsigned ended, ack_blocks;
};

static int64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static uint32_t random_word(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static double energy(const fart_cf32_t *v, unsigned n)
{
    double sum = 0;
    for (unsigned i = 0; i < n; i++)
        sum += crealf(v[i]) * crealf(v[i]) + cimagf(v[i]) * cimagf(v[i]);
    return sum;
}

/* Prepare before USB starts. The odd period visits every block alignment.
 * Normalize each complete burst to unit mean power before mixing. */
static int prepare(struct trial *t, fart_phy_t *phy, fart_cf32_t *signal)
{
    uint32_t seed = 0x7352;
    for (unsigned k = 0; k < t->count; k++) {
        struct burst *b = &t->frames[k];
        b->len = k % 2 ? LONG : SHORT;
        unsigned pair = FIRST + k / 2 * PERIOD;
        b->start = pair + (k % 2 ? SECOND : 0);
        if (t->peer >= 0) {
            uint8_t msdu[LONG];
            size_t len = b->len - FART_DATA_HDR_LEN;
            struct fart_frame_hdr h = {
                .type = FART_FT_DATA, .version = FART_MAC_VERSION,
                .network_id = NET, .src = 1, .dst = 2
            };
            fd_test_msdu(msdu, len, FD_TEST_MAGIC, h.src, k,
                         fart_samples_to_us(b->start, RX_RATE));
            if (fart_frame_build_data(b->payload, sizeof(b->payload), &h,
                                      fart_seqctl(k, 0), FART_PT_TEST, msdu,
                                      len) != b->len)
                return -1;
        } else {
            b->payload[0] = k & 255;
            b->payload[1] = k >> 8;
            for (unsigned i = 2; i < b->len; i++)
                b->payload[i] = random_word(&seed) >> 24;
        }
        unsigned limit = pair + (k % 2 ? PERIOD : SECOND);
        size_t n = phy->ops->airtime(phy, b->len);
        fart_cf32_t *v = signal + b->start;
        if (!n || n > limit - b->start - RX_BLOCK ||
            phy->ops->modulate(phy, b->payload, b->len, v, n) != (long)n)
            return -1;
        b->end = b->start + n;
        double power = energy(v, n) / n;
        if (!(power > 0) || !isfinite(power))
            return -1;
        float scale = 1.0 / sqrt(power);
        double step = k / 2 % 2 ? 2 * M_PI * 500 / RX_RATE : 0;
        for (unsigned i = 0; i < n; i++) {
            double phase = 0.37 * k + step * i;
            v[i] *= scale * (fart_cf32_t)(cos(phase) + I * sin(phase));
        }
    }
    return 0;
}

/* A private virtual station answers each block. The real receiver never
 * sees its response. Reuse the consumed input space for offline decoding. */
struct packet {
    struct fart_chan_hdr h;
    fart_cf32_t iq[RX_BLOCK];
};
_Static_assert(sizeof(struct packet) == sizeof(struct fart_chan_hdr) +
               RX_BLOCK * sizeof(fart_cf32_t), "channel packet layout");

static int exchange(struct trial *t, const fart_cf32_t *mix, unsigned index,
                    fart_cf32_t *capture)
{
    unsigned end = index + RX_BLOCK;
    if (t->ended < t->count && t->frames[t->ended].end <= end) {
        struct burst *b = &t->frames[t->ended++];
        /* Freeze this projection even if a clock query occurs mid-reply. */
        b->end_us = t->block_end_us - (end - b->end) * (1000000 / RX_RATE);
    }
    struct packet p;
    p.h = (struct fart_chan_hdr){
        .magic = FART_CHAN_MAGIC, .version = FART_CHAN_VERSION,
        .type = FART_CHAN_RX_BLOCK, .sample_index = index,
        .flags = t->blanked ? FART_CHAN_F_RX_BLANKED : 0,
        .count = t->blanked ? 0 : RX_BLOCK
    };
    if (!t->blanked)
        memcpy(p.iq, mix, sizeof(p.iq));
    ssize_t size = t->blanked ? sizeof(p.h) : sizeof(p);
    if (send(t->peer, &p, size, MSG_NOSIGNAL) != size)
        return -1;
    ssize_t n = recv(t->peer, &p, sizeof(p), MSG_TRUNC);
    int64_t now = now_us();
    if (n < (ssize_t)sizeof(p.h) || p.h.magic != FART_CHAN_MAGIC ||
        p.h.version != FART_CHAN_VERSION || p.h.type != FART_CHAN_TX_BLOCK ||
        p.h.sample_index != index)
        return -1;
    if (!p.h.flags) {
        memset(capture, 0, sizeof(p.iq));
        t->blanked = false;
        return n == sizeof(p.h) && !p.h.count ? 0 : -1;
    }
    if (p.h.flags != FART_CHAN_F_TX_ACTIVE || p.h.count != RX_BLOCK ||
        n != sizeof(p) || !t->ended || !isfinite(energy(p.iq, RX_BLOCK)))
        return -1;

    /* Exactly one contiguous burst in the gap following this DATA.
     * TX_BLOCK(k) takes effect at the start of RX_BLOCK(k+1). */
    struct burst *b = &t->frames[t->ended - 1];
    if (b->reply_blocks >= t->ack_blocks ||
        (b->reply_blocks && !t->blanked) ||
        (t->ended < t->count && end + RX_BLOCK > t->frames[t->ended].start))
        return -1;
    if (!b->reply_blocks) {
        b->reply_index = index;
        b->first_us = now - b->end_us;
        if (t->timed) {
            /* The station sends this before its first virtual block.
             * Both processes use the same host monotonic clock. */
            struct ack_capture *a = &t->handoff;
            if (recv(STDIN_FILENO, a, sizeof(*a), MSG_TRUNC | MSG_DONTWAIT)
                    != sizeof(*a) || a->start != end ||
                a->submitted_us < t->entered_us || a->submitted_us > now) {
                fputs("missing or inconsistent ACK handoff\n", stderr);
                return -1;
            }
            b->submit_us = a->submitted_us - b->end_us;
        }
    }
    if (t->timed) {
        if (memcmp(t->handoff.iq + b->reply_blocks * RX_BLOCK, p.iq, sizeof(p.iq))) {
            fputs("ACK samples or padding differ from handoff\n", stderr);
            return -1;
        }
        if (b->reply_blocks + 1 == t->ack_blocks)
            t->compared++;
    }
    b->last_us = now - b->end_us;
    b->reply_blocks++;
    t->blanked = true;
    memcpy(capture, p.iq, sizeof(p.iq));
    return 0;
}

static void decoded_ack(void *user, const uint8_t *frame, size_t len,
                        const struct fart_phy_rx_meta *m)
{
    struct trial *t = user;
    struct fart_frame_hdr h;
    if (!m->crc_ok)
        return;
    if (m->phy_id != 8 || len != FART_ACK_LEN || fart_frame_parse(frame, len, &h) ||
        h.type != FART_FT_ACK || h.flags || h.network_id != NET ||
        h.src != 2 || h.dst != 1) {
        t->invalid++;
        return;
    }
    uint16_t sc = fart_get16(frame + FART_HDR_LEN);
    unsigned k = fart_seqctl_seq(sc);
    if (k >= t->count || fart_seqctl_frag(sc)) {
        t->invalid++;
        return;
    }
    struct burst *b = &t->frames[k];
    if (b->matched || b->reply_blocks != t->ack_blocks ||
        m->start + 8 < b->reply_index || m->start > b->reply_index + 8) {
        t->invalid++;
        return;
    }
    b->matched = true;
    t->matched++;
}

static int replay(fart_phy_t *phy, const fart_cf32_t *capture, unsigned blocks)
{
    for (unsigned i = 0; i < blocks * RX_BLOCK; i += RX_BLOCK)
        if (phy->ops->receive(phy, capture + i, RX_BLOCK, i))
            return -1;
    return 0;
}

static void decoded(void *user, const uint8_t *frame, size_t len,
                    const struct fart_phy_rx_meta *m)
{
    int64_t now = now_us();
    struct trial *t = user;
    if (!m->crc_ok)
        return;
    unsigned id = len >= 2 ? frame[0] + 256u * frame[1] : t->count;
    if (id >= t->count || m->phy_id != 8) {
        t->invalid++;
        return;
    }
    struct burst *b = &t->frames[id];
    if (b->matched || len != b->len || memcmp(frame, b->payload, len) ||
        m->start < b->start - 8 || m->start > b->start + 8) {
        t->invalid++;
        return;
    }
    b->matched = true;
    t->matched++;
    /* Anchor to the actual end of this injected waveform, even if the
     * decoder needed samples in the next block to finish. */
    int64_t after = (int64_t)(t->blocks + 1) * RX_BLOCK - b->end;
    b->ready_us = now - t->block_end_us + after * (1000000 / RX_RATE);
    b->decode_us = now - t->entered_us;
}

static int compare(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static void timing(const char *name, unsigned len, int64_t *v, unsigned n)
{
    qsort(v, n, sizeof(*v), compare);
    printf("load %s bytes=%u samples=%u min=%" PRId64 " p50=%" PRId64
           " p99=%" PRId64 " max=%" PRId64 "\n", name, len, n,
           v[0], v[(n - 1) / 2], v[(99 * n - 1) / 100], v[n - 1]);
}

/* Replay on the nominal sample timeline. Use the measured offsets from
 * each DATA end, so changing the hypothetical delay never changes the
 * input stream, virtual blanking or the measurements for later ACKs. */
static void schedules(const struct trial *t)
{
    enum { US = 1000000 / RX_RATE, LEAD = 1000 };
    static const unsigned delays[] = {4000, 6000, 8000, 9000, 9600, 9624, 10000, 12000};
    _Static_assert(RX_RATE * US == 1000000, "whole microseconds per sample");
    printf("load model lead_us=%u duration_us=%u period_samples=%u second_samples=%u\n",
           LEAD, ACK_PADDED * US, PERIOD, SECOND);
    for (size_t i = 0; i < sizeof(delays) / sizeof(*delays); i++) {
        for (unsigned mode = 0; mode < 2; mode++) {
            struct ack_queue q = {0};
            for (unsigned k = 0; k < t->count; k++) {
                const struct burst *b = &t->frames[k];
                int64_t end = (int64_t)b->end * US;
                /* Extend the same pair spacing past the final long frame. */
                int64_t next = k + 1 < t->count ? t->frames[k + 1].start :
                               FIRST + t->count / 2 * PERIOD;
                int64_t ready = end + (mode ? b->last_us : b->submit_us);
                ack_submit(&q, ready, end + delays[i], ACK_PADDED * US, next * US, LEAD);
            }
            printf("load schedule delay_us=%u method=%s accepted=%u late=%u "
                   "overlap=%u busy=%u\n", delays[i], mode ? "last" : "burst",
                   q.accepted, q.late, q.overlap, q.busy);
        }
    }
}

static void report(const struct trial *t)
{
    if (t->timed)
        printf("load handoff compared=%u\n", t->compared);
    for (unsigned j = 0; j < 2; j++) {
        int64_t first[PAIRS], last[PAIRS], gap[PAIRS];
        int64_t submit[PAIRS], to_first[PAIRS], to_last[PAIRS];
        unsigned n = 0, shifted = 0, len = t->frames[j].len;
        for (unsigned k = j; k < t->count; k += 2) {
            const struct burst *b = &t->frames[k];
            if (b->matched) {
                shifted += k / 2 % 2;
                if (t->peer >= 0) {
                    first[n] = b->first_us;
                    last[n] = b->last_us;
                    submit[n] = b->submit_us;
                    to_first[n] = first[n] - submit[n];
                    to_last[n] = last[n] - submit[n];
                    gap[n] = fart_samples_to_us(b->reply_index + RX_BLOCK - b->end,
                                                 RX_RATE);
                } else {
                    first[n] = b->decode_us;
                    last[n] = b->ready_us;
                }
                n++;
            }
        }
        printf("load frames bytes=%u expected=%u offset_0_ok=%u offset_500_ok=%u\n",
               len, t->count / 2, n - shifted, shifted);
        if (t->peer >= 0 && n) {
            timing("virtual_ack_gap_us", len, gap, n);
            if (t->live) {
                timing("end_to_first_ack_block_us", len, first, n);
                timing("end_to_last_ack_block_us", len, last, n);
                if (t->timed) {
                    timing("end_to_submit_us", len, submit, n);
                    timing("submit_to_first_us", len, to_first, n);
                    timing("submit_to_last_us", len, to_last, n);
                }
            }
        } else if (t->live && n) {
            timing("final_block_to_callback_us", len, first, n);
            timing("burst_end_to_callback_us", len, last, n);
        }
    }
}

/* Only native receive-only constructors are reachable in hardware mode. */
static fart_radio_t *open_rx(const char *name, const char *serial)
{
#if HAVE_B210
    if (!strcmp(name, "b210"))
        return b210_rx_open(serial, HZ);
#endif
#if HAVE_BLADERF
    if (!strcmp(name, "bladerf"))
        return brf_rx_open(serial, HZ);
#endif
    errno = ENOTSUP;
    return NULL;
}

static int receive_block(fart_radio_t *radio, struct pollfd *p,
                         struct fart_radio_block *block)
{
    int rc;
    do {
        rc = poll(p, 1, 2000);
    } while (rc < 0 && errno == EINTR);
    if (rc == 1 && p->revents == POLLIN)
        return fart_radio_recv(radio, block);
    if (rc >= 0)
        errno = rc ? EIO : ETIMEDOUT;
    return -1;
}

static int run(struct trial *t, fart_phy_t *phy, fart_cf32_t *signal,
               unsigned blocks, fart_radio_t *radio)
{
    struct pollfd p = { .events = POLLIN };
    uint32_t seed = 0x9142;
    if (radio) {
        struct fart_radio_info info;
        if (fart_radio_get_info(radio, &info) || info.sample_rate != RX_RATE ||
            info.block_len != RX_BLOCK || (p.fd = fart_radio_fd(radio)) < 0)
            return -1;
    }

    for (; t->blocks < blocks; t->blocks++) {
        unsigned index = t->blocks * RX_BLOCK;
        fart_cf32_t noise[RX_BLOCK], mix[RX_BLOCK];
        struct fart_radio_block b = { .iq = noise, .sample_index = index };
        if (radio) {
            if (receive_block(radio, &p, &b)) {
                perror("receive");
                return -1;
            }
            t->block_end_us = rx_queue_block_end_us(radio);
        } else {
            /* Independent deterministic complex noise for offline CTest. */
            for (unsigned i = 0; i < RX_BLOCK; i++) {
                float re = (random_word(&seed) >> 8) * 0x1p-24f - 0.5f;
                float im = (random_word(&seed) >> 8) * 0x1p-24f - 0.5f;
                noise[i] = 0.001f * (re + I * im);
            }
        }
        t->entered_us = now_us();
        if (b.sample_index != index || !b.iq || b.blanked || b.keyed ||
            t->block_end_us < 0)
            return -1;
        double power = energy(b.iq, RX_BLOCK);
        if (!isfinite(power))
            return -1;
        if (index >= WARMUP && index < FIRST)
            t->calibration += power;
        if (index == FIRST) {
            double mean = t->calibration / (FIRST - WARMUP);
            if (!(mean > 0)) {
                fprintf(stderr, "zero background power\n");
                return -1;
            }
            t->gain = sqrt(mean * pow(10, TARGET_DB / 10.0));
        }
        if (index >= FIRST)
            t->background += power;
        for (unsigned i = 0; i < RX_BLOCK; i++)
            mix[i] = b.iq[i] + t->gain * signal[index + i];
        int rc = t->peer >= 0 ? exchange(t, mix, index, signal + index) :
                                phy->ops->receive(phy, mix, RX_BLOCK, index);
        /* No active sample or flag from the socket goes to a radio. */
        if (radio && fart_radio_send(radio, false, NULL))
            return -1;
        if (rc) {
            fprintf(stderr, "block %u failed after %u DATA frames\n",
                    t->blocks, t->ended);
            return -1;
        }
        if (now_us() - t->entered_us > RX_BLOCK * (1000000 / RX_RATE))
            t->slow_blocks++;
    }
    return 0;
}

int main(int argc, char **argv)
{
    static struct trial t = { .peer = -1 };
    const char *program = argv[0];
    if (argc >= 4 && (!strcmp(argv[1], "--ack-fd") || !strcmp(argv[1], "--timed-ack-fd"))) {
        t.timed = !strcmp(argv[1], "--timed-ack-fd");
        char *end;
        errno = 0;
        long fd = strtol(argv[2], &end, 10);
        struct timeval timeout = { .tv_sec = 2 };
        if (errno || *end || fd < 3 || fd > INT_MAX || !ack_socket(fd) ||
            (t.timed && !ack_socket(STDIN_FILENO)) ||
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout))) {
            fprintf(stderr, "expected a local channel socket from qualify_ack.py\n");
            return 2;
        }
        t.peer = fd;
        argv += 2;
        argc -= 2;
    }
    if (argc < 2 || argc > 3 ||
        (strcmp(argv[1], "b210") && strcmp(argv[1], "bladerf") &&
         (strcmp(argv[1], "--self-test") || argc != 2))) {
        fprintf(stderr, "usage: %s [--ack-fd FD | --timed-ack-fd FD] "
                "{b210 [serial]|bladerf [serial]|--self-test}\n", program);
        return 2;
    }
    t.live = strcmp(argv[1], "--self-test") != 0;
    t.count = 2 * (t.live ? PAIRS : TEST_PAIRS);
    unsigned blocks = t.live ? SAMPLES / RX_BLOCK :
                      (FIRST + TEST_PAIRS * PERIOD + RX_BLOCK - 1) / RX_BLOCK;
    if (!t.live && t.peer >= 0)
        blocks = (2 * RX_RATE + RX_BLOCK - 1) / RX_BLOCK; /* fartd -x 2 */
    struct fart_phy_config cfg = { .sample_rate = RX_RATE, .profile = 8,
                                   .rx_cb = t.peer >= 0 ? decoded_ack : decoded,
                                   .rx_user = &t };
    fart_phy_t *phy = fart_phy_create(&cfg);
    fart_cf32_t *signal = calloc(blocks * RX_BLOCK, sizeof(*signal));
    int rc = 1;
    if (!phy || !signal || prepare(&t, phy, signal)) {
        fprintf(stderr, "cannot prepare profile 8 schedule\n");
        goto done;
    }

    fd_log_set_name("rx-load");
    printf("load source=%s profile=8 rate=%u block=%u target_db=%u "
           "short_samples=%u long_samples=%u\n", argv[1], RX_RATE, RX_BLOCK,
           TARGET_DB, t.frames[0].end - t.frames[0].start,
           t.frames[1].end - t.frames[1].start);
    if (t.peer >= 0) {
        size_t samples = phy->ops->airtime(phy, FART_ACK_LEN);
        t.ack_blocks = (samples + RX_BLOCK - 1) / RX_BLOCK;
        if (t.timed && (samples != ACK_SAMPLES || t.ack_blocks * RX_BLOCK != ACK_PADDED)) {
            fputs("unsupported ACK shape for capture\n", stderr);
            goto done;
        }
        printf("load ack bytes=%u samples=%zu blocks=%u\n",
               FART_ACK_LEN, samples, t.ack_blocks);
    }
    fflush(stdout);
    fart_radio_t *radio = NULL;
    if (t.live) {
        radio = open_rx(argv[1], argc == 3 ? argv[2] : "");
        if (!radio) {
            perror("open RX (check build options, serial and USB)");
            goto done;
        }
    }
    int result = run(&t, phy, signal, blocks, radio);
    fart_radio_close(radio);
    if (!result && t.peer >= 0)
        result = replay(phy, signal, blocks);
    struct fart_phy_stats s;
    fart_phy_get_stats(phy, &s);
    report(&t);
    if (!result && t.background > 0) {
        double bg = t.background / (blocks * RX_BLOCK - FIRST);
        printf("load power calibration_dbfs=%.2f background_dbfs=%.2f "
               "burst_to_background_db=%.2f\n",
               10 * log10(t.calibration / (FIRST - WARMUP)),
               10 * log10(bg), 10 * log10(t.gain * t.gain / bg));
    }
    printf("load summary blocks=%u over_1024us=%u expected=%u matched=%u "
           "invalid=%u crc_ok=%" PRIu64 " crc_fail=%" PRIu64
           " header_errors=%" PRIu64 " gaps=%" PRIu64 "\n",
           t.blocks, t.slow_blocks, t.count, t.matched, t.invalid,
           s.crc_ok, s.crc_fail, s.header_errors, s.gaps);
    if (!result && t.background > 0 && t.blocks == blocks && t.matched == t.count &&
        !t.invalid && s.crc_ok == t.count && !s.crc_fail && !s.gaps &&
        (!t.timed || t.compared == t.count)) {
        if (t.timed && t.live)
            schedules(&t);
        puts(t.peer >= 0 ? "PASS profile 8 virtual ACKs and CRCs" :
                           "PASS profile 8 payloads and CRCs");
        rc = 0;
    }
done:
    if (phy)
        phy->ops->destroy(phy);
    free(signal);
    return rc;
}
