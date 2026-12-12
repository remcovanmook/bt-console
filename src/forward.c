// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Port forwarding over classic L2CAP (forward.h, docs/FORWARDING.md).
 *
 * One L2CAP channel per forwarded connection, all on one PSM (forward-psm, default 0x1001). The
 * client's first line names the target, "tcp 22" or "udp 51820"; the box answers "ok", or
 * "no: why" and hangs up. Then the channel carries the bytes: TCP's as they are, UDP's datagrams
 * each behind its length (2 bytes, big endian), so that boundaries survive any transport.
 *
 * The box connects to its own localhost only (127.0.0.1, then ::1 for TCP), and only to a port the
 * device's line in the access list grants with forward= (access.c); sc and mitm on that line apply.
 * Only bonded devices get as far as the request.
 *
 * Both ends relay through queues and never block. Toward L2CAP: for TCP, a full queue stops
 * reading the socket (TCP's own flow control does the rest); for UDP the oldest datagram that
 * hasn't started going out is dropped. From L2CAP: in ERTM the channel has flow control of its
 * own, so a full queue stops reading it; in basic mode (no flow control: what the kernel can't
 * hand to a reader is lost) the relay reads on, up to Q_HARD, then gives up the connection.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#include "access.h"
#include "bt.h"
#include "daemon.h"
#include "ev.h"
#include "forward.h"
#include "link.h"
#include "peers.h"
#include "util.h"

#define SOL_L2CAP		6
#define L2CAP_OPTIONS		0x01
#define L2CAP_MODE_ERTM		0x03

struct l2cap_options {
	uint16_t omtu, imtu, flush_to;
	uint8_t mode, fcs, max_tx;
	uint16_t txwin_size;
};

#define FWD_IMTU	4096		/* what we ask to receive in one SDU */
#define FWD_MAX		128		/* forwarded connections at once, at either end */
#define Q_MAX		(256 * 1024)	/* a queue's bytes, before reading stops (or UDP drops) */
#define Q_HARD		(4 << 20)	/* from a basic-mode channel: the most we hold */
#define REQ_MAX		64
#define REQ_MS		10000		/* for the request line, and for the box's answer */
#define LINGER_MS	3000		/* at the end: for the kernel to send what we wrote */
#define UDP_IDLE_MS	(5 * 60 * 1000)

struct queue {
	uint8_t *b;
	size_t len, cap;
	size_t head_left;	/* UDP frames: bytes left of the frame at the front, 0: one starts there */
};

enum state { S_CONNECTING, S_WAIT_OK, S_REQUEST, S_RELAY, S_LINGER };
static const char *const state_names[] = { "connecting", "waiting", "request", "relay", "closing" };

struct listener {		/* the client's, on 127.0.0.1 */
	int fd;
	struct forward_spec spec;
};

struct fwd {
	int used;
	enum state st;
	int server;		/* the box's end */
	int counted;		/* the box: in the peer table */
	int bt, net;		/* net: the TCP socket, or the box's UDP socket; -1 for the client's UDP */
	int udp, port;		/* the target */
	int ertm;
	unsigned omtu;
	char peer[18];		/* the box: the device; the client: the box */
	struct listener *l;	/* the client's */
	struct sockaddr_in src;	/* the client's UDP: the local program's address */
	struct queue to_bt, to_net;
	char line[REQ_MAX];
	size_t linelen;
	int bt_eof, net_eof;
	unsigned timer;
	long started, last, linger_until;
	unsigned long dropped;
};

static struct fwd fw[FWD_MAX];
static uint8_t iobuf[65536];

int forward_psm_valid(long psm)
{
	return psm >= 0x1001 && psm <= 0xffff && (psm & 0x0101) == 0x0001;
}

/* ---- queues ---- */

static int q_room(struct queue *q, size_t n)
{
	if (q->len + n <= q->cap)
		return 0;
	size_t cap = q->cap ? q->cap : 4096;
	uint8_t *b;

	while (cap < q->len + n)
		cap *= 2;
	b = realloc(q->b, cap);
	if (!b)
		return -1;
	q->b = b;
	q->cap = cap;
	return 0;
}

static int q_push(struct queue *q, const void *data, size_t n)
{
	if (q_room(q, n) < 0)
		return -1;
	memcpy(q->b + q->len, data, n);
	q->len += n;
	return 0;
}

/* A datagram, behind its length; when the queue is full, the oldest whole frames go first. */
static void q_push_frame(struct fwd *c, struct queue *q, const uint8_t *data, size_t n)
{
	uint8_t hdr[2] = { n >> 8, n & 0xff };

	while (q->len + 2 + n > Q_MAX) {
		size_t off = q->head_left, flen;

		if (off + 2 > q->len) {		/* only the frame going out now: drop the new one */
			c->dropped++;
			return;
		}
		flen = 2 + (q->b[off] << 8 | q->b[off + 1]);
		memmove(q->b + off, q->b + off + flen, q->len - off - flen);
		q->len -= flen;
		c->dropped++;
	}
	if (q_room(q, 2 + n) < 0) {
		c->dropped++;
		return;
	}
	memcpy(q->b + q->len, hdr, 2);
	memcpy(q->b + q->len + 2, data, n);
	q->len += 2 + n;
}

/* n bytes went out from the front; frames: keep track of where the next one starts. */
static void q_consume(struct queue *q, size_t n, int framed)
{
	if (framed) {
		size_t pos = 0, rem = n, take;

		while (rem) {
			if (!q->head_left)
				q->head_left = 2 + (q->b[pos] << 8 | q->b[pos + 1]);
			take = rem < q->head_left ? rem : q->head_left;
			q->head_left -= take;
			rem -= take;
			pos += take;
		}
	}
	memmove(q->b, q->b + n, q->len - n);
	q->len -= n;
}

static void q_free(struct queue *q)
{
	free(q->b);
	memset(q, 0, sizeof(*q));
}

/* ---- a connection ---- */

static struct fwd *fwd_new(void)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (!fw[i].used) {
			memset(&fw[i], 0, sizeof(fw[i]));
			fw[i].used = 1;
			fw[i].bt = fw[i].net = -1;
			fw[i].started = fw[i].last = now_ms();
			return &fw[i];
		}
	return NULL;
}

static int fwd_count(void)
{
	int i, n = 0;

	for (i = 0; i < FWD_MAX; i++)
		n += fw[i].used;
	return n;
}

static void say_client(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* The client logs to the terminal, the box to its log. */
static int is_server;

static void note(struct fwd *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(struct fwd *c, const char *fmt, ...)
{
	char msg[300];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (is_server)
		logmsg("%s: forward %d/%s: %s", c->peer, c->port, c->udp ? "udp" : "tcp", msg);
	else
		say_client("%d/%s: %s", c->port, c->udp ? "udp" : "tcp", msg);
}

static void fwd_close(struct fwd *c)
{
	ev_cancel(c->timer);
	if (c->bt >= 0) {
		ev_del(c->bt);
		close(c->bt);
	}
	if (c->net >= 0) {
		ev_del(c->net);
		close(c->net);
	}
	q_free(&c->to_bt);
	q_free(&c->to_net);
	if (c->counted)
		peers_forward_closed(c->peer);
	if (c->dropped)
		note(c, "%lu datagram%s dropped (the channel was slower than they came)", c->dropped,
		     c->dropped == 1 ? "" : "s");
	c->used = 0;
}

/* What the kernel still holds of what we wrote to the channel. */
static int bt_unsent(int fd)
{
	int room = 0, sndbuf = 0;
	socklen_t len = sizeof(sndbuf);

	if (ioctl(fd, TIOCOUTQ, &room) < 0 || getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &len) < 0)
		return 0;
	return sndbuf - room > 0 ? sndbuf - room : 0;
}

static void linger_tick(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	if (bt_unsent(c->bt) && now_ms() < c->linger_until) {
		c->timer = ev_after(50, linger_tick, c);
		return;
	}
	fwd_close(c);
}

/* Close, once the kernel has sent what we wrote to the channel (closing drops it otherwise). */
static void fwd_finish(struct fwd *c)
{
	if (c->net >= 0) {
		ev_del(c->net);
		close(c->net);
		c->net = -1;
	}
	if (c->bt < 0) {
		fwd_close(c);
		return;
	}
	ev_cancel(c->timer);
	c->st = S_LINGER;
	ev_del(c->bt);		/* nothing more to read; a hangup mustn't spin the loop */
	c->linger_until = now_ms() + LINGER_MS;
	linger_tick(c);
}

static void update(struct fwd *c);

static void get_options(struct fwd *c)
{
	struct l2cap_options o;
	socklen_t len = sizeof(o);

	memset(&o, 0, sizeof(o));
	if (getsockopt(c->bt, SOL_L2CAP, L2CAP_OPTIONS, &o, &len) == 0) {
		c->omtu = o.omtu;
		c->ertm = o.mode == L2CAP_MODE_ERTM;
	}
	if (c->omtu < 48)
		c->omtu = 672;
}

static void ask_imtu(int fd)
{
	struct l2cap_options o;
	socklen_t len = sizeof(o);

	if (getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &len) == 0) {
		o.imtu = FWD_IMTU;
		setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, len);
	}
}

/* ---- relaying ---- */

/* Datagrams that arrived over the channel: on to the local program. */
static void udp_out(struct fwd *c)
{
	struct queue *q = &c->to_net;
	size_t flen;

	while (q->len >= 2 && q->len >= 2 + (flen = q->b[0] << 8 | q->b[1])) {
		if (c->server)
			send(c->net, q->b + 2, flen, MSG_DONTWAIT);	/* a full buffer or no listener: dropped */
		else
			sendto(c->l->fd, q->b + 2, flen, MSG_DONTWAIT, (struct sockaddr *)&c->src,
			       sizeof(c->src));
		memmove(q->b, q->b + 2 + flen, q->len - 2 - flen);
		q->len -= 2 + flen;
	}
}

static void bt_read(struct fwd *c)
{
	ssize_t n = recv(c->bt, iobuf, sizeof(iobuf), MSG_DONTWAIT);

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0) {
		c->bt_eof = 1;
		return;
	}
	c->last = now_ms();
	if (q_push(&c->to_net, iobuf, n) < 0 || c->to_net.len > Q_HARD) {
		note(c, "more came over the channel than could be passed on: closed");
		c->bt_eof = 1;
		q_free(&c->to_net);
		return;
	}
	if (c->udp)
		udp_out(c);
}

static void bt_write(struct fwd *c)
{
	while (c->to_bt.len) {
		size_t n = c->to_bt.len < c->omtu ? c->to_bt.len : c->omtu;
		ssize_t w = send(c->bt, c->to_bt.b, n, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (w < 0) {
			if (errno != EAGAIN && errno != EINTR)
				c->bt_eof = 1;
			return;
		}
		q_consume(&c->to_bt, w, c->udp);
	}
}

static void net_read(struct fwd *c)
{
	ssize_t n;

	if (c->udp) {
		n = recv(c->net, iobuf, sizeof(iobuf), MSG_DONTWAIT);
		if (n >= 0) {
			c->last = now_ms();
			q_push_frame(c, &c->to_bt, iobuf, n);
		}
		return;		/* errors (an ICMP "port unreachable") don't end it */
	}
	n = recv(c->net, iobuf, Q_MAX - c->to_bt.len < sizeof(iobuf) ? Q_MAX - c->to_bt.len : sizeof(iobuf),
		 MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0) {
		c->net_eof = 1;
		return;
	}
	if (q_push(&c->to_bt, iobuf, n) < 0)
		c->net_eof = 1;
}

static void net_write(struct fwd *c)
{
	while (c->to_net.len) {
		ssize_t w = send(c->net, c->to_net.b, c->to_net.len, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (w < 0) {
			if (errno != EAGAIN && errno != EINTR) {
				c->net_eof = 1;
				q_free(&c->to_net);
			}
			return;
		}
		q_consume(&c->to_net, w, 0);
	}
}

/* After any event: what to wait for next, or the end. */
static void update(struct fwd *c)
{
	short be = 0, ne = 0;

	if (c->st == S_RELAY) {
		if (c->bt_eof && (c->udp || !c->to_net.len)) {
			fwd_close(c);
			return;
		}
		if (c->net_eof && !c->udp && !c->to_bt.len) {
			fwd_finish(c);
			return;
		}
		if (!c->bt_eof && (c->udp || !c->ertm || c->to_net.len < Q_MAX))
			be |= POLLIN;
		if (c->to_bt.len)
			be |= POLLOUT;
		if (c->net >= 0 && !c->net_eof && (c->udp || c->to_bt.len < Q_MAX))
			ne |= POLLIN;
		if (c->net >= 0 && !c->udp && c->to_net.len)
			ne |= POLLOUT;
	} else if (c->st == S_CONNECTING) {
		be = POLLOUT;
	} else if (c->st == S_REQUEST || c->st == S_WAIT_OK) {
		be = POLLIN;
	}
	if (c->bt >= 0)
		ev_set_events(c->bt, be);
	if (c->net >= 0)
		ev_set_events(c->net, ne);
}

static void relay_bt(struct fwd *c, short revents)
{
	if (revents & POLLOUT)
		bt_write(c);
	if (revents & (POLLIN | POLLHUP | POLLERR))
		bt_read(c);
}

static void on_net(int fd, short revents, void *ud)
{
	struct fwd *c = ud;

	if (c->st != S_RELAY) {		/* watched for nothing yet: only a hangup gets here */
		fwd_close(c);
		return;
	}
	if (revents & POLLOUT)
		net_write(c);
	if (revents & (POLLIN | POLLHUP | POLLERR))
		net_read(c);
	if (c->to_bt.len)
		bt_write(c);
	update(c);
}

/* Read a line from the channel into c->line: 1 when it's complete (what came after it is in
 * to_net), 0 not yet, -1 on an error or a line too long. */
static int read_line(struct fwd *c)
{
	ssize_t n = recv(c->bt, iobuf, sizeof(iobuf), MSG_DONTWAIT);
	uint8_t *nl;
	size_t take;

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (n <= 0)
		return -1;
	nl = memchr(iobuf, '\n', n);
	take = nl ? (size_t)(nl - iobuf) : (size_t)n;
	if (c->linelen + take >= sizeof(c->line))
		return -1;
	memcpy(c->line + c->linelen, iobuf, take);
	c->linelen += take;
	c->line[c->linelen] = 0;
	if (!nl)
		return 0;
	if (c->linelen && c->line[c->linelen - 1] == '\r')
		c->line[--c->linelen] = 0;
	if (nl + 1 < iobuf + n && q_push(&c->to_net, nl + 1, iobuf + n - nl - 1) < 0)
		return -1;
	return 1;
}

/* ---- the box ---- */

static int lsk = -1;
static unsigned listening_psm;

/* Did a pairing leave a link key for PEER with the adapter at LOCAL? An encrypted link alone
 * doesn't say so (rfcomm.c, peer_bonded()). */
static int bonded(const bdaddr_t *local, const bdaddr_t *peer)
{
	char la[18], pa[18], path[512], line[256];
	int found = 0;
	FILE *f;

	ba2str(local, la);
	ba2str(peer, pa);
	snprintf(path, sizeof(path), "%s/%s/%s/info", opt.storage, la, pa);
	f = fopen(path, "re");
	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = !strncmp(line, "[LinkKey]", 9);
	fclose(f);
	return found;
}

static void refuse(struct fwd *c, const char *why)
{
	char msg[200];
	int n = snprintf(msg, sizeof(msg), "no: %.180s\n", why);

	note(c, "refused: %s", why);
	send(c->bt, msg, n, MSG_DONTWAIT | MSG_NOSIGNAL);
	fwd_finish(c);
}

static void req_timeout(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	if (is_server)
		logmsg("%s: forward: no request within %d s: closed", c->peer, REQ_MS / 1000);
	else
		note(c, "no answer from the box within %d s", REQ_MS / 1000);
	fwd_close(c);
}

/* A socket to port on localhost: TCP to 127.0.0.1, else ::1; UDP to 127.0.0.1. fd, or -1 (why). */
static int connect_local(int udp, int port, char *why, size_t len)
{
	struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons(port),
				  .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	int fd, e;

	fd = socket(AF_INET, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, 0);
	if (fd >= 0 && connect(fd, (struct sockaddr *)&a4, sizeof(a4)) == 0)
		goto ok;
	e = errno;
	if (fd >= 0)
		close(fd);
	if (!udp && e == ECONNREFUSED) {
		fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd >= 0 && connect(fd, (struct sockaddr *)&a6, sizeof(a6)) == 0)
			goto ok;
		if (fd >= 0)
			close(fd);
	}
	snprintf(why, len, "nothing on localhost port %d (%s)", port, strerror(e));
	return -1;
ok:
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}

static void request(struct fwd *c)
{
	struct sockaddr_l2 la, ra;
	socklen_t len = sizeof(la);
	struct access_rule r;
	struct link_info li = LINK_UNKNOWN;
	char proto[8], why[320], extra;
	int port;

	if (sscanf(c->line, "%7s %d %c", proto, &port, &extra) != 2 || port < 1 || port > 65535 ||
	    (strcmp(proto, "tcp") && strcmp(proto, "udp"))) {
		logmsg("%s: forward: a request that isn't one (\"%.40s\"): closed", c->peer, c->line);
		refuse(c, "a request is \"tcp PORT\" or \"udp PORT\"");
		return;
	}
	c->udp = !strcmp(proto, "udp");
	c->port = port;
	if (!access_forward(ACCESS_FILE, c->peer, c->udp, port, &r)) {
		refuse(c, r.why);
		return;
	}
	if (getsockname(c->bt, (struct sockaddr *)&la, &len) == 0 &&
	    (len = sizeof(ra), getpeername(c->bt, (struct sockaddr *)&ra, &len)) == 0) {
		li.le = 0;
		link_kernel(-1, &la.l2_bdaddr, &ra.l2_bdaddr, &li);
		link_socket(c->bt, &li);
		link_keys(opt.storage, &la.l2_bdaddr, &ra.l2_bdaddr, &li);
	}
	if (!access_link_ok(&r, &li, why, sizeof(why)) || peers_forward_open(c->peer, why, sizeof(why)) < 0) {
		refuse(c, why);
		return;
	}
	c->counted = 1;
	c->net = connect_local(c->udp, port, why, sizeof(why));
	if (c->net < 0) {
		refuse(c, why);
		return;
	}
	if (send(c->bt, "ok\n", 3, MSG_DONTWAIT | MSG_NOSIGNAL) != 3) {
		fwd_close(c);
		return;
	}
	ev_cancel(c->timer);
	c->timer = 0;
	get_options(c);
	c->st = S_RELAY;
	ev_add(c->net, 0, on_net, c);
	note(c, "open (%s, %u-byte packets)", c->ertm ? "ERTM" : "basic mode", c->omtu);
	if (c->udp)
		udp_out(c);
	update(c);
}

static void on_bt_server(int fd, short revents, void *ud)
{
	struct fwd *c = ud;
	int r;

	if (c->st == S_REQUEST) {
		r = read_line(c);
		if (r < 0) {
			logmsg("%s: forward: closed before its request", c->peer);
			fwd_close(c);
		} else if (r > 0) {
			request(c);
		}
		return;
	}
	if (c->st == S_LINGER)
		return;
	relay_bt(c, revents);
	if (c->to_net.len && !c->udp)
		net_write(c);
	update(c);
}

static void on_accept(int fd, short revents, void *ud)
{
	struct sockaddr_l2 ra, la;
	socklen_t alen = sizeof(ra), llen = sizeof(la);
	struct fwd *c;
	char peer[18];
	int sk;

	sk = accept4(fd, (struct sockaddr *)&ra, &alen, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (sk < 0) {
		if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
			logmsg("forward: accept: %s", strerror(errno));
		return;
	}
	ba2str(&ra.l2_bdaddr, peer);
	if (getsockname(sk, (struct sockaddr *)&la, &llen) < 0 || !bonded(&la.l2_bdaddr, &ra.l2_bdaddr)) {
		logmsg("%s: forward: refused: not paired with this adapter (no stored link key)", peer);
		close(sk);
		return;
	}
	c = fwd_new();
	if (!c) {
		logmsg("%s: forward: refused: %d forwards open", peer, FWD_MAX);
		close(sk);
		return;
	}
	c->server = 1;
	c->bt = sk;
	c->st = S_REQUEST;
	snprintf(c->peer, sizeof(c->peer), "%s", peer);
	ev_add(sk, POLLIN, on_bt_server, c);
	c->timer = ev_after(REQ_MS, req_timeout, c);
}

static int listener_open(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(opt.forward_psm) };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	/* as RFCOMM: the adapter --adapter names by address, else every one */
	a.l2_bdaddr = opt.sel.name && opt.sel.by_addr ? opt.sel.addr : bt_addr_any;
	if (fd < 0 || setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
	    (ask_imtu(fd), bind(fd, (struct sockaddr *)&a, sizeof(a))) < 0 || listen(fd, 8) < 0) {
		logmsg("forward: L2CAP PSM 0x%04x: %s: no forwarding", opt.forward_psm, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	lsk = fd;
	listening_psm = opt.forward_psm;
	ev_add(lsk, POLLIN, on_accept, NULL);
	logmsg("forward: listening on L2CAP PSM 0x%04x (classic), for the ports the access list gives", opt.forward_psm);
	return 0;
}

int forward_start(void)
{
	is_server = 1;
	if (!opt.forward_psm)
		return 0;
	return listener_open();
}

void forward_stop(void)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used)
			fwd_close(&fw[i]);
	if (lsk >= 0) {
		ev_del(lsk);
		close(lsk);
		lsk = -1;
	}
	listening_psm = 0;
}

void forward_reload(const struct options *old, say_fn say, void *ud)
{
	if (opt.forward_psm == old->forward_psm)
		return;
	if (lsk >= 0) {
		ev_del(lsk);
		close(lsk);
		lsk = -1;
		listening_psm = 0;
	}
	if (!opt.forward_psm)
		say(ud, "forward: off (open forwards go on)");
	else if (listener_open() < 0)
		say(ud, "forward: PSM 0x%04x: failed, not listening", opt.forward_psm);
	else
		say(ud, "forward: listening on PSM 0x%04x (open forwards go on)", opt.forward_psm);
}

void forward_status(say_fn say, void *ud)
{
	long now = now_ms();
	int i;

	if (lsk < 0 && !fwd_count()) {
		say(ud, "forward off");
		return;
	}
	if (lsk >= 0)
		say(ud, "forward psm=0x%04x listening=yes open=%d", listening_psm, fwd_count());
	else
		say(ud, "forward listening=no open=%d", fwd_count());
	for (i = 0; i < FWD_MAX; i++) {
		const struct fwd *c = &fw[i];

		if (c->used)
			say(ud, "forward peer=%s port=%d/%s state=%s mode=%s queued=%zu/%zu age=%lds dropped=%lu",
			    c->peer, c->port, c->udp ? "udp" : "tcp", state_names[c->st], c->ertm ? "ertm" : "basic",
			    c->to_bt.len, c->to_net.len, (now - c->started) / 1000, c->dropped);
	}
}

/* ---- the client ---- */

static void udp_idle(void *ud);

static struct listener ls[16];
static int nls;
static struct sockaddr_l2 box;
static bdaddr_t client_src;
static const char *box_name;

static void say_client(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "[btconsole] ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

int forward_parse(const char *s, struct forward_spec *f)
{
	char *end;
	long a, b;

	memset(f, 0, sizeof(*f));
	a = strtol(s, &end, 10);
	b = a;
	if (*end == ':')
		b = strtol(end + 1, &end, 10);
	if (!strcmp(end, "/udp"))
		f->udp = 1;
	else if (*end && strcmp(end, "/tcp"))
		return -1;
	if (a < 1 || a > 65535 || b < 1 || b > 65535 || !(s[0] >= '0' && s[0] <= '9'))
		return -1;
	f->local = a;
	f->remote = b;
	return 0;
}

static void on_bt_client(int fd, short revents, void *ud)
{
	struct fwd *c = ud;
	char req[32];
	int err = 0, r, n;
	socklen_t len = sizeof(err);

	if (c->st == S_CONNECTING) {
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
		if (err) {
			note(c, "can't reach %s: %s%s", box_name, strerror(err),
			     err == EHOSTDOWN || err == ETIMEDOUT ? " (out of range, or it isn't connectable)" :
			     err == ECONNREFUSED ? " (it doesn't forward: btconsole serve too old, or forward-psm 0)" :
			     err == EACCES || err == ECONNRESET ? " (pair the devices first)" : "");
			fwd_close(c);
			return;
		}
		n = snprintf(req, sizeof(req), "%s %d\n", c->udp ? "udp" : "tcp", c->port);
		if (send(fd, req, n, MSG_DONTWAIT | MSG_NOSIGNAL) != n) {
			note(c, "the channel closed at once");
			fwd_close(c);
			return;
		}
		c->st = S_WAIT_OK;
		c->timer = ev_after(REQ_MS, req_timeout, c);
		update(c);
		return;
	}
	if (c->st == S_WAIT_OK) {
		r = read_line(c);
		if (r == 0)
			return;
		if (r < 0 || strcmp(c->line, "ok")) {
			note(c, "%s refused it: %s", box_name,
			     r < 0 ? "it hung up (look at its log)" :
			     !strncmp(c->line, "no: ", 4) ? c->line + 4 : c->line);
			fwd_close(c);
			return;
		}
		ev_cancel(c->timer);
		c->timer = 0;
		get_options(c);
		c->st = S_RELAY;
		if (c->udp) {
			udp_out(c);
			c->timer = ev_after(60000, udp_idle, c);
		}
		if (c->to_bt.len)
			bt_write(c);
		update(c);
		return;
	}
	if (c->st == S_LINGER)
		return;
	relay_bt(c, revents);
	if (c->to_net.len && !c->udp)
		net_write(c);
	update(c);
}

/* A channel to the box for c, connecting. 0, or -1. */
static int bt_open(struct fwd *c)
{
	struct sockaddr_l2 local = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = client_src };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
	ask_imtu(fd);
	if ((bacmp(&client_src, &bt_addr_any) && bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) ||
	    (connect(fd, (struct sockaddr *)&box, sizeof(box)) < 0 && errno != EINPROGRESS)) {
		note(c, "can't reach %s: %s", box_name, strerror(errno));
		close(fd);
		return -1;
	}
	c->bt = fd;
	c->st = S_CONNECTING;
	ev_add(fd, POLLOUT, on_bt_client, c);
	return 0;
}

static void on_tcp_accept(int fd, short revents, void *ud)
{
	struct listener *l = ud;
	struct fwd *c;
	int sk = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

	if (sk < 0)
		return;
	c = fwd_new();
	if (!c) {
		say_client("%d/tcp: %d forwards open already: refused", l->spec.remote, FWD_MAX);
		close(sk);
		return;
	}
	c->l = l;
	c->port = l->spec.remote;
	c->net = sk;
	snprintf(c->peer, sizeof(c->peer), "%s", box_name);
	if (bt_open(c) < 0) {
		fwd_close(c);
		return;
	}
	ev_add(sk, 0, on_net, c);
}

static void udp_idle(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	if (c->st == S_RELAY && now_ms() - c->last >= UDP_IDLE_MS) {
		fwd_finish(c);
		return;
	}
	c->timer = ev_after(60000, udp_idle, c);
}

static void on_udp(int fd, short revents, void *ud)
{
	struct listener *l = ud;
	struct sockaddr_in src;
	socklen_t len = sizeof(src);
	struct fwd *c = NULL;
	ssize_t n;
	int i;

	n = recvfrom(fd, iobuf, sizeof(iobuf), MSG_DONTWAIT, (struct sockaddr *)&src, &len);
	if (n < 0)
		return;
	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].l == l && fw[i].st != S_LINGER && fw[i].src.sin_port == src.sin_port &&
		    fw[i].src.sin_addr.s_addr == src.sin_addr.s_addr) {
			c = &fw[i];
			break;
		}
	if (!c) {
		c = fwd_new();
		if (!c)
			return;
		c->l = l;
		c->udp = 1;
		c->port = l->spec.remote;
		c->src = src;
		snprintf(c->peer, sizeof(c->peer), "%s", box_name);
		if (bt_open(c) < 0) {
			fwd_close(c);
			return;
		}
	}
	c->last = now_ms();
	q_push_frame(c, &c->to_bt, iobuf, n);
	if (c->st == S_RELAY) {
		bt_write(c);
		update(c);
	}
}

int forward_client(const char *address, const char *name, const char *src, unsigned psm,
		   const struct forward_spec *f, int n)
{
	int i;

	is_server = 0;
	box_name = name;
	memset(&box, 0, sizeof(box));
	box.l2_family = AF_BLUETOOTH;
	box.l2_psm = htole16(psm);
	if (str2ba(address, &box.l2_bdaddr) < 0)
		return 2;
	client_src = bt_addr_any;
	if (src && str2ba(src, &client_src) < 0)
		return 2;
	signal(SIGPIPE, SIG_IGN);
	for (i = 0; i < n && i < (int)(sizeof(ls) / sizeof(ls[0])); i++) {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(f[i].local),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		int one = 1, fd = socket(AF_INET, (f[i].udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || (!f[i].udp && listen(fd, 16) < 0)) {
			fprintf(stderr, "btconsole: -L %d: 127.0.0.1 port %d: %s\n", f[i].local, f[i].local, strerror(errno));
			return 1;
		}
		ls[nls].fd = fd;
		ls[nls].spec = f[i];
		ev_add(fd, POLLIN, f[i].udp ? on_udp : on_tcp_accept, &ls[nls]);
		nls++;
		say_client("127.0.0.1:%d -> %s port %d/%s", f[i].local, name, f[i].remote, f[i].udp ? "udp" : "tcp");
	}
	say_client("forwarding until interrupted (^C); the box's access list says which ports it allows");
	return ev_run() < 0 ? 1 : 0;
}
