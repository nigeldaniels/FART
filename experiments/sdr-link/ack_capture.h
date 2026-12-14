/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Private same-host record between the two test executables. */
#ifndef ACK_CAPTURE_H
#define ACK_CAPTURE_H

#include <stdbool.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fart/iq.h"

enum { ACK_SAMPLES = 646, ACK_PADDED = 768 };

struct ack_capture {
    fart_sample_t start;
    int64_t submitted_us;
    fart_cf32_t iq[ACK_PADDED];
};

/* qualify_ack.py gives each child one end of a dedicated socketpair on
 * stdin. Keep this traffic out of the normal virtual channel protocol. */
static inline bool ack_socket(int fd)
{
    int domain, type;
    socklen_t n = sizeof(int);
    return !getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &n) && domain == AF_UNIX &&
           !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &n) && type == SOCK_SEQPACKET;
}

#endif
