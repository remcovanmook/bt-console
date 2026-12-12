/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * serve --kmsg: the kernel log on the console stream, as on a serial console with console=ttyS0.
 * Each session reads /dev/kmsg itself (each open has its own read position) and queues whole
 * lines; session.c sends them between the session's own output, and drops kmsg lines (counting
 * them) rather than holding up the session when the link falls behind.
 */
#ifndef BTCONSOLE_KMSG_H
#define BTCONSOLE_KMSG_H

#include <stddef.h>
#include <sys/types.h>

/*
 * A client that sends this before anything else (before its wake-up CR) gets the kernel log the
 * server has buffered first, then the new messages; without it, only new ones. Taken out of the
 * stream by every server that knows it; honoured only with serve --kmsg.
 */
#define KMSG_REPLAY_MARKER	"\033]btconsole;kmsg-replay\007"

/* serve --kmsg[=LEVEL]: -1 off, else show records of this level or more urgent (0 emerg .. 7 debug) */
extern int kmsg_level;
#define KMSG_DEFAULT_LEVEL	6	/* info: all but debug, as the kernel's default console_loglevel */

/* "warn", "err", "4", ... -> 0..7; -1: not a level. */
int kmsg_parse_level(const char *s);
/* 0..7 -> "emerg" .. "debug" */
const char *kmsg_level_name(int level);

/*
 * One record as read(2) gives it ("prio,seq,ts_usec,flags;text\n KEY=VAL\n...") -> "[%5lu.%06lu]
 * text\r\n" in OUT. Returns the length of that, 0 if the level filter drops it, -1 if it isn't a
 * record. *SEQ gets its sequence number (also when filtered).
 */
ssize_t kmsg_format(const char *rec, size_t len, int maxlevel, unsigned long long *seq, char *out,
		    size_t outlen);

#define KMSG_QUEUE	8192
#define KMSG_LINE_MAX	1200	/* a formatted line: the kernel's text is at most ~1 KB */

struct kmsg {
	int fd;
	int level;
	int live;		/* caught up (read gave EAGAIN once): from now on, drop when full */
	int have_seq;
	unsigned long long next_seq;
	unsigned long lost;	/* not shown: overwritten in the kernel (EPIPE) or dropped here */
	int lost_unknown;	/* EPIPE before we knew where we were */
	char q[KMSG_QUEUE];	/* whole lines, "\r\n"-terminated; q[off..len) not sent yet */
	size_t len, off;
};

/* Open /dev/kmsg, nonblocking: from the end, or with REPLAY from the oldest record kept. */
int kmsg_open(struct kmsg *k, int level, int replay);
/* Start again from the oldest record kept (a replay asked for late). */
void kmsg_rewind(struct kmsg *k);
/* Read what's there into the queue. 0, or -1 if the fd is no use (closed then). */
int kmsg_read(struct kmsg *k);
/* One read(2) result: N bytes of REC, or N < 0 with ERR as errno. Used by kmsg_read; for tests. */
void kmsg_record(struct kmsg *k, const char *rec, ssize_t n, int err);
/* Wants reading: open, and (once caught up) always; before that, while the queue has room. */
int kmsg_want_read(const struct kmsg *k);
/* Something queued that hasn't been sent. */
static inline size_t kmsg_pending(const struct kmsg *k) { return k->len - k->off; }
/* In the middle of a line: some of it was sent. */
int kmsg_mid_line(const struct kmsg *k);
/* N bytes from the front were sent. */
void kmsg_sent(struct kmsg *k, size_t n);

#endif
