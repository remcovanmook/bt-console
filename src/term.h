/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Terminal size over the byte stream, with escape sequences terminals already use:
 *   server -> terminal  CSI 18 t          report your size        -> CSI 8 ; rows ; cols t
 *                       CSI 6 n (at 999,999)  cursor position     -> CSI row ; col R
 *                       CSI ? 2048 h/l    in-band resize reports  -> CSI 48 ; rows ; cols ; ypx ; xpx t
 * The btconsole clients answer the first and handle the last themselves, so live resizing works
 * whatever the terminal supports. See docs/DESIGN.md.
 */
#ifndef BTCONSOLE_TERM_H
#define BTCONSOLE_TERM_H

#include <stddef.h>
#include <stdint.h>

#define CSI_MAX_PARAMS	8

struct csi {
	char priv;		/* '?', '<', '=', '>' right after "ESC [", else 0 */
	int inter;		/* intermediate bytes present (none of ours have them) */
	int nparam;
	int param[CSI_MAX_PARAMS];
	char final;
};

/* 1: swallow the sequence, 0: pass it on. */
typedef int (*csi_fn)(void *ud, const struct csi *c);

struct csi_scan {
	int hold;		/* 1: keep an unfinished sequence back (so it can be swallowed);
				   0: pass every byte on at once and only watch */
	uint8_t buf[40];
	size_t len;
};

/* Size for OUT: n + CSI_SCAN_SLACK. Returns the bytes to pass on. */
#define CSI_SCAN_SLACK	48
size_t csi_feed(struct csi_scan *st, const uint8_t *in, size_t n, uint8_t *out, csi_fn fn, void *ud);
/* An unfinished sequence held back (e.g. a lone ESC from the Escape key): pass it on now. */
size_t csi_flush(struct csi_scan *st, uint8_t *out);

int csi_has_param(const struct csi *c, int value);

/*
 * The clients' "~." escape works at the start of a line. Escape sequences in what is typed don't
 * count as typing: the terminal's own answers (the cursor position report to the server's size
 * query arrives as input), arrow and function keys. And the "~" ending one (Delete: ESC [ 3 ~)
 * isn't a tilde typed.
 */
struct esc_track {
	int state;	/* 0: none, 1: after ESC, 2: in CSI, 3: after ESC O */
};

/* 1 if c is part of an escape sequence. */
int esc_track(struct esc_track *t, uint8_t c);

/*
 * Keys the far end hasn't answered yet. Typing after a pause can take a second or more to get
 * through while the Bluetooth link wakes up: the clients change the cursor's shape (DECSCUSR) when
 * nothing at all has come back PENDING_MS after a key, and put back the far end's own shape with the
 * first byte that does. Ours goes in only between the far end's characters and sequences.
 */
#define PENDING_MS 300

struct out_track {
	int state;	/* 0: text, 1: after ESC, 2: CSI, 3: a string (OSC, DCS, ...), 4: ESC in one */
	int utf8;	/* continuation bytes still to come */
};

/* Follow N bytes of what goes to the terminal. */
void out_track(struct out_track *t, const uint8_t *p, size_t n);
/* 1 between characters and sequences */
int out_between(const struct out_track *t);
/* C is DECSCUSR (CSI Ps SP q): the shape it sets; else -1 */
int csi_cursor_shape(const struct csi *c);
/* The shape for keys pending, where the far end set FAR (0: the terminal's own): a blinking block, or a
 * blinking underline where FAR is a block. */
int pending_shape(int far);
/* The sequence for SHAPE into BUF (8 bytes): its length. Safe in a signal handler. */
size_t cursor_shape_seq(char *buf, int shape);

#endif
