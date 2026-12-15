// SPDX-License-Identifier: GPL-2.0-or-later
/* serve --kmsg: reading /dev/kmsg for a session (kmsg.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "kmsg.h"

int kmsg_level = -1;

int kmsg_parse_level(const char *s)
{
	static const char *const names[][2] = {
		{ "emerg", "emergency" }, { "alert", NULL }, { "crit", "critical" }, { "err", "error" },
		{ "warn", "warning" }, { "notice", NULL }, { "info", NULL }, { "debug", NULL },
	};
	int i;

	if (s[0] >= '0' && s[0] <= '7' && !s[1])
		return s[0] - '0';
	for (i = 0; i < 8; i++)
		if (!strcasecmp(s, names[i][0]) || (names[i][1] && !strcasecmp(s, names[i][1])))
			return i;
	return -1;
}

const char *kmsg_level_name(int level)
{
	static const char *const names[] = { "emerg", "alert", "crit", "err", "warn", "notice", "info", "debug" };

	return level >= 0 && level < 8 ? names[level] : "?";
}

ssize_t kmsg_format(const char *rec, size_t len, int maxlevel, unsigned long long *seq, char *out,
		    size_t outlen)
{
	const char *p = rec, *end = rec + len, *text, *eol;
	unsigned long long ts;
	unsigned long prio;
	char *e;
	int n;

	/* "prio,seq,ts_usec,flags;" */
	prio = strtoul(p, &e, 10);
	if (e == p || e >= end || *e != ',')
		return -1;
	p = e + 1;
	*seq = strtoull(p, &e, 10);
	if (e == p || e >= end || *e != ',')
		return -1;
	p = e + 1;
	ts = strtoull(p, &e, 10);
	if (e == p || e >= end || *e != ',')
		return -1;
	text = memchr(e, ';', end - e);
	if (!text)
		return -1;
	text++;
	if ((int)(prio & 7) > maxlevel)
		return 0;
	/* The text ends at the newline; the " KEY=VAL" lines after it are left out. */
	eol = memchr(text, '\n', end - text);
	if (!eol)
		eol = end;
	if (outlen < 32)
		return -1;
	n = snprintf(out, outlen, "[%5llu.%06llu] ", ts / 1000000, ts % 1000000);
	if ((size_t)(eol - text) > outlen - n - 2)
		eol = text + (outlen - n - 2);		/* too long long for OUT: cut */
	memcpy(out + n, text, eol - text);
	n += eol - text;
	out[n++] = '\r';
	out[n++] = '\n';
	return n;
}

int kmsg_open(struct kmsg *k, int level, int replay)
{
	memset(k, 0, sizeof(*k));
	k->level = level;
	k->fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (k->fd < 0)
		return -1;
	if (!replay) {
		lseek(k->fd, 0, SEEK_END);
		k->live = 1;
	}
	return 0;
}

void kmsg_rewind(struct kmsg *k)
{
	if (k->fd < 0 || lseek(k->fd, 0, SEEK_SET) < 0)
		return;
	k->live = 0;
	k->have_seq = 0;
	k->lost = 0;
	k->lost_unknown = 0;
}

#define NOTICE_MAX	48

static void compact(struct kmsg *k)
{
	if (k->off == k->len) {
		k->off = k->len = 0;
	} else if (k->off && !kmsg_mid_line(k)) {
		memmove(k->q, k->q + k->off, k->len - k->off);
		k->len -= k->off;
		k->off = 0;
	}
}

static void queue_line(struct kmsg *k, const char *line, size_t n)
{
	char notice[NOTICE_MAX];
	int nn = 0;

	if (k->lost)
		nn = snprintf(notice, sizeof(notice), "[kmsg: %lu lost]\r\n", k->lost);
	else if (k->lost_unknown)
		nn = snprintf(notice, sizeof(notice), "[kmsg: some lost]\r\n");
	compact(k);
	if (k->len + nn + n > sizeof(k->q)) {
		k->lost++;		/* the link is behind: this one goes */
		return;
	}
	memcpy(k->q + k->len, notice, nn);
	k->len += nn;
	memcpy(k->q + k->len, line, n);
	k->len += n;
	k->lost = 0;
	k->lost_unknown = 0;
}

void kmsg_record(struct kmsg *k, const char *rec, ssize_t n, int err)
{
	char line[KMSG_LINE_MAX];
	unsigned long long seq;
	ssize_t len;

	if (n < 0) {
		/*
		 * EPIPE: records we hadn't read were overwritten. The next record's sequence number
		 * says how many; if we never had one, we can only say that some were.
		 */
		if (err == EPIPE && !k->have_seq)
			k->lost_unknown = 1;
		return;
	}
	len = kmsg_format(rec, n, k->level, &seq, line, sizeof(line));
	if (len < 0)
		return;
	if (k->have_seq && seq > k->next_seq)
		k->lost += seq - k->next_seq;
	k->have_seq = 1;
	k->next_seq = seq + 1;
	if (len > 0)
		queue_line(k, line, len);
}

int kmsg_want_read(const struct kmsg *k)
{
	if (k->fd < 0)
		return 0;
	if (k->live)
		return 1;
	/* replaying: no faster than the link takes it (the kernel keeps the records meanwhile) */
	return sizeof(k->q) - kmsg_pending(k) >= KMSG_LINE_MAX + NOTICE_MAX;
}

int kmsg_read(struct kmsg *k)
{
	char rec[8192];		/* one record a read; a smaller buffer gets EINVAL */
	int i;

	for (i = 0; i < 64 && kmsg_want_read(k); i++) {
		ssize_t n = read(k->fd, rec, sizeof(rec));

		if (n == 0)
			return 0;
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN) {
			k->live = 1;	/* caught up */
			return 0;
		}
		if (n < 0 && errno != EPIPE) {
			close(k->fd);
			k->fd = -1;
			return -1;
		}
		kmsg_record(k, rec, n, n < 0 ? errno : 0);
	}
	return 0;
}

int kmsg_mid_line(const struct kmsg *k)
{
	return k->off && k->off < k->len && k->q[k->off - 1] != '\n';
}

void kmsg_sent(struct kmsg *k, size_t n)
{
	k->off += n;
	if (k->off >= k->len)
		k->off = k->len = 0;
}
