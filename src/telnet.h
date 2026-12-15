/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Telnet with RFC 2217, for the BLE adapters that speak it (telnet.c). */
#ifndef BTCONSOLE_TELNET_H
#define BTCONSOLE_TELNET_H

#include <stddef.h>
#include <stdint.h>

struct telnet {
	int state;
	uint8_t cmd;
	uint8_t us[256], them[256];	/* per option: 1 we said WILL / DO, 2 it's agreed */
};

/* What to send first: our options and, with BAUD > 0, the line settings (8N1). Into OUT (64 bytes). */
size_t telnet_start(struct telnet *t, long long baud, uint8_t *out);
/* Bytes to send -> OUT, which holds 2 * N. */
size_t telnet_encode(struct telnet *t, const uint8_t *in, size_t n, uint8_t *out);
/* Bytes received, decoded in place; answers to the far end's negotiation go to REPLY (3 * N). */
size_t telnet_decode(struct telnet *t, uint8_t *buf, size_t n, uint8_t *reply, size_t *nreply);

#endif
