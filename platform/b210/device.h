/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_B210_DEVICE_H
#define FART_B210_DEVICE_H

#include "../rx_queue.h"
#include <uhd.h>

enum { B210_RATE = RX_RATE, B210_MASTER = 32000000, B210_BLOCK = RX_BLOCK };

bool b210_serial_valid(const char *serial);
/* Share the selected board and RX adapter with the timed transmitter. */
void *b210_input(const char *serial, double hz, const struct rx_source **source,
                 uhd_usrp_handle *handle);
fart_radio_t *b210_rx_open(const char *serial, double hz);

#endif
