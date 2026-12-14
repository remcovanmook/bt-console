// SPDX-License-Identifier: GPL-2.0-or-later
/* The clients' pending-keys cursor (src/term.c): where the output stream is, and DECSCUSR. Run by make check. */
#include <stdio.h>
#include <string.h>

#include "term.h"

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Between characters and sequences after S? */
static int between(const char *s)
{
	struct out_track t = { 0 };

	out_track(&t, (const uint8_t *)s, strlen(s));
	return out_between(&t);
}

/* The shape C sets, through the CSI scanner. */
static int shape;
static int got(void *ud, const struct csi *c)
{
	(void)ud;
	shape = csi_cursor_shape(c);
	return 0;
}

static int scan(const char *s)
{
	struct csi_scan st = { .hold = 1 };
	uint8_t out[64];

	shape = -2;
	csi_feed(&st, (const uint8_t *)s, strlen(s), out, got, NULL);
	return shape;
}

int main(void)
{
	char seq[8];
	size_t n;

	CHECK(between("plain text\r\n"), "text");
	CHECK(between("caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80"), "whole UTF-8");
	CHECK(!between("caf\xc3"), "cut after a lead byte");
	CHECK(!between("\xe2\x82"), "cut in a 3-byte character");
	CHECK(between("\xc3\xa9" "a"), "ASCII after a character");
	CHECK(between("\x80" "a"), "a stray continuation byte");
	CHECK(!between("\033"), "a lone ESC");
	CHECK(!between("\033[1;3"), "cut in a CSI");
	CHECK(between("\033[1;31mred\033[0m"), "SGR");
	CHECK(between("\033]0;title\007"), "OSC to BEL");
	CHECK(between("\033]0;title\033\\"), "OSC to ST");
	CHECK(!between("\033]0;tit"), "cut in an OSC");
	CHECK(!between("\033]0;title\033"), "cut before ST");
	CHECK(!between("\033P1$r"), "cut in a DCS");
	CHECK(between("\033(B"), "ESC ( B");
	CHECK(between("\0337\0338"), "ESC 7, ESC 8");

	CHECK(scan("\033[5 q") == 5, "bar: %d", shape);
	CHECK(scan("\033[ q") == 0, "default: %d", shape);
	CHECK(scan("\033[0 q") == 0, "0: %d", shape);
	CHECK(scan("\033[9 q") == 0, "out of range: %d", shape);
	CHECK(scan("\033[?25h") == -1, "not DECSCUSR: %d", shape);
	CHECK(scan("\033[5q") == -1, "no SP: %d", shape);

	CHECK(pending_shape(0) == 1 && pending_shape(5) == 1 && pending_shape(4) == 1, "block");
	CHECK(pending_shape(1) == 3 && pending_shape(2) == 3, "underline where the far end has a block");
	n = cursor_shape_seq(seq, 3);
	CHECK(n == 5 && !memcmp(seq, "\033[3 q", 5), "sequence");
	n = cursor_shape_seq(seq, 42);
	CHECK(n == 5 && !memcmp(seq, "\033[0 q", 5), "clamped");

	printf("term-test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
