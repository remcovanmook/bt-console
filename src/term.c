// SPDX-License-Identifier: GPL-2.0-or-later
/* A small scanner for CSI sequences (ESC [ params intermediates final) in a byte stream. */
#include <string.h>

#include "term.h"

#define ESC 0x1b

static void parse(const uint8_t *s, size_t len, char final, struct csi *c)
{
	size_t i = 2;	/* after "ESC [" */
	int cur = -1;

	memset(c, 0, sizeof(*c));
	c->final = final;
	if (i < len && s[i] >= 0x3c && s[i] <= 0x3f)
		c->priv = s[i++];
	for (; i < len; i++) {
		if (s[i] >= '0' && s[i] <= '9') {
			cur = (cur < 0 ? 0 : cur) * 10 + (s[i] - '0');
			if (cur > 99999)
				cur = 99999;
		} else if (s[i] == ';' || s[i] == ':') {
			if (c->nparam < CSI_MAX_PARAMS)
				c->param[c->nparam++] = cur < 0 ? 0 : cur;
			cur = -1;
		} else if (s[i] >= 0x20 && s[i] <= 0x2f) {
			c->inter = 1;
		}
	}
	if (cur >= 0 && c->nparam < CSI_MAX_PARAMS)
		c->param[c->nparam++] = cur;
}

static size_t emit(struct csi_scan *st, uint8_t *out)
{
	size_t n = st->hold ? st->len : 0;

	if (n)
		memcpy(out, st->buf, n);
	st->len = 0;
	return n;
}

size_t csi_feed(struct csi_scan *st, const uint8_t *in, size_t n, uint8_t *out, csi_fn fn, void *ud)
{
	size_t o = 0, i;

	for (i = 0; i < n; i++) {
		uint8_t b = in[i];

		if (!st->hold)
			out[o++] = b;
		if (st->len == 0) {
			if (b == ESC)
				st->buf[st->len++] = b;
			else if (st->hold)
				out[o++] = b;
			continue;
		}
		if (st->len == 1) {
			if (b == '[') {
				st->buf[st->len++] = b;
				continue;
			}
			o += emit(st, out + o);
			i--;			/* look at this byte again, outside a sequence */
			if (!st->hold)
				o--;		/* ... without passing it on twice */
			continue;
		}
		if (b >= 0x20 && b <= 0x3f) {	/* parameter or intermediate byte */
			if (st->len == sizeof(st->buf)) {
				o += emit(st, out + o);
				if (st->hold)
					out[o++] = b;
			} else {
				st->buf[st->len++] = b;
			}
			continue;
		}
		if (b >= 0x40 && b <= 0x7e) {	/* final byte: a complete sequence */
			struct csi c;
			int swallow;

			parse(st->buf, st->len, (char)b, &c);
			swallow = fn ? fn(ud, &c) : 0;
			if (!st->hold || swallow) {
				st->len = 0;
				continue;
			}
			o += emit(st, out + o);
			out[o++] = b;
			continue;
		}
		/* anything else (a control character, ESC): not a sequence after all */
		o += emit(st, out + o);
		i--;
		if (!st->hold)
			o--;
	}
	return o;
}

size_t csi_flush(struct csi_scan *st, uint8_t *out)
{
	return emit(st, out);
}

int esc_track(struct esc_track *t, uint8_t c)
{
	switch (t->state) {
	case 0:
		if (c != ESC)
			return 0;
		t->state = 1;
		return 1;
	case 1:
		t->state = c == '[' ? 2 : c == 'O' ? 3 : c == ESC ? 1 : 0;
		return 1;
	case 2:
		if (c < 0x20 || c > 0x7e) {	/* not a sequence after all */
			t->state = c == ESC;
			return c == ESC;
		}
		if (c >= 0x40)
			t->state = 0;
		return 1;
	default:
		t->state = 0;
		return 1;
	}
}

int csi_has_param(const struct csi *c, int value)
{
	int i;

	for (i = 0; i < c->nparam; i++)
		if (c->param[i] == value)
			return 1;
	return 0;
}

void out_track(struct out_track *t, const uint8_t *p, size_t n)
{
	for (; n; p++, n--) {
		uint8_t c = *p;

		switch (t->state) {
		case 0:
			if (c == ESC)
				t->state = 1, t->utf8 = 0;
			else if (t->utf8 && (c & 0xc0) == 0x80)
				t->utf8--;
			else
				t->utf8 = c >= 0xf0 && c <= 0xf4 ? 3 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xc2 && c <= 0xdf;
			break;
		case 1:
			t->state = c == '[' ? 2 : c == ']' || c == 'P' || c == '_' || c == '^' || c == 'X' ? 3 :
				   c >= 0x20 && c <= 0x2f ? 1 : 0;
			break;
		case 2:
			if (c == ESC)
				t->state = 1;
			else if (c >= 0x40 && c <= 0x7e)
				t->state = 0;
			break;
		case 3:		/* to BEL or ST */
			if (c == 7)
				t->state = 0;
			else if (c == ESC)
				t->state = 4;
			break;
		default:
			t->state = c == '\\' ? 0 : 3;
		}
	}
}

int out_between(const struct out_track *t)
{
	return !t->state && !t->utf8;
}

int csi_cursor_shape(const struct csi *c)
{
	if (c->priv || !c->inter || c->final != 'q')
		return -1;
	return c->nparam && c->param[0] <= 6 ? c->param[0] : 0;
}

int pending_shape(int far)
{
	return far == 1 || far == 2 ? 3 : 1;
}

size_t cursor_shape_seq(char *buf, int shape)
{
	memcpy(buf, "\033[0 q", 5);
	buf[2] = (char)('0' + (shape >= 0 && shape <= 6 ? shape : 0));
	return 5;
}
