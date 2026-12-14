/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linked only into fart-ack-station. The virtual backend normally ignores
 * this call. Its regular block replies still take their original path. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ack_capture.h"
#include "fart/radio.h"

int __wrap_fart_radio_send_burst(fart_radio_t *radio, fart_sample_t start,
                                 const fart_cf32_t *iq, size_t n,
                                 bool first, bool last)
{
    struct ack_capture copy = { .start = start };
    struct timespec ts;

    /* station.c treats a negative return as zero delay. Exit on loss so
     * a missing, split or unexpected waveform cannot pass silently. */
    if (!radio || !iq || !first || !last || n != ACK_SAMPLES ||
        !ack_socket(STDIN_FILENO) || !ack_socket(fart_radio_fd(radio))) {
        fputs("expected a complete profile 8 ACK and two local sockets\n", stderr);
        exit(EXIT_FAILURE);
    }
    memcpy(copy.iq, iq, n * sizeof(*iq));
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
        perror("ACK clock");
        exit(EXIT_FAILURE);
    }
    copy.submitted_us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    if (send(STDIN_FILENO, &copy, sizeof(copy), MSG_DONTWAIT | MSG_NOSIGNAL)
        != sizeof(copy)) {
        perror("ACK capture");
        exit(EXIT_FAILURE);
    }
    return 0;
}
