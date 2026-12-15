// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Telnet (RFC 854) with the Com Port Control Option (RFC 2217), as much as a serial adapter
 * needs. The Airconsole speaks it over BLE as it does over TCP: 0xff is doubled, and the serial
 * line's settings travel as option 44 subnegotiations. We ask for binary both ways, so nothing
 * else in the stream is altered.
 */
#include <string.h>

#include "telnet.h"

#define IAC	255
#define DONT	254
#define DO	253
#define WONT	252
#define WILL	251
#define SB	250
#define SE	240

#define OPT_BINARY	0
#define OPT_SGA		3	/* suppress go-ahead */
#define OPT_COMPORT	44

enum { S_DATA, S_IAC, S_OPT, S_SB, S_SB_IAC };

static size_t put(uint8_t *out, size_t o, uint8_t a, uint8_t b, uint8_t c)
{
	out[o] = a;
	out[o + 1] = b;
	out[o + 2] = c;
	return o + 3;
}

/* IAC SB COM-PORT-OPTION what value... IAC SE; a 0xff in the value is doubled. */
static size_t comport(uint8_t *out, size_t o, uint8_t what, const uint8_t *v, size_t n)
{
	size_t i;

	o = put(out, o, IAC, SB, OPT_COMPORT);
	out[o++] = what;
	for (i = 0; i < n; i++) {
		if (v[i] == IAC)
			out[o++] = IAC;
		out[o++] = v[i];
	}
	out[o++] = IAC;
	out[o++] = SE;
	return o;
}

size_t telnet_start(struct telnet *t, long long baud, uint8_t *out)
{
	size_t o = 0;

	o = put(out, o, IAC, WILL, OPT_BINARY);
	o = put(out, o, IAC, DO, OPT_BINARY);
	o = put(out, o, IAC, WILL, OPT_SGA);
	o = put(out, o, IAC, DO, OPT_SGA);
	o = put(out, o, IAC, WILL, OPT_COMPORT);
	t->us[OPT_BINARY] = t->them[OPT_BINARY] = t->us[OPT_SGA] = t->them[OPT_SGA] = t->us[OPT_COMPORT] = 1;
	if (baud > 0) {
		uint8_t b[4] = { baud >> 24, baud >> 16, baud >> 8, baud }, one;

		o = comport(out, o, 1, b, 4);		/* SET-BAUDRATE */
		one = 8;
		o = comport(out, o, 2, &one, 1);	/* SET-DATASIZE: 8 */
		one = 1;
		o = comport(out, o, 3, &one, 1);	/* SET-PARITY: none */
		o = comport(out, o, 4, &one, 1);	/* SET-STOPSIZE: 1 */
	}
	return o;
}

size_t telnet_encode(struct telnet *t, const uint8_t *in, size_t n, uint8_t *out)
{
	size_t i, o = 0;

	for (i = 0; i < n; i++) {
		out[o++] = in[i];
		if (in[i] == IAC)
			out[o++] = IAC;
		else if (in[i] == '\r' && t->us[OPT_BINARY] != 2)
			out[o++] = 0;	/* not binary (yet): a bare CR is sent as CR NUL */
	}
	return o;
}

static int wanted(uint8_t opt)
{
	return opt == OPT_BINARY || opt == OPT_SGA || opt == OPT_COMPORT;
}

size_t telnet_decode(struct telnet *t, uint8_t *buf, size_t n, uint8_t *reply, size_t *nreply)
{
	size_t i, o = 0, r = 0;

	for (i = 0; i < n; i++) {
		uint8_t c = buf[i];

		switch (t->state) {
		case S_DATA:
			if (c == IAC)
				t->state = S_IAC;
			else
				buf[o++] = c;
			break;
		case S_IAC:
			if (c == IAC) {
				buf[o++] = c;
				t->state = S_DATA;
			} else if (c >= WILL) {
				t->cmd = c;
				t->state = S_OPT;
			} else {
				t->state = c == SB ? S_SB : S_DATA;
			}
			break;
		case S_OPT:
			/* An answer to what we asked settles it; a request of theirs gets one answer. */
			if (t->cmd == DO || t->cmd == DONT) {
				if (t->us[c] == 1)
					t->us[c] = t->cmd == DO ? 2 : 0;
				else if (t->cmd == DO && t->us[c] != 2) {
					r = put(reply, r, IAC, wanted(c) ? WILL : WONT, c);
					t->us[c] = wanted(c) ? 2 : 0;
				} else if (t->cmd == DONT && t->us[c]) {
					r = put(reply, r, IAC, WONT, c);
					t->us[c] = 0;
				}
			} else {
				if (t->them[c] == 1)
					t->them[c] = t->cmd == WILL ? 2 : 0;
				else if (t->cmd == WILL && t->them[c] != 2) {
					r = put(reply, r, IAC, wanted(c) ? DO : DONT, c);
					t->them[c] = wanted(c) ? 2 : 0;
				} else if (t->cmd == WONT && t->them[c]) {
					r = put(reply, r, IAC, DONT, c);
					t->them[c] = 0;
				}
			}
			t->state = S_DATA;
			break;
		case S_SB:		/* a subnegotiation (the adapter's line state): skipped */
			if (c == IAC)
				t->state = S_SB_IAC;
			break;
		case S_SB_IAC:
			t->state = c == SE ? S_DATA : S_SB;
			break;
		}
	}
	*nreply = r;
	return o;
}
