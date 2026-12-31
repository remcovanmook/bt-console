// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * An LE scan for the client where no bluetoothd runs (blescan.c asks bluetoothd where one does).
 *
 * btconsole serve is asked first, over its control socket: it knows which adapter is the box's,
 * and the members of its --control-group need no root for it. If it isn't running, or can't, the
 * client joins the adapter itself through btshare, next to whatever else shares it. That needs
 * root, or btshare's helper.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <btshare.h>

#include "daemon.h"
#include "nearby.h"
#include "util.h"

#define GRACE_MS	3000	/* for the daemon's last line, after the scan's time */

/* ---- through btconsole serve ---- */

/* 0: scanned; -1 with WHY: not, or not to its end. */
static int by_daemon(const char *adapter, int seconds, nearby_fn found, void *ud, char from[18], char *why, size_t wlen)
{
	char req[64], buf[1024];
	size_t n = 0;
	int fd, started = 0;
	long long end;

	snprintf(req, sizeof(req), "scan %d%s%.17s\n", seconds, adapter ? " " : "", adapter ? adapter : "");
	fd = control_request(NULL, req, why, wlen);
	if (fd < 0)
		return -1;
	snprintf(why, wlen, "btconsole serve ended the scan");
	end = now_ms() + seconds * 1000LL + GRACE_MS;
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		long long left = end - now_ms();
		char *line = buf, *nl;
		ssize_t r;

		if (left <= 0)
			break;
		if (poll(&p, 1, (int)left) <= 0)
			continue;
		r = read(fd, buf + n, sizeof(buf) - 1 - n);
		if (r <= 0)
			break;
		n += (size_t)r;
		buf[n] = 0;
		for (; (nl = strchr(line, '\n')); line = nl + 1) {
			uint8_t data[NEARBY_DATA];
			char address[18];
			int random, rssi;
			size_t len;

			*nl = 0;
			if (!strncmp(line, "error ", 6)) {
				snprintf(why, wlen, "btconsole serve: %s", line + 6);
				goto failed;
			}
			if (!strcmp(line, "done")) {
				close(fd);
				return 0;
			}
			if (!started) {	/* "scanning ADDRESS" */
				started = 1;
				if (!strncmp(line, "scanning ", 9))
					snprintf(from, 18, "%.17s", line + 9);
				continue;
			}
			if (nearby_line(line, address, &random, &rssi, data, &len) == 0 &&
			    found(ud, address, random, rssi, data, len)) {
				close(fd);	/* which ends the scan there */
				return 0;
			}
		}
		n -= (size_t)(line - buf);
		if (n >= sizeof(buf) - 1)
			break;		/* no line of the daemon's is that long */
		memmove(buf, line, n + 1);
	}
failed:
	close(fd);
	errno = EPROTO;		/* it is there: not ENOENT */
	return -1;
}

/* ---- through btshare ---- */

struct direct {
	nearby_fn found;
	void *ud;
	int stop, gone;
};

static void on_found(struct bts_item *item, const struct bts_found *f, void *user)
{
	struct direct *d = user;

	if (!d->stop)
		d->stop = d->found(d->ud, f->address, f->random, f->rssi, f->data, f->data_len);
}

static void on_state(struct bts_item *item, enum bts_item_state state, void *user)
{
	struct direct *d = user;

	d->gone |= state == BTS_ITEM_DOWN;
}

/* 0, or -1 with errno and bts_why(); ENETDOWN: the adapter went away. */
static int by_btshare(const char *adapter, int seconds, nearby_fn found, void *ud, char from[18])
{
	struct direct d = { .found = found, .ud = ud };
	struct bts_spec spec = { .kind = BTS_SCAN, .scan = { .active = 1, .found = on_found }, .notice = on_state, .user = &d };
	char name[32];
	struct bts_config c = { .name = name, .adapter = adapter };
	long long end, left;
	struct bts_item *it;
	struct bts *b;
	int r = 0, e;

	snprintf(name, sizeof(name), "btconsole-scan-%d", (int)getpid());
	b = bts_join(&c);
	if (!b)
		return -1;
	snprintf(from, 18, "%s", bts_adapter(b));
	it = bts_add(b, &spec);
	if (!it)
		r = -1;
	end = now_ms() + seconds * 1000LL;
	while (!r && !d.stop && !d.gone && (left = end - now_ms()) > 0) {
		struct pollfd p = { .fd = bts_fd(b), .events = POLLIN };

		if (poll(&p, 1, (int)left) > 0)
			r = bts_dispatch(b);
	}
	e = errno;
	if (d.gone) {
		r = -1;
		e = ENETDOWN;
	}
	bts_leave(b);
	errno = e;
	return r;
}

int nearby_scan(const char *adapter, int seconds, nearby_fn found, void *ud, char from[18])
{
	char why[256];
	int absent;

	from[0] = 0;
	if (by_daemon(adapter, seconds, found, ud, from, why, sizeof(why)) == 0)
		return 0;
	absent = errno == ENOENT || errno == ECONNREFUSED;
	if (from[0]) {		/* it had begun: not a second time */
		fprintf(stderr, "btconsole: no scan: %s\n", why);
		return -1;
	}
	if (by_btshare(adapter, seconds, found, ud, from) == 0)
		return 0;
	if (errno == EPERM)
		fprintf(stderr, "btconsole: no scan: without bluetoothd that needs root (sudo)%s\n",
			absent ? "" : ", or a user in btconsole serve's --control-group");
	else if (errno == ENETDOWN)
		fprintf(stderr, "btconsole: no scan: the adapter went away, or was switched off\n");
	else
		fprintf(stderr, "btconsole: no scan: %s%s%s\n", bts_why(), absent ? "" : "; ", absent ? "" : why);
	return -1;
}
