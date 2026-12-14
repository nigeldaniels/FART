/* SPDX-License-Identifier: GPL-3.0-or-later */
/* One outstanding ACK, from submission until the padded waveform ends.
 * All times are in microseconds on the same simulated clock. */
#ifndef ACK_QUEUE_H
#define ACK_QUEUE_H

#include <stdint.h>

struct ack_queue {
    int64_t free_us;
    unsigned accepted, overlap, late, busy;
};

static inline void ack_submit(struct ack_queue *q, int64_t ready, int64_t start,
                              int64_t duration, int64_t next_data, int64_t lead)
{
    /* Classify an impossible slot first, even if the host is also late.
     * A rejected request never displaces an earlier reservation. */
    if (start + duration > next_data)
        q->overlap++;
    else if (ready + lead > start)
        q->late++;
    else if (ready < q->free_us)
        q->busy++;
    else {
        q->accepted++;
        q->free_us = start + duration;
    }
}

#endif
