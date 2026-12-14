/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Synthetic boundary cases independent of the host clock and SDRs. */
#include <stdio.h>

#include "ack_queue.h"

#define CHECK(expr) do { if (!(expr)) { puts(#expr); return 1; } } while (0)

int main(void)
{
    struct ack_queue q = {0};

    /* Exact lead and exact finish at the next DATA boundary both fit. */
    ack_submit(&q, 8624, 9624, 3072, 12696, 1000);
    CHECK(q.accepted == 1 && q.free_us == 12696);
    ack_submit(&q, 12695, 16000, 3072, 20000, 1000);
    CHECK(q.busy == 1 && q.free_us == 12696);
    ack_submit(&q, 12696, 16000, 3072, 20000, 1000);
    CHECK(q.accepted == 2 && q.free_us == 19072);

    /* One microsecond late, one sample too long, then both. */
    ack_submit(&q, 23001, 24000, 3072, 27072, 1000);
    ack_submit(&q, 23000, 24004, 3072, 27072, 1000);
    ack_submit(&q, 24004, 24004, 3072, 27072, 1000);
    CHECK(q.late == 1 && q.overlap == 2 && q.busy == 1);
    CHECK(q.accepted == 2 && q.free_us == 19072);
    return 0;
}
