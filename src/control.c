// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole serve's control socket (docs/DESIGN.md, "The control socket"), and the CLI's end of
 * it. The daemon greets with "btconsole VERSION protocol N"; then one request line, lines in
 * answer, and the daemon closes. A new request is a new word: requests keep their answers, and
 * PROTOCOL goes up only if one has to change.
 *
 *   version            btconsole vX.Y.Z
 *   status             the transports and the sessions
 *   reload             "reloaded" and a line per change, or "error ...": the configuration again
 *   drop ADDRESS       "dropped ADDRESS sessions=N": that device's sessions and links end
 *   drop @NAME         "dropped @NAME devices=N": those of every device that has the given key NAME
 *   keys               "keys"; the given keys' directory again, a line per change; then for each key
 *                      "key NAME for=ADDRESS|any adapter=ADDRESS state=ok", or state= and what is wrong
 *   pair [SECONDS]     "open", "refused ADDRESS" for a device paired already, then "paired
 *                      ADDRESS" or "closed WHY"; the connection stays open until then.
 *                      Discoverable over BLE only (over classic too without BLE)
 *   pair stop          "closed"
 *   pair-classic [SECONDS]  as pair, discoverable over classic too
 *   on-demand [SECONDS]  "on the air for N s": the console, for a daemon that runs with --on-demand
 *   on-demand stop     "off the air"
 *   remove ADDRESS     "removed ADDRESS" or "unknown ADDRESS"
 *   scan SECONDS [ADAPTER]  "scanning ADDRESS" (the adapter's), "found ADDRESS public|random RSSI
 *                      HEX" (the advertisement) for what was heard in the last seconds and for each
 *                      device as it is heard, and "done"; closing the connection ends it.
 *                      Share backend only
 *   devices            the paired devices: "device ADDRESS ADAPTER BONDED TRUSTED NAME". Without
 *                      bluetoothd only
 *
 * Root may ask everything; the group --control-group names may ask for version, status, scan and
 * devices.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <btshare.h>

#include "bt.h"
#include "daemon.h"
#include "devices.h"
#include "forward.h"
#include "enrol.h"
#include "ev.h"
#include "given.h"
#include "linkkey.h"
#include "ondemand.h"
#include "own.h"
#include "peers.h"
#include "share.h"
#include "util.h"

#define MAX_CLIENTS	8
#define PROTOCOL	1	/* PROTOCOL_STR too */
#define PROTOCOL_STR	"1"
#define CLIENT_MS	10000	/* a client that sends no whole line in this time is closed */

const char *control_path(const char *given)
{
	struct stat st;

	if (given)
		return given;
	return stat("/run", &st) == 0 && S_ISDIR(st.st_mode) ? "/run/btconsole/control" : "/var/run/btconsole/control";
}

/* ---- the daemon's end ---- */

static int lfd = -1;
static gid_t group = (gid_t)-1;
static char sock_path[108];

static struct client {
	int fd;			/* -1: free */
	int root, status;	/* may ask everything; may ask for the status, a scan, the devices */
	int pair;		/* waits for pairing mode's events */
	struct bts_item *scan;	/* or NULL */
	unsigned timer;
	size_t n;
	char buf[256];
} clients[MAX_CLIENTS];

static void client_close(struct client *c)
{
	if (c->scan)
		share_scan_stop(c->scan);
	c->scan = NULL;
	ev_cancel(c->timer);
	ev_del(c->fd);
	close(c->fd);
	c->fd = -1;
}

static void say(void *ud, const char *fmt, ...)
{
	struct client *c = ud;
	char line[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	write_all(c->fd, line, n);
}

/* A reload's lines, held until it is known whether it worked: the answer starts with that. */
struct held {
	char lines[16][256];
	int n;
};

static void hold(void *ud, const char *fmt, ...)
{
	struct held *h = ud;
	va_list ap;

	if (h->n == 16)
		return;
	va_start(ap, fmt);
	vsnprintf(h->lines[h->n++], sizeof(h->lines[0]), fmt, ap);
	va_end(ap);
}

/*
 * What the scans heard lately. The kernel looks for devices in rounds of ten seconds and tells of
 * a device about once in each, so a scan that starts in the middle of a round (one just after
 * another's) would miss what the round has told already: it is given that first.
 */
#define ROUND_MS	12000	/* a round, and some */
static struct heard {
	long long at;		/* 0: free */
	char address[18];
	int random, rssi;
	unsigned len;
	unsigned char data[255];
} heard[64];

static void remember(const struct bts_found *f)
{
	struct heard *h = &heard[0];
	long long now = now_ms();
	size_t i;

	for (i = 0; i < sizeof(heard) / sizeof(heard[0]); i++) {
		if (heard[i].at && !strcmp(heard[i].address, f->address)) {
			h = &heard[i];
			break;
		}
		if (heard[i].at < h->at)
			h = &heard[i];	/* a free one, or the oldest */
	}
	/* it comes with its scan response, where the name is, and without: the longer one is kept */
	if (strcmp(h->address, f->address) || now - h->at > ROUND_MS || f->data_len >= h->len) {
		h->len = f->data_len;
		memcpy(h->data, f->data, f->data_len);
	}
	snprintf(h->address, sizeof(h->address), "%s", f->address);
	h->random = f->random;
	h->rssi = f->rssi;
	h->at = now;
}

/* A scan's lines go out as devices are heard: a client that doesn't read them mustn't hold up the daemon. */
static void send_found(struct client *c, const struct bts_found *f)
{
	char line[64 + 2 * 256];
	unsigned i;
	int n;

	n = snprintf(line, sizeof(line), "found %s %s %d ", f->address, f->random ? "random" : "public", f->rssi);
	for (i = 0; i < f->data_len; i++)
		n += snprintf(line + n, sizeof(line) - n, "%02x", f->data[i]);
	line[n++] = '\n';
	if (send(c->fd, line, n, MSG_DONTWAIT | MSG_NOSIGNAL) != n)
		client_close(c);
}

static void on_scan_found(struct bts_item *item, const struct bts_found *f, void *ud)
{
	if (f->data_len > sizeof(heard[0].data))
		return;
	remember(f);
	send_found(ud, f);
}

static void on_scan_gone(void *ud)
{
	static const char msg[] = "error scan: the adapter went away, or was switched off\n";
	struct client *c = ud;

	send(c->fd, msg, sizeof(msg) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
	client_close(c);
}

static void on_scan_end(void *ud)
{
	struct client *c = ud;

	c->timer = 0;
	send(c->fd, "done\n", 5, MSG_DONTWAIT | MSG_NOSIGNAL);
	client_close(c);
}

static void scan_request(struct client *c, const char *arg)
{
	char adapter[18] = "", why[256];
	unsigned secs = 0;
	size_t i;

	if (backend != BACKEND_SHARE)
		say(c, "error scan: only on the share backend");
	else if (!arg || sscanf(arg, "%u %17s", &secs, adapter) < 1 || secs < 1 || secs > 120)
		say(c, "error scan: 1 to 120 seconds");
	else if (!(c->scan = share_scan_start(adapter[0] ? adapter : NULL, on_scan_found, on_scan_gone, c, why, sizeof(why))))
		say(c, "error scan: %s", why);
	else {
		say(c, "scanning %s", own_addr_str);
		ev_cancel(c->timer);
		c->timer = ev_after(secs * 1000LL, on_scan_end, c);
		for (i = 0; c->scan && i < sizeof(heard) / sizeof(heard[0]); i++)
			if (heard[i].at && now_ms() - heard[i].at < ROUND_MS) {
				struct bts_found f = { .address = heard[i].address, .random = heard[i].random, .rssi = heard[i].rssi,
						       .data = heard[i].data, .data_len = heard[i].len };

				send_found(c, &f);	/* may close c */
			}
	}
}

static void request(struct client *c, char *line)
{
	char *arg = strchr(line, ' ');
	int own = backend == BACKEND_OWN;
	bdaddr_t ba;

	if (arg)
		*arg++ = 0;
	if (!strcmp(line, "version") && c->status) {
		say(c, "btconsole " VERSION);
	} else if (!strcmp(line, "status") && c->status) {
		say(c, "btconsole " VERSION " pid=%d", (int)getpid());
		if (backend == BACKEND_OWN)
			own_status(say, c);
		else if (backend == BACKEND_SHARE)
			share_status(say, c);
		else
			bluez_status(say, c);
		pairing_status(say, c);
		ondemand_status(say, c);
		rfcomm_status(say, c);
		ble_status(say, c);
		forward_status(say, c);
		given_say(say, c);
		peers_status(say, c);
	} else if (!strcmp(line, "scan") && c->status) {
		scan_request(c, arg);
	} else if (!strcmp(line, "devices") && c->status) {
		if (backend == BACKEND_BLUETOOTHD)
			say(c, "error devices: bluetoothd has them");
		else
			devices_say(say, c);
	} else if (!c->root && c->status) {
		say(c, "error %s: only root may ask that", line);
	} else if (!strcmp(line, "reload")) {
		struct held h = { .n = 0 };
		int i, r;

		logmsg("control: reload");
		r = daemon_reload(hold, &h);
		if (r == 0)
			say(c, "reloaded");
		for (i = 0; i < h.n; i++) {
			say(c, "%s", h.lines[i]);
			logmsg("reload: %s", h.lines[i]);
		}
	} else if (!strcmp(line, "keys")) {
		say(c, "keys");
		given_reload(say, c);
		given_say(say, c);
	} else if (!strcmp(line, "drop") && arg && arg[0] == '@' && lk_name_ok(arg + 1)) {
		say(c, "dropped %s devices=%d", arg, given_drop(arg + 1));
	} else if (!strcmp(line, "drop") && arg && str2ba(arg, &ba) == 0) {
		say(c, "dropped %s sessions=%d", arg, peers_drop(arg));
	} else if (!strcmp(line, "drop")) {
		say(c, "error drop: give a device's address");
	} else if (!strcmp(line, "pair") && arg && !strcmp(arg, "stop")) {
		if (!pairing_left())
			say(c, "closed not open");
		else {
			pairing_stop();
			say(c, "closed");
		}
	} else if (!strcmp(line, "pair") || !strcmp(line, "pair-classic")) {
		unsigned secs = arg ? strtoul(arg, NULL, 10) : opt.pairing_window;
		char why[128];

		if (secs < 10 || secs > 3600)
			say(c, "error pair: 10 to 3600 seconds");
		else if (pairing_left())
			say(c, "error pair: pairing mode is open already");
		else if (pairing_open(secs, !strcmp(line, "pair-classic"), why, sizeof(why)) < 0)
			say(c, "error pair: %s", why);
		else {
			say(c, "open");
			c->pair = 1;	/* it hears how it ends */
		}
	} else if (!strcmp(line, "on-demand") && !opt.on_demand) {
		say(c, "error on-demand: btconsole serve runs without on-demand, and the console is always on the air");
	} else if (!strcmp(line, "on-demand") && arg && !strcmp(arg, "stop")) {
		ondemand_close("as asked");
		say(c, "off the air");
	} else if (!strcmp(line, "on-demand")) {
		unsigned long secs = arg ? strtoul(arg, NULL, 10) : opt.on_demand_window;

		if (secs < 10 || secs > 86400)
			say(c, "error on-demand: 10 to 86400 seconds");
		else {
			ondemand_open((unsigned)secs);
			say(c, "on the air for %lu s", secs);
		}
	} else if (!strcmp(line, "remove") && arg && str2ba(arg, &ba) == 0) {
		say(c, "%s %s", (own ? own_remove(arg) : backend == BACKEND_SHARE ? share_remove(arg) : bluez_remove(arg)) ? "removed" : "unknown", arg);
	} else if (!strcmp(line, "remove")) {
		say(c, "error remove: give a device's address");
	} else {
		say(c, "error unknown request: %s", line);
	}
}

static void on_client(int fd, short revents, void *ud)
{
	struct client *c = ud;
	ssize_t n = read(fd, c->buf + c->n, sizeof(c->buf) - 1 - c->n);
	char *nl;

	if (n <= 0) {
		if (n < 0 && errno == EAGAIN)
			return;
		client_close(c);	/* a pair client too: pairing mode stays open */
		return;
	}
	c->n += n;
	c->buf[c->n] = 0;
	if (!(nl = strchr(c->buf, '\n'))) {
		if (c->n == sizeof(c->buf) - 1) {
			say(c, "error request too long");
			client_close(c);
		}
		return;
	}
	*nl = 0;
	if (nl > c->buf && nl[-1] == '\r')
		nl[-1] = 0;
	if (c->pair || c->scan) {	/* waiting for events: nothing more to read */
		c->n = 0;
		return;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);	/* the answer goes out whole */
	request(c, c->buf);
	if (c->fd < 0)
		return;		/* a scan's client that went at once */
	if (c->pair) {
		ev_cancel(c->timer);
		c->timer = 0;
		c->n = 0;
		return;
	}
	if (c->scan) {		/* on_scan_end closes it */
		c->n = 0;
		return;
	}
	client_close(c);
}

void control_pair_event(int final, const char *fmt, const char *arg)
{
	int i;

	if (final)
		pairing_closed();
	for (i = 0; i < MAX_CLIENTS; i++)
		if (clients[i].fd >= 0 && clients[i].pair) {
			say(&clients[i], fmt, arg);
			if (final)
				client_close(&clients[i]);
		}
}

static void on_client_timeout(void *ud)
{
	struct client *c = ud;

	c->timer = 0;
	client_close(c);
}

/* Is the user uid, or the process's group gid, in the control group? */
static int in_group(uid_t uid, gid_t gid)
{
	char name[64];
	gid_t primary;
	int member = 0;

	if (group == (gid_t)-1)
		return 0;
	if (gid == group)
		return 1;
	if (etc_user(uid, name, sizeof(name), &primary, NULL, 0) < 0)
		return 0;
	if (primary == group)
		return 1;
	return etc_group(NULL, group, NULL, name, &member) == 0 && member;
}

static void on_listen(int fd, short revents, void *ud)
{
	struct ucred cred;
	socklen_t len = sizeof(cred);
	int c = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i;

	if (c < 0)
		return;
	for (i = 0; i < MAX_CLIENTS && clients[i].fd >= 0; i++)
		;
	if (i == MAX_CLIENTS || getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) {
		close(c);
		return;
	}
	clients[i] = (struct client){ .fd = c, .root = cred.uid == 0, .pair = 0 };
	clients[i].status = clients[i].root || in_group(cred.uid, cred.gid);
	if (!clients[i].status) {
		static const char msg[] = "error not allowed\n";

		write_all(c, msg, sizeof(msg) - 1);
		close(c);
		clients[i].fd = -1;
		return;
	}
	{
		static const char greeting[] = "btconsole " VERSION " protocol " PROTOCOL_STR "\n";

		write_all(c, greeting, sizeof(greeting) - 1);
	}
	ev_add(c, POLLIN, on_client, &clients[i]);
	clients[i].timer = ev_after(CLIENT_MS, on_client_timeout, &clients[i]);
}

int control_start(void)
{
	const char *path = control_path(opt.control);
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	char dir[sizeof(sock_path)], *slash;
	int fd, i;

	for (i = 0; i < MAX_CLIENTS; i++)
		clients[i].fd = -1;
	if (strlen(path) >= sizeof(un.sun_path)) {
		logmsg("control socket %s: path too long", path);
		return -1;
	}
	if (opt.control_group) {
		gid_t g;

		if (etc_group(opt.control_group, 0, &g, NULL, NULL) < 0)
			logmsg("--control-group %s: no such group in /etc/group; root only", opt.control_group);
		else
			group = g;
	}
	snprintf(dir, sizeof(dir), "%s", path);
	if ((slash = strrchr(dir, '/')) && slash != dir) {
		*slash = 0;
		if (mkdir(dir, 0750) < 0 && errno != EEXIST) {
			logmsg("control socket: %s: %s", dir, strerror(errno));
			return -1;
		}
		if (!opt.control) {	/* our own directory: ours to set up */
			if (chown(dir, 0, group == (gid_t)-1 ? 0 : group) < 0 || chmod(dir, 0750) < 0)
				logmsg("control socket: %s: %s", dir, strerror(errno));
		}
	}
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	/* a socket that answers is another daemon's: leave it */
	if (connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0) {
		logmsg("control socket %s: another btconsole serve has it; none for this one", path);
		close(fd);
		return -1;
	}
	unlink(path);
	if (bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0 || listen(fd, 4) < 0) {
		logmsg("control socket %s: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	if (chmod(path, group == (gid_t)-1 ? 0600 : 0660) < 0 ||
	    (group != (gid_t)-1 && chown(path, 0, group) < 0))
		logmsg("control socket %s: %s", path, strerror(errno));
	lfd = fd;
	snprintf(sock_path, sizeof(sock_path), "%s", path);
	ev_add(lfd, POLLIN, on_listen, NULL);
	logmsg("control socket: %s", path);
	return 0;
}

void control_stop(void)
{
	int i;

	for (i = 0; i < MAX_CLIENTS; i++)
		if (clients[i].fd >= 0)
			client_close(&clients[i]);
	if (lfd < 0)
		return;
	ev_del(lfd);
	close(lfd);
	lfd = -1;
	unlink(sock_path);
}

/* ---- the CLI's end: btconsole status | reload | drop NAME ---- */

/* A paired device's address, by address or a unique part of its name (3 characters or more). */
static int device_address(const char *who, char out[18])
{
	char addrs[64][18], names[64][128];
	bdaddr_t ba;
	int n, i, found = -1;

	if (str2ba(who, &ba) == 0) {
		snprintf(out, 18, "%s", who);
		return 0;
	}
	n = bonded_devices && strlen(who) >= 3 ? bonded_devices(addrs, names, 64) : 0;
	for (i = 0; i < n; i++)
		if (strcasestr(names[i], who)) {
			if (found >= 0) {
				fprintf(stderr, "btconsole: \"%s\" matches more than one device: give more of the name, or the address\n", who);
				return -1;
			}
			found = i;
		}
	if (found < 0) {
		fprintf(stderr, "btconsole: no paired device \"%s\": give its address\n", who);
		return -1;
	}
	snprintf(out, 18, "%s", addrs[found]);
	return 0;
}

int control_main(int argc, char **argv)
{
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	const char *given = NULL, *path, *who = NULL;
	char line[300], addr[18], buf[1024];
	int i, fd, first = 1, failed = 0;
	FILE *f;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--control") && i + 1 < argc)
			given = argv[++i];
		else if (!strncmp(argv[i], "--control=", 10))
			given = argv[i] + 10;
		else if (!who && argv[i][0] != '-' && !strcmp(argv[0], "drop"))
			who = argv[i];
		else {
			fprintf(stderr, "btconsole %s: %s: not understood\n", argv[0], argv[i]);
			return 2;
		}
	}
	if (!strcmp(argv[0], "drop")) {
		if (!who) {
			fprintf(stderr, "usage: btconsole drop NAME|ADDRESS   end that device's sessions\n");
			return 2;
		}
		if (device_address(who, addr) < 0)
			return 1;
		snprintf(line, sizeof(line), "drop %s\n", addr);
	} else {
		snprintf(line, sizeof(line), "%s\n", argv[0]);
	}
	path = control_path(given);
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
		fprintf(stderr, "btconsole: %s: %s%s\n", path, strerror(errno),
			errno == ENOENT || errno == ECONNREFUSED ? " (is btconsole serve running?)" :
			errno == EACCES ? " (root only)" : "");
		return 1;
	}
	f = fdopen(fd, "r+");
	if (!f || !fgets(buf, sizeof(buf), f)) {
		fprintf(stderr, "btconsole: %s: no greeting from the server\n", path);
		return 1;
	}
	if (!strncmp(buf, "error", 5)) {	/* not allowed */
		fputs(buf, stderr);
		return 1;
	}
	{
		const char *p = strstr(buf, " protocol ");

		if (!p || atoi(p + 10) != PROTOCOL) {
			fprintf(stderr, "btconsole: %s: a server that speaks another protocol (%.*s)\n", path,
				(int)strcspn(buf, "\n"), buf);
			return 1;
		}
	}
	if (fputs(line, f) == EOF || fflush(f) == EOF)
		return 1;
	while (f && fgets(buf, sizeof(buf), f)) {
		if (first && !strncmp(buf, "error", 5))
			failed = 1;
		first = 0;
		fputs(buf, failed ? stderr : stdout);
	}
	if (f)
		fclose(f);
	return failed ? 1 : first ? 1 : 0;
}

int control_request(const char *given, const char *line, char *why, size_t len)
{
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	const char *path = control_path(given), *p;
	char buf[256];
	size_t got = 0;
	int fd;

	snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
		int e = errno;

		snprintf(why, len, "%s: %s", path, strerror(e));
		if (fd >= 0)
			close(fd);
		errno = e;
		return -1;
	}
	/* the greeting, a byte at a time so that nothing after it is taken from the caller */
	while (got < sizeof(buf) - 1 && read(fd, buf + got, 1) == 1 && buf[got] != '\n')
		got++;
	buf[got] = 0;
	if (!(p = strstr(buf, " protocol ")) || atoi(p + 10) != PROTOCOL) {
		snprintf(why, len, "%s: %s", path, !strncmp(buf, "error", 5) ? buf : "not a server this speaks with");
		close(fd);
		errno = EPROTO;
		return -1;
	}
	if (write_all(fd, line, strlen(line)) < 0) {
		snprintf(why, len, "%s: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* A byte at a time: the answers are a few short lines, and a line mustn't swallow the next. */
int control_read_line(int fd, char *buf, size_t len)
{
	size_t n = 0;
	char c;
	ssize_t r;

	while ((r = read(fd, &c, 1)) == 1 && c != '\n')
		if (n + 1 < len)
			buf[n++] = c;
	buf[n] = 0;
	if (r < 0)
		return -1;
	return r == 0 && !n ? 0 : (int)n + (n == 0);	/* an empty line counts as one */
}

int control_daemon(void)
{
	char why[160], line[256];
	int fd = control_request(NULL, "status\n", why, sizeof(why)), found = 0;

	if (fd < 0)
		return 0;
	while (!found && control_read_line(fd, line, sizeof(line)) > 0)
		found = !strncmp(line, "backend ", 8);
	close(fd);
	return found;
}
