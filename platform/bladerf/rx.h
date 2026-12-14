/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_BLADERF_RX_H
#define FART_BLADERF_RX_H

#include "fart/radio.h"

fart_radio_t *brf_rx_open(const char *serial, uint64_t hz);

#endif
