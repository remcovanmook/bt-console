// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Port forwarding (forward.h, docs/FORWARDING.md).
 *
 * The client keeps a control channel to the box: classic L2CAP on forward-psm (0x1001), or RFCOMM
 * on forward-channel (23) for clients that have only RFCOMM (Windows, macOS). Each forwarded
 * connection runs on a data channel of its own, with the kernel's flow control, and data channels
 * are reused, never closed while the client runs: macOS takes another channel to the device down
 * when one closes. The control channel lasts as long as the client: when it closes, the client
 * ends, and the box closes the client's data channels. On it, the client asks:
 *
 *   open ID tcp|udp PORT [CH]	a connection to PORT on the box's localhost, on a new data
 *				channel, or on the idle one CH
 *
 * and the box answers "ok ID CH" (for a new channel, the PSM or RFCOMM channel it listens on for it
 * alone) or "no ID why". The other way round (btconsole -R), the client asks:
 *
 *   listen ID tcp PORT		listen on PORT on the box's localhost (1024 and up), for as long as
 *				this control channel lasts
 *
 * and the box answers "ok ID 0", or "no ID why" (the port is in use). For each connection there,
 * the box says "incoming CH PORT": CH a new data channel it listens on, or an idle one of this
 * client's. The client connects to its own localhost, then opens CH (a new one), or says
 * "accepted CH" (an idle one: the box waits for that before it sends), or says "refuse CH why".
 * The client opens every data channel either way. Either end then says, on the control channel:
 *
 *   end CH BYTES		I've sent BYTES on CH in this connection, and send no more
 *   reset CH			my side failed: stop sending (an end follows)
 *
 * Every PING_MS the box sends "ping" on each control channel, and the client answers "pong". A
 * control channel that says nothing for DEAD_MS is closed, with its data channels: a client can end
 * without its channels closing (macOS keeps them open after the process has gone).
 *
 * The count makes the end exact although the two channels don't keep order between them: the
 * receiver reads up to that byte. When both ends have ended, the channel is idle. A data channel
 * carries TCP's bytes as they are, and UDP's datagrams each behind its length (2 bytes, big
 * endian).
 *
 * The box connects to its own localhost only (127.0.0.1, then ::1 for TCP), and only to a port the
 * device's line in the access list grants with forward= (access.c); sc and mitm on that line apply.
 * It listens for -R on its localhost only, on ports 1024 and up, for any bonded device: what is
 * reached is the client's, and the client asked for it. The client connects to its own localhost
 * only. Only bonded devices get a control channel, and a data channel only from the device it was
 * opened for.
 *
 * Both ends relay through queues and never block. Toward the channel: for TCP, a full queue stops
 * reading the socket (TCP's own flow control does the rest); for UDP the oldest datagram that
 * hasn't started going out is dropped. From the channel: in ERTM, and over RFCOMM, the channel has
 * flow control of its own, so a full queue stops reading it; in basic mode (no flow control: what
 * the kernel can't hand to a reader is lost) the relay reads on, up to Q_HARD, then gives up.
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
#include "adapter.h"
#include "bt.h"
#include "daemon.h"
#include "ev.h"
#include "forward.h"
#include "link.h"
#include "own.h"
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
#ifndef BT_SNDMTU
#define BT_SNDMTU	12
#define BT_RCVMTU	13
#endif
#define FWD_MAX		128		/* data channels at once, at either end */
#define CTL_MAX		16		/* the box: control channels at once */
#define Q_MAX		(256 * 1024)	/* a queue's bytes, before reading stops (or UDP drops) */
#define Q_HARD		(4 << 20)	/* from a basic-mode channel: the most we hold */
#define LINE_MAX	128
#define PING_MS		15000		/* the box's "ping" on each control channel */
#define DEAD_MS		40000		/* a control channel this long silent is gone */
#define RC_SNDBUF	(16 * 1024)	/* an RFCOMM data channel's send buffer, on the box */
#define REQ_MS		10000		/* for an answer, and for a new data channel to come */
#define UDP_IDLE_MS	(5 * 60 * 1000)
#define RL_MAX		32		/* the box: -R listeners at once */

struct queue {
	uint8_t *b;
	size_t len, cap;
	size_t head_left;	/* UDP frames: bytes left of the frame at the front, 0: one starts there */
};

/*
 * A data channel, and the connection it carries, if any. accept: the box waits for a new channel;
 * asked: the client waits for the box's answer; connecting: the client's new channel is on its way;
 * relay: a connection; idle: none, the channel waits for the next.
 */
enum state { S_ACCEPT, S_ASKED, S_CONNECTING, S_RELAY, S_IDLE };
static const char *const state_names[] = { "accept", "asked", "connecting", "relay", "idle" };

struct listener {		/* the client's, on 127.0.0.1 */
	int fd;
	struct forward_spec spec;
};

struct ctl {			/* a control channel */
	int used, fd, rfcomm, le, counted;
	int dead;		/* it said something that isn't ours: close it */
	bdaddr_t la, ra;	/* the box: its adapter, the device */
	char peer[18];
	char line[LINE_MAX];
	size_t linelen;
	long started, heard;	/* heard: its last line */
};

struct fwd {
	int used;
	enum state st;
	int server;		/* the box's end */
	struct ctl *ctl;	/* the box: the control channel that last spoke of it */
	int num;		/* the channel's PSM, or RFCOMM channel; 0 while there is none */
	int counted;		/* the box: in the peer table */
	int bt, acc;		/* acc: the box's listener, held while the channel lives (its number taken) */
	int ertm, rfcomm, le;	/* le: an LE credit-based channel (flow control, as ERTM) */
	unsigned omtu;
	char peer[18];		/* the box: the device; the client: the box */
	bdaddr_t ra;		/* the box: the device */
	long started;
	/* the connection */
	unsigned id;		/* the client's, for the answer */
	int net;		/* the TCP socket, or the box's UDP socket; -1 for the client's UDP */
	int udp, port;		/* the target; for -R, the box's port */
	int rev;		/* -R: the connection came in at the box */
	struct listener *l;	/* the client's */
	struct sockaddr_in src;	/* the client's UDP: the local program's address */
	struct queue to_bt, to_net;
	unsigned long long sent, rcvd, peer_total;
	int net_eof;		/* nothing more from the local side: our end is due once to_bt is out */
	int end_sent, peer_end, shut, discard;
	int peer_reset;		/* the other end said "reset": it needn't hear one back */
	unsigned timer;
	long since, last;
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

/* ---- channels ---- */

static struct fwd *fwd_new(void)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (!fw[i].used) {
			memset(&fw[i], 0, sizeof(fw[i]));
			fw[i].used = 1;
			fw[i].bt = fw[i].net = fw[i].acc = -1;
			fw[i].started = fw[i].since = fw[i].last = now_ms();
			return &fw[i];
		}
	return NULL;
}

static int fwd_count(enum state st)
{
	int i, n = 0;

	for (i = 0; i < FWD_MAX; i++)
		n += fw[i].used && (st == (enum state)-1 || fw[i].st == st);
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

/* The connection is over (or never was): the channel waits for the next. */
static void conn_clear(struct fwd *c)
{
	ev_cancel(c->timer);
	c->timer = 0;
	if (c->net >= 0) {
		ev_del(c->net);
		close(c->net);
	}
	if (c->dropped)
		note(c, "%lu datagram%s dropped (the channel was slower than they came)", c->dropped,
		     c->dropped == 1 ? "" : "s");
	q_free(&c->to_bt);
	q_free(&c->to_net);
	c->net = -1;
	c->l = NULL;
	c->id = 0;
	c->rev = 0;
	c->sent = c->rcvd = c->peer_total = 0;
	c->net_eof = c->end_sent = c->peer_end = c->shut = c->discard = c->peer_reset = 0;
	c->dropped = 0;
	c->since = c->last = now_ms();
}

/* The channel goes, and its connection with it. */
static void fwd_close(struct fwd *c)
{
	conn_clear(c);
	if (c->bt >= 0) {
		ev_del(c->bt);
		close(c->bt);
	}
	if (c->acc >= 0) {
		ev_del(c->acc);
		close(c->acc);
	}
	if (c->counted)
		peers_forward_closed(c->peer, c->le);
	c->used = 0;
}

static void get_options(struct fwd *c)
{
	struct l2cap_options o;
	socklen_t len = sizeof(o);

	if (c->rfcomm) {	/* a stream with flow control: write what we have, the kernel splits it */
		int sndbuf = RC_SNDBUF;

		/* the device's channels share one link: a short queue each, so one doesn't hold up the rest */
		setsockopt(c->bt, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
		c->ertm = 1;
		c->omtu = FWD_IMTU;
		return;
	}
	if (c->le) {		/* credit-based: flow control; each write one SDU, at most the far end's MTU */
		uint16_t mtu = 0;
		socklen_t ml = sizeof(mtu);

		c->ertm = 1;
		if (getsockopt(c->bt, SOL_BLUETOOTH, BT_SNDMTU, &mtu, &ml) == 0)
			c->omtu = mtu;
	} else {
		memset(&o, 0, sizeof(o));
		if (getsockopt(c->bt, SOL_L2CAP, L2CAP_OPTIONS, &o, &len) == 0) {
			c->omtu = o.omtu;
			c->ertm = o.mode == L2CAP_MODE_ERTM;
		}
	}
	if (c->omtu < 48)
		c->omtu = 672;
}

/* The MTU to receive. Over LE, BT_RCVMTU, once the socket is bound as an LE one (before that the kernel
 * refuses it, and the channel keeps 672 bytes and 3 credits: one SDU in flight). It sets the credits we
 * give too, about one per MPS-sized piece of it. */
static void ask_imtu(int fd, int le)
{
	struct l2cap_options o;
	socklen_t len = sizeof(o);

	if (le) {
		uint16_t mtu = FWD_IMTU;

		setsockopt(fd, SOL_BLUETOOTH, BT_RCVMTU, &mtu, sizeof(mtu));
		return;
	}
	if (getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &len) == 0) {
		o.imtu = FWD_IMTU;
		setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, len);
	}
}

/* ---- the control channel's lines ---- */

/* Read lines from a control channel, calling fn for each. -1 when it has closed. */
static int ctl_read(struct ctl *k, void (*fn)(struct ctl *k, const char *line))
{
	ssize_t n = recv(k->fd, iobuf, sizeof(iobuf), MSG_DONTWAIT);
	ssize_t i;

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (n <= 0)
		return -1;
	for (i = 0; i < n; i++) {
		if (iobuf[i] == '\n') {
			if (k->linelen && k->line[k->linelen - 1] == '\r')
				k->linelen--;
			k->line[k->linelen] = 0;
			k->linelen = 0;
			k->heard = now_ms();
			fn(k, k->line);
			if (k->dead)
				return -1;
		} else if (k->linelen < sizeof(k->line) - 1) {
			k->line[k->linelen++] = iobuf[i];
		} else {
			return -1;	/* a line that long isn't ours */
		}
	}
	return 0;
}

/* A line on a control channel; they are short, and the kernel has room for them. */
static void ctl_send(struct ctl *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ctl_send(struct ctl *k, const char *fmt, ...)
{
	char line[LINE_MAX + 200];
	va_list ap;
	int n;

	if (!k || k->fd < 0)
		return;
	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	send(k->fd, line, n, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static struct ctl *ctl_of(struct fwd *c);
static void conn_done(struct fwd *c);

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

/* The local end is gone, or failed: tell the other end to stop, and end ours. */
static void conn_reset(struct fwd *c)
{
	if (c->net >= 0) {
		ev_del(c->net);
		close(c->net);
		c->net = -1;
	}
	q_free(&c->to_net);
	q_free(&c->to_bt);
	if (!c->discard && c->st == S_RELAY)
		ctl_send(ctl_of(c), "reset %d", c->num);
	c->discard = 1;
	c->net_eof = 1;
}

static void bt_read(struct fwd *c)
{
	ssize_t n = recv(c->bt, iobuf, sizeof(iobuf), MSG_DONTWAIT);

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0) {
		if (c->st == S_RELAY)
			note(c, "the channel closed");
		fwd_close(c);
		return;
	}
	if (c->st != S_RELAY || (c->peer_end && c->rcvd + n > c->peer_total)) {
		/* bytes no connection is waiting for: the two ends don't agree on this channel */
		if (is_server)
			logmsg("%s: forward: channel %d: %zd bytes out of turn: closed", c->peer, c->num, n);
		else
			say_client("channel %d: %zd bytes out of turn: closed", c->num, n);
		fwd_close(c);
		return;
	}
	c->rcvd += n;
	c->last = now_ms();
	if (c->discard)
		return;
	if (q_push(&c->to_net, iobuf, n) < 0 || c->to_net.len > Q_HARD) {
		note(c, "more came over the channel than could be passed on: given up");
		conn_reset(c);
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
			if (errno != EAGAIN && errno != EINTR) {
				note(c, "the channel failed: %s", strerror(errno));
				fwd_close(c);
			}
			return;
		}
		c->sent += w;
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
	if (n < 0) {
		/* The local connection failed (a reset): it ends as at its end, and what came from it
		 * before still goes, as ssh does. What comes for it now has nowhere to go. No "reset":
		 * that would have the other end drop what it hasn't passed on yet. */
		ev_del(c->net);
		close(c->net);
		c->net = -1;
		q_free(&c->to_net);
		c->discard = 1;
		c->net_eof = 1;
		return;
	}
	if (n == 0) {
		c->net_eof = 1;
		return;
	}
	if (q_push(&c->to_bt, iobuf, n) < 0)
		conn_reset(c);
}

static void net_write(struct fwd *c)
{
	while (c->to_net.len && c->net >= 0) {
		ssize_t w = send(c->net, c->to_net.b, c->to_net.len, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (w < 0) {
			if (errno != EAGAIN && errno != EINTR)
				conn_reset(c);	/* the local program went: the other end stops */
			return;
		}
		q_consume(&c->to_net, w, 0);
	}
}

/*
 * Where the connection stands, after any event: our end when the local side has finished and all
 * of it went out; the local socket's write side shut once the other end's bytes are all through;
 * done when both ends are.
 */
static void progress(struct fwd *c)
{
	if (c->st != S_RELAY)
		return;
	if (c->net_eof && !c->to_bt.len && !c->end_sent) {
		c->end_sent = 1;
		ctl_send(ctl_of(c), "end %d %llu", c->num, c->sent);
	}
	if (c->peer_end && c->rcvd == c->peer_total && !c->to_net.len) {
		if (!c->udp && !c->shut && c->net >= 0)
			shutdown(c->net, SHUT_WR);
		c->shut = 1;
		if (c->udp)
			c->net_eof = 1;	/* UDP has no end of its own: the other end's ends it */
		if (c->net_eof && !c->to_bt.len && !c->end_sent) {
			c->end_sent = 1;
			ctl_send(ctl_of(c), "end %d %llu", c->num, c->sent);
		}
	}
	if (c->end_sent && c->peer_end && c->rcvd == c->peer_total && !c->to_net.len)
		conn_done(c);
}

/* After any event: what to wait for next. */
static void update(struct fwd *c)
{
	short be = 0, ne = 0;

	if (!c->used)
		return;
	progress(c);
	if (!c->used)
		return;
	if (c->st == S_RELAY) {
		if (c->discard || c->udp || !c->ertm || c->to_net.len < Q_MAX)
			be |= POLLIN;
		if (c->to_bt.len)
			be |= POLLOUT;
		if (c->net >= 0 && !c->net_eof && (c->udp || c->to_bt.len < Q_MAX))
			ne |= POLLIN;
		if (c->net >= 0 && !c->udp && c->to_net.len)
			ne |= POLLOUT;
	} else if (c->st == S_CONNECTING) {
		be = POLLOUT;
	} else if (c->st == S_IDLE) {
		be = POLLIN;	/* nothing should come: a close, or an error */
	}	/* asked, on a channel of ours: the box's first bytes may beat its "ok": they wait */
	if (c->bt >= 0)
		ev_set_events(c->bt, be);
	if (c->net >= 0)
		ev_set_events(c->net, ne);
}

static void on_bt(int fd, short revents, void *ud)
{
	struct fwd *c = ud;

	if (revents & POLLOUT)
		bt_write(c);
	if (c->used && (revents & (POLLIN | POLLHUP | POLLERR)))
		bt_read(c);
	if (c->used && c->to_net.len && !c->udp)
		net_write(c);
	update(c);
}

static void on_net(int fd, short revents, void *ud)
{
	struct fwd *c = ud;

	if (c->st != S_RELAY) {		/* watched for nothing yet: only a hangup gets here */
		conn_reset(c);
		update(c);
		return;
	}
	if (revents & POLLOUT)
		net_write(c);
	if (c->net >= 0 && (revents & (POLLIN | POLLHUP | POLLERR)))
		net_read(c);
	if (c->to_bt.len)
		bt_write(c);
	update(c);
}

/*
 * "end CH BYTES" and "reset CH", from the other end. They can come before the data channel is
 * ours: the control channel is another socket, and its line can be read first (the box's service
 * closed as soon as it was reached). They count then too, and relay_start() acts on them. Only an
 * idle channel has no connection for them to be about.
 */
static void peer_end(struct fwd *c, unsigned long long total)
{
	if (c->st == S_IDLE || c->peer_end)
		return;
	if (total < c->rcvd) {
		note(c, "the other end counts %llu bytes, %llu came: closed", total, c->rcvd);
		fwd_close(c);
		return;
	}
	c->peer_end = 1;
	c->peer_total = total;
	update(c);
}

static void peer_reset(struct fwd *c)
{
	if (c->st == S_IDLE)
		return;
	c->peer_reset = 1;
	if (c->net >= 0) {
		ev_del(c->net);
		close(c->net);
		c->net = -1;
	}
	q_free(&c->to_bt);	/* what hasn't gone out, needn't */
	q_free(&c->to_net);
	c->discard = 1;
	c->net_eof = 1;
	update(c);
}

/* ---- the box ---- */

static int lsk = -1, lsk_rc = -1, lsk_le = -1, listening_channel;
static unsigned listening_psm, listening_le_psm;
static struct ctl ctls[CTL_MAX];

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

/* The adapter's and the device's address of a connected socket, L2CAP or RFCOMM. */
static int bt_addrs(int sk, int rfcomm, bdaddr_t *local, bdaddr_t *peer)
{
	union { struct sockaddr_l2 l2; struct sockaddr_rc rc; } l, r;
	socklen_t ll = sizeof(l), rl = sizeof(r);

	if (getsockname(sk, (struct sockaddr *)&l, &ll) < 0 || getpeername(sk, (struct sockaddr *)&r, &rl) < 0)
		return -1;
	*local = rfcomm ? l.rc.rc_bdaddr : l.l2.l2_bdaddr;
	*peer = rfcomm ? r.rc.rc_bdaddr : r.l2.l2_bdaddr;
	return 0;
}

/* Where the box's listeners bind: the adapter --adapter names by address, else every one. A data
 * listener binds there too, so that the kernel, picking its PSM or channel, skips ours. */
static bdaddr_t bind_addr(void)
{
	return opt.sel.name && opt.sel.by_addr ? opt.sel.addr : bt_addr_any;
}

/* Where the box's LE listeners bind, as the console's LE channel does (ble.c): our own backend's
 * adapter; under bluetoothd the one --adapter names, or every one. */
static bdaddr_t le_bind_addr(void)
{
	bdaddr_t a = bt_addr_any;

	if (backend == BACKEND_OWN)
		return own_addr;
	if (opt.sel.name && opt.sel.by_addr)
		return opt.sel.addr;
	if (opt.sel.name)
		index_address(opt.sel.index, &a);
	return a;
}

/* A listener for one data channel, on the next free PSM (or RFCOMM channel), in turn: a number just
 * given up isn't handed out again at once, while the device may still be closing its channel there
 * (an RFCOMM channel takes one connection per device). Its fd, and the number in *num. */
static int data_listener(int rfcomm, int le, int *num)
{
	static int next_ch = 1, next_psm = DEFAULT_FORWARD_PSM + 2, next_le = 0x80;
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int tries, fd = -1;

	for (tries = 0; tries < (rfcomm ? 30 : 128); tries++) {
		union { struct sockaddr_l2 l2; struct sockaddr_rc rc; } a;
		int n;

		if (rfcomm) {
			n = next_ch;
			next_ch = next_ch % 30 + 1;
			if (n == opt.channel || n == opt.forward_channel)
				continue;
		} else if (le) {	/* LE's dynamic PSMs: 0x80 to 0xff */
			n = next_le;
			next_le = next_le >= 0xff ? 0x80 : next_le + 1;
			if (n == opt.psm || n == opt.forward_le_psm)
				continue;
		} else {
			n = next_psm;
			next_psm = next_psm >= 0x10ff ? 0x1001 : next_psm + 2;
			if (n == opt.forward_psm)
				continue;
		}
		fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, rfcomm ? BTPROTO_RFCOMM : BTPROTO_L2CAP);
		if (fd < 0)
			return -1;
		memset(&a, 0, sizeof(a));
		if (rfcomm) {
			a.rc.rc_family = AF_BLUETOOTH;
			a.rc.rc_bdaddr = bind_addr();
			a.rc.rc_channel = n;
		} else {
			a.l2.l2_family = AF_BLUETOOTH;
			a.l2.l2_bdaddr = le ? le_bind_addr() : bind_addr();
			if (le)
				a.l2.l2_bdaddr_type = BDADDR_LE_PUBLIC;
			a.l2.l2_psm = htole16(n);
			if (!le)
				ask_imtu(fd, 0);
		}
		if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) == 0 &&
		    bind(fd, (struct sockaddr *)&a, rfcomm ? sizeof(a.rc) : sizeof(a.l2)) == 0 &&
		    (!le || (ask_imtu(fd, 1), 1)) && listen(fd, 1) == 0) {	/* accepted channels take it from here */
			*num = n;
			return fd;
		}
		close(fd);
		if (errno != EADDRINUSE)
			return -1;
	}
	errno = EADDRINUSE;
	return -1;
}

static void accept_timeout(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	note(c, "no data channel within %d s: closed", REQ_MS / 1000);
	fwd_close(c);
}

/* A connection on channel c starts at the box: relay. */
static void relay_start(struct fwd *c)
{
	c->st = S_RELAY;
	c->since = c->last = now_ms();
	if (c->net >= 0)
		ev_add(c->net, 0, on_net, c);
	if (c->discard && !c->peer_reset)	/* the local side went while the channel came: the other end stops */
		ctl_send(ctl_of(c), "reset %d", c->num);
	if (c->udp)
		udp_out(c);
	update(c);
}

/* A new data channel, from the device that asked for it. */
static void on_data_accept(int fd, short revents, void *ud)
{
	struct fwd *c = ud;
	bdaddr_t la, ra;
	char who[18] = "?";
	int sk = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

	if (sk < 0)
		return;
	if (c->bt >= 0) {	/* it has its channel: the listener only keeps the number taken */
		close(sk);
		return;
	}
	if (bt_addrs(sk, c->rfcomm, &la, &ra) < 0 || bacmp(&ra, &c->ra)) {
		ba2str(&ra, who);
		note(c, "a data channel from %s, not from the device that asked: refused", who);
		close(sk);
		return;
	}
	ev_cancel(c->timer);
	c->timer = 0;
	c->bt = sk;
	get_options(c);
	ev_add(sk, 0, on_bt, c);
	if (c->rfcomm)
		note(c, "open on RFCOMM channel %d", c->num);
	else if (c->le)
		note(c, "open on LE PSM 0x%02x (%u-byte packets)", c->num, c->omtu);
	else
		note(c, "open on PSM 0x%04x (%s, %u-byte packets)", c->num, c->ertm ? "ERTM" : "basic mode", c->omtu);
	relay_start(c);
}

/* What the access list and the link allow for a connection to port, and the local socket: 0, or -1
 * (why). */
static int conn_open(struct fwd *c, struct ctl *k, int udp, int port, char *why, size_t len)
{
	struct access_rule r;
	struct link_info li = LINK_UNKNOWN;

	c->udp = udp;
	c->port = port;
	if (!access_forward(ACCESS_FILE, k->peer, udp, port, &r)) {
		snprintf(why, len, "%s", r.why);
		return -1;
	}
	li.le = k->le;
	link_kernel(-1, &k->la, &k->ra, &li);
	link_socket(k->fd, &li);
	link_keys(opt.storage, &k->la, &k->ra, &li);
	if (!access_link_ok(&r, &li, why, len))
		return -1;
	c->net = connect_local(udp, port, why, len);
	return c->net < 0 ? -1 : 0;
}

/* Control channel k's data channel num. */
static struct fwd *find_chan(struct ctl *k, int num)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].ctl == k && fw[i].num == num && fw[i].st != S_ACCEPT)
			return &fw[i];
	return NULL;
}

static struct ctl cc;		/* the client's control channel */

/* Where c's messages go: its control channel. */
static struct ctl *ctl_of(struct fwd *c)
{
	return c->server ? c->ctl : &cc;
}

static void rl_offer(struct ctl *k, int port, int sk, int idle_ok);

/* "open ID tcp|udp PORT [CH]": a connection, on a new channel or the idle channel CH. */
static void open_request(struct ctl *k, unsigned id, int udp, int port, int num)
{
	char why[320];
	struct fwd *c;

	if (num) {
		c = find_chan(k, num);
		if (c && c->st == S_ASKED && c->rev) {
			/*
			 * We offered CH to a -R connection just as the client asked for it: it will refuse
			 * ours ("busy"), and the open came first. The open has CH; the -R connection goes
			 * on a new channel, and the client's refusal finds nothing to refuse.
			 */
			int sk = c->net, rport = c->port;

			ev_del(sk);
			c->net = -1;
			conn_clear(c);
			c->st = S_IDLE;
			rl_offer(k, rport, sk, 0);
		}
		if (!c || c->st != S_IDLE) {
			ctl_send(k, "no %u channel %d %s", id, num, c ? "is busy" : "isn't there");
			return;
		}
		c->id = id;
		if (conn_open(c, k, udp, port, why, sizeof(why)) < 0) {
			note(c, "refused: %s", why);
			ctl_send(k, "no %u %.180s", id, why);
			conn_clear(c);
			return;
		}
		ctl_send(k, "ok %u %d", id, num);
		if (c->rfcomm)
			note(c, "open on RFCOMM channel %d again", c->num);
		else
			note(c, "open on %sPSM 0x%04x again", c->le ? "LE " : "", c->num);
		relay_start(c);
		return;
	}
	c = fwd_new();
	if (!c) {
		logmsg("%s: forward: refused: %d channels open", k->peer, FWD_MAX);
		ctl_send(k, "no %u %d channels open on the box", id, FWD_MAX);
		return;
	}
	c->server = 1;
	c->ctl = k;
	c->id = id;
	c->rfcomm = k->rfcomm;
	c->le = k->le;
	c->ra = k->ra;
	c->st = S_ACCEPT;
	snprintf(c->peer, sizeof(c->peer), "%s", k->peer);
	if (conn_open(c, k, udp, port, why, sizeof(why)) < 0 ||
	    peers_forward_open(c->peer, c->le, why, sizeof(why)) < 0)
		goto refuse;
	c->counted = 1;
	c->acc = data_listener(c->rfcomm, c->le, &c->num);
	if (c->acc < 0) {
		snprintf(why, sizeof(why), "no %s free on the box (%s)", c->rfcomm ? "RFCOMM channel" : c->le ? "LE PSM" : "PSM",
			 strerror(errno));
		goto refuse;
	}
	ev_add(c->acc, POLLIN, on_data_accept, c);
	ev_add(c->net, 0, on_net, c);
	c->timer = ev_after(REQ_MS, accept_timeout, c);
	if (c->rfcomm)
		ctl_send(k, "ok %u %d", id, c->num);
	else
		ctl_send(k, "ok %u 0x%04x", id, c->num);
	return;
refuse:
	note(c, "refused: %s", why);
	ctl_send(k, "no %u %.180s", id, why);
	fwd_close(c);
}

/* ---- the box: -R ---- */

struct rlisten {		/* a -R listener on the box's localhost, for one control channel */
	int used, fd4, fd6, port;
	struct ctl *k;
};
static struct rlisten rls[RL_MAX];

/* Control channel k's data channel num, in any state. */
static struct fwd *find_any(struct ctl *k, int num)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].ctl == k && fw[i].num == num)
			return &fw[i];
	return NULL;
}

static void incoming_timeout(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	note(c, "no answer from the client within %d s: closed", REQ_MS / 1000);
	if (c->st == S_ACCEPT) {
		fwd_close(c);
	} else {
		conn_clear(c);
		c->st = S_IDLE;
		update(c);
	}
}

/* Connection SK to -R port PORT: on to the client, on one of its idle channels (IDLE_OK) or a new one. */
static void rl_offer(struct ctl *k, int port, int sk, int idle_ok)
{
	struct fwd *c = NULL;
	char why[200];
	int i;

	for (i = 0; i < FWD_MAX && !c && idle_ok; i++)
		if (fw[i].used && fw[i].ctl == k && fw[i].st == S_IDLE)
			c = &fw[i];
	if (c) {
		c->rev = 1;
		c->udp = 0;
		c->port = port;
		c->net = sk;
		c->st = S_ASKED;	/* the channel isn't read until the client says "accepted" */
		ev_add(sk, 0, on_net, c);
		c->timer = ev_after(REQ_MS, incoming_timeout, c);
		ctl_send(k, "incoming %d %d", c->num, port);
		update(c);
		return;
	}
	if (!(c = fwd_new())) {
		logmsg("%s: forward: -R port %d: a connection refused: %d channels open", k->peer, port, FWD_MAX);
		close(sk);
		return;
	}
	c->server = 1;
	c->ctl = k;
	c->rev = 1;
	c->rfcomm = k->rfcomm;
	c->le = k->le;
	c->ra = k->ra;
	c->port = port;
	c->net = sk;
	c->st = S_ACCEPT;
	snprintf(c->peer, sizeof(c->peer), "%s", k->peer);
	if (peers_forward_open(c->peer, c->le, why, sizeof(why)) < 0) {
		note(c, "a connection refused: %s", why);
		fwd_close(c);
		return;
	}
	c->counted = 1;
	c->acc = data_listener(c->rfcomm, c->le, &c->num);
	if (c->acc < 0) {
		note(c, "a connection refused: no %s free on the box (%s)",
		     c->rfcomm ? "RFCOMM channel" : c->le ? "LE PSM" : "PSM", strerror(errno));
		fwd_close(c);
		return;
	}
	ev_add(c->acc, POLLIN, on_data_accept, c);
	ev_add(c->net, 0, on_net, c);
	c->timer = ev_after(REQ_MS, incoming_timeout, c);
	if (c->rfcomm)
		ctl_send(k, "incoming %d %d", c->num, port);
	else
		ctl_send(k, "incoming 0x%04x %d", c->num, port);
}

static void on_rl_accept(int fd, short revents, void *ud)
{
	struct rlisten *rl = ud;
	int sk = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

	if (sk >= 0)
		rl_offer(rl->k, rl->port, sk, 1);
}

static void rl_close(struct rlisten *rl)
{
	if (rl->fd4 >= 0) {
		ev_del(rl->fd4);
		close(rl->fd4);
	}
	if (rl->fd6 >= 0) {
		ev_del(rl->fd6);
		close(rl->fd6);
	}
	logmsg("%s: forward: localhost port %d/tcp closed (btconsole -R)", rl->k->peer, rl->port);
	rl->used = 0;
}

/* A listening socket on port at the loopback address of family fam: fd, or -1 (errno). */
static int loopback_listen(int fam, int port)
{
	struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	int one = 1, fd = socket(fam, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), e;

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));	/* past TIME_WAIT only: a listener still refuses */
	if (fam == AF_INET6)
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
	if (bind(fd, fam == AF_INET ? (struct sockaddr *)&a4 : (struct sockaddr *)&a6,
		 fam == AF_INET ? sizeof(a4) : sizeof(a6)) == 0 && listen(fd, 16) == 0)
		return fd;
	e = errno;
	close(fd);
	errno = e;
	return -1;
}

/* "listen ID tcp PORT" */
static void listen_request(struct ctl *k, unsigned id, int port)
{
	struct rlisten *rl = NULL;
	int i, e = 0;

	if (port < 1024) {
		ctl_send(k, "no %u port %d: only ports 1024 and up", id, port);
		return;
	}
	for (i = 0; i < RL_MAX && !rl; i++)
		if (!rls[i].used)
			rl = &rls[i];
	if (!rl) {
		ctl_send(k, "no %u %d -R ports open on the box already", id, RL_MAX);
		return;
	}
	rl->fd6 = -1;
	rl->fd4 = loopback_listen(AF_INET, port);
	if (rl->fd4 < 0) {
		e = errno;
	} else {
		/* no IPv6 is fine; ::1 taken by something else isn't: "localhost" may reach that first */
		rl->fd6 = loopback_listen(AF_INET6, port);
		if (rl->fd6 < 0 && errno == EADDRINUSE) {
			e = EADDRINUSE;
			close(rl->fd4);
		}
	}
	if (e) {
		logmsg("%s: forward: -R port %d: %s", k->peer, port, e == EADDRINUSE ? "in use on the box: refused" : strerror(e));
		if (e == EADDRINUSE)
			ctl_send(k, "no %u port %d is in use on the box", id, port);
		else
			ctl_send(k, "no %u port %d: %s", id, port, strerror(e));
		return;
	}
	rl->used = 1;
	rl->port = port;
	rl->k = k;
	ev_add(rl->fd4, POLLIN, on_rl_accept, rl);
	if (rl->fd6 >= 0)
		ev_add(rl->fd6, POLLIN, on_rl_accept, rl);
	logmsg("%s: forward: listening on localhost port %d/tcp for it (btconsole -R)", k->peer, port);
	ctl_send(k, "ok %u 0", id);
}

/* "accepted CH" and "refuse CH why", the client's answers to "incoming". */
static void incoming_answer(struct ctl *k, int num, const char *why)
{
	struct fwd *c = find_any(k, num);

	if (!c || !c->rev || (c->st != S_ASKED && c->st != S_ACCEPT))
		return;
	if (why) {
		if (c->st == S_ASKED && strstr(why, "is busy")) {
			/* idle here, not yet there (its end of the last connection still going): a new channel */
			int sk = c->net, port = c->port;

			ev_del(sk);
			c->net = -1;
			conn_clear(c);
			c->st = S_IDLE;
			update(c);
			rl_offer(k, port, sk, 0);
			return;
		}
		note(c, "the client refused it: %.120s", why);
		if (c->st == S_ACCEPT) {
			fwd_close(c);
			return;
		}
		conn_clear(c);
		c->st = S_IDLE;
		update(c);
		return;
	}
	if (c->st != S_ASKED)	/* a new channel starts when it comes */
		return;
	ev_cancel(c->timer);
	c->timer = 0;
	if (c->rfcomm)
		note(c, "open on RFCOMM channel %d again", c->num);
	else
		note(c, "open on %sPSM 0x%04x again", c->le ? "LE " : "", c->num);
	relay_start(c);
}

/* A line from a client. */
static void ctl_request(struct ctl *k, const char *line)
{
	char proto[8], extra;
	unsigned id;
	unsigned long long n;
	int port, num = 0, args;
	struct fwd *c;

	if (!strncmp(line, "open ", 5)) {
		args = sscanf(line, "open %u %7s %d %i %c", &id, proto, &port, &num, &extra);
		if ((args == 3 || args == 4) && port >= 1 && port <= 65535 && num >= 0 &&
		    (!strcmp(proto, "tcp") || !strcmp(proto, "udp"))) {
			open_request(k, id, !strcmp(proto, "udp"), port, args == 4 ? num : 0);
			return;
		}
	} else if (!strncmp(line, "listen ", 7)) {
		if (sscanf(line, "listen %u %7s %d %c", &id, proto, &port, &extra) == 3 && port >= 1 && port <= 65535) {
			if (strcmp(proto, "tcp"))
				ctl_send(k, "no %u -R is TCP only", id);
			else
				listen_request(k, id, port);
			return;
		}
	} else if (sscanf(line, "accepted %i %c", &num, &extra) == 1) {
		incoming_answer(k, num, NULL);
		return;
	} else if (!strncmp(line, "refuse ", 7) && sscanf(line, "refuse %i", &num) == 1) {
		const char *why = strchr(line + 7, ' ');

		incoming_answer(k, num, why ? why + 1 : "");
		return;
	} else if (sscanf(line, "end %i %llu %c", &num, &n, &extra) == 2) {
		if ((c = find_any(k, num)))
			peer_end(c, n);
		return;
	} else if (!strcmp(line, "pong")) {	/* the answer to our "ping": heard is all it's for */
		return;
	} else if (sscanf(line, "reset %i %c", &num, &extra) == 1) {
		if ((c = find_any(k, num)))
			peer_reset(c);
		return;
	}
	logmsg("%s: forward: a line that isn't ours (\"%.40s\"): closed", k->peer, line);
	k->dead = 1;
}

static void conn_done(struct fwd *c)
{
	if (c->server)
		note(c, "done after %ld s: %llu bytes in, %llu out", (now_ms() - c->since) / 1000, c->rcvd, c->sent);
	conn_clear(c);
	c->st = S_IDLE;
	update(c);
}

static void ctl_close(struct ctl *k)
{
	int i;

	for (i = 0; i < RL_MAX; i++)
		if (rls[i].used && rls[i].k == k)
			rl_close(&rls[i]);	/* its -R ports go with it */
	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].ctl == k)
			fwd_close(&fw[i]);	/* the client has ended: its data channels go with it */
	if (k->fd >= 0) {
		ev_del(k->fd);
		close(k->fd);
	}
	if (k->counted)
		peers_forward_closed(k->peer, k->le);
	k->used = 0;
}

static void on_ctl_server(int fd, short revents, void *ud)
{
	struct ctl *k = ud;

	if (ctl_read(k, ctl_request) < 0) {
		logmsg("%s: forward: control channel closed", k->peer);
		ctl_close(k);
	}
}

static void on_accept(int fd, short revents, void *ud)
{
	int rfcomm = fd == lsk_rc, le = fd == lsk_le, i;
	char why[200];
	bdaddr_t la, ra;
	struct ctl *k = NULL;
	char peer[18] = "?";
	int sk;

	sk = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (sk < 0) {
		if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
			logmsg("forward: accept: %s", strerror(errno));
		return;
	}
	if (bt_addrs(sk, rfcomm, &la, &ra) == 0)
		ba2str(&ra, peer);
	if (!strcmp(peer, "?") || !(le ? ble_bonded(&la, peer) : bonded(&la, &ra))) {
		logmsg("%s: forward: refused: not paired with this adapter (no stored %s key)", peer, le ? "LE" : "link");
		close(sk);
		return;
	}
	for (i = 0; i < CTL_MAX && !k; i++)
		if (!ctls[i].used)
			k = &ctls[i];
	if (!k || peers_forward_open(peer, le, why, sizeof(why)) < 0) {
		logmsg("%s: forward: refused: %s", peer, k ? why : "too many control channels");
		close(sk);
		return;
	}
	memset(k, 0, sizeof(*k));
	k->used = 1;
	k->counted = 1;
	k->fd = sk;
	k->rfcomm = rfcomm;
	k->le = le;
	k->la = la;
	k->ra = ra;
	k->started = k->heard = now_ms();
	snprintf(k->peer, sizeof(k->peer), "%s", peer);
	ev_add(sk, POLLIN, on_ctl_server, k);
	logmsg("%s: forward: control channel open (%s)", peer, rfcomm ? "RFCOMM" : le ? "LE" : "L2CAP");
}

static int listener_open(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(opt.forward_psm) };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	a.l2_bdaddr = bind_addr();
	if (fd < 0 || setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
	    bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
		logmsg("forward: L2CAP PSM 0x%04x: %s: no forwarding over L2CAP", opt.forward_psm, strerror(errno));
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

static void listener_close(void)
{
	if (lsk >= 0) {
		ev_del(lsk);
		close(lsk);
		lsk = -1;
	}
	listening_psm = 0;
}

static int listener_rc_open(void)
{
	struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_channel = opt.forward_channel };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_RFCOMM);

	a.rc_bdaddr = bind_addr();
	if (fd < 0 || setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
	    bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
		logmsg("forward: RFCOMM channel %d: %s: no forwarding over RFCOMM", opt.forward_channel, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	lsk_rc = fd;
	listening_channel = opt.forward_channel;
	ev_add(lsk_rc, POLLIN, on_accept, NULL);
	logmsg("forward: listening on RFCOMM channel %d, for the macOS and Windows clients", opt.forward_channel);
	return 0;
}

static void listener_rc_close(void)
{
	if (lsk_rc >= 0) {
		ev_del(lsk_rc);
		close(lsk_rc);
		lsk_rc = -1;
	}
	listening_channel = 0;
}

static int listener_le_open(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(opt.forward_le_psm),
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	a.l2_bdaddr = le_bind_addr();
	if (fd < 0 || setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
	    bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
		logmsg("forward: LE PSM 0x%02x: %s: no forwarding over LE", opt.forward_le_psm, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	lsk_le = fd;
	listening_le_psm = opt.forward_le_psm;
	ev_add(lsk_le, POLLIN, on_accept, NULL);
	logmsg("forward: listening on LE PSM 0x%02x", opt.forward_le_psm);
	return 0;
}

static void listener_le_close(void)
{
	if (lsk_le >= 0) {
		ev_del(lsk_le);
		close(lsk_le);
		lsk_le = -1;
	}
	listening_le_psm = 0;
}

/* "ping" on each control channel; one silent too long is gone. */
static unsigned ping_timer;

static void ping_tick(void *ud)
{
	long now = now_ms();
	int i;

	for (i = 0; i < CTL_MAX; i++) {
		struct ctl *k = &ctls[i];

		if (!k->used)
			continue;
		if (now - k->heard >= DEAD_MS) {
			logmsg("%s: forward: control channel silent for %ld s: closed", k->peer, (now - k->heard) / 1000);
			ctl_close(k);
		} else {
			ctl_send(k, "ping");
		}
	}
	ping_timer = ev_after(PING_MS, ping_tick, NULL);
}

int forward_start(void)
{
	is_server = 1;
	ping_timer = ev_after(PING_MS, ping_tick, NULL);
	if (opt.forward_channel)
		listener_rc_open();
	if (opt.forward_psm)
		listener_open();
	if (opt.forward_le_psm && opt.ble)
		listener_le_open();
	return 0;
}

void forward_stop(void)
{
	int i;

	ev_cancel(ping_timer);
	ping_timer = 0;
	for (i = 0; i < CTL_MAX; i++)
		if (ctls[i].used)
			ctl_close(&ctls[i]);
	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used)
			fwd_close(&fw[i]);
	listener_close();
	listener_rc_close();
	listener_le_close();
}

void forward_reload(const struct options *old, say_fn say, void *ud)
{
	if (opt.forward_channel != old->forward_channel) {
		listener_rc_close();
		if (!opt.forward_channel)
			say(ud, "forward: RFCOMM off (open forwards go on)");
		else if (listener_rc_open() < 0)
			say(ud, "forward: RFCOMM channel %d: failed, not listening", opt.forward_channel);
		else
			say(ud, "forward: listening on RFCOMM channel %d (open forwards go on)", opt.forward_channel);
	}
	if (opt.forward_psm != old->forward_psm) {
		listener_close();
		if (!opt.forward_psm)
			say(ud, "forward: L2CAP off (open forwards go on)");
		else if (listener_open() < 0)
			say(ud, "forward: PSM 0x%04x: failed, not listening", opt.forward_psm);
		else
			say(ud, "forward: listening on PSM 0x%04x (open forwards go on)", opt.forward_psm);
	}
	if (opt.forward_le_psm != old->forward_le_psm || opt.ble != old->ble) {
		listener_le_close();
		if (!opt.forward_le_psm || !opt.ble)
			say(ud, "forward: LE off (open forwards go on)");
		else if (listener_le_open() < 0)
			say(ud, "forward: LE PSM 0x%02x: failed, not listening", opt.forward_le_psm);
		else
			say(ud, "forward: listening on LE PSM 0x%02x (open forwards go on)", opt.forward_le_psm);
	}
}

void forward_status(say_fn say, void *ud)
{
	long now = now_ms();
	int i;

	if (lsk < 0 && lsk_rc < 0 && lsk_le < 0 && !fwd_count(-1)) {	/* no control channels either */
		say(ud, "forward off");
		return;
	}
	say(ud, "forward psm=0x%04x channel=%d le-psm=0x%02x channels=%d open=%d", listening_psm, listening_channel,
	    listening_le_psm, fwd_count(-1), fwd_count(S_RELAY));
	for (i = 0; i < CTL_MAX; i++)
		if (ctls[i].used)
			say(ud, "forward control peer=%s via=%s age=%lds", ctls[i].peer,
			    ctls[i].rfcomm ? "rfcomm" : ctls[i].le ? "le" : "l2cap",
			    (now - ctls[i].started) / 1000);
	for (i = 0; i < RL_MAX; i++)
		if (rls[i].used)
			say(ud, "forward listen peer=%s port=%d/tcp", rls[i].k->peer, rls[i].port);
	for (i = 0; i < FWD_MAX; i++) {
		const struct fwd *c = &fw[i];

		if (!c->used)
			continue;
		if (c->st != S_RELAY)
			say(ud, "forward peer=%s %s=%d state=%s age=%lds", c->peer,
			    c->rfcomm ? "channel" : c->le ? "le-psm" : "psm", c->num,
			    state_names[c->st], (now - c->started) / 1000);
		else
			say(ud, "forward peer=%s %s=%d state=relay port=%d/%s%s mode=%s in=%llu out=%llu queued=%zu/%zu "
			    "for=%lds dropped=%lu", c->peer, c->rfcomm ? "channel" : c->le ? "le-psm" : "psm", c->num, c->port,
			    c->udp ? "udp" : "tcp", c->rev ? " reverse" : "", c->rfcomm ? "rfcomm" : c->le ? "le" : c->ertm ? "ertm" : "basic", c->rcvd, c->sent,
			    c->to_bt.len, c->to_net.len, (now - c->since) / 1000, c->dropped);
	}
}

/* ---- the client ---- */

static struct listener ls[16];
static int nls;
static struct rev {		/* -R: what the box listens on for us */
	struct forward_spec spec;
	unsigned id;
	int up;
} rv[16];
static int nrv;
static struct sockaddr_l2 box;	/* its address; the PSM is the control channel's */
static bdaddr_t client_src;
static const char *box_name;
static int cc_up;
static int client_le;		/* over LE, as the console: box's address is an LE one */

static void cc_open(void);

static struct {
	int set, le;
	unsigned psm;
	char address[18], src[18];
} alt;

void forward_fallback(const char *address, int le, const char *src, unsigned psm)
{
	alt.set = 1;
	alt.le = le;
	alt.psm = psm;
	snprintf(alt.address, sizeof(alt.address), "%s", address);
	snprintf(alt.src, sizeof(alt.src), "%s", src ? src : "");
}

/* The control channel to the box, at ADDRESS (LE 0: classic; 1, 2: LE public, random) PSM, from SRC
 * (NULL: any adapter) */
static int cc_target(const char *address, int le, const char *src, unsigned psm)
{
	client_le = le != 0;
	memset(&box, 0, sizeof(box));
	box.l2_family = AF_BLUETOOTH;
	box.l2_psm = htole16(psm);
	box.l2_bdaddr_type = le == 2 ? BDADDR_LE_RANDOM : le ? BDADDR_LE_PUBLIC : 0;
	if (str2ba(address, &box.l2_bdaddr) < 0)
		return -1;
	client_src = bt_addr_any;
	if (src && *src && str2ba(src, &client_src) < 0)
		return -1;
	return 0;
}

/* next to a console (not -N): the terminal is raw, and losing the box ends only the forwards */
static int with_console;
static unsigned next_id;

static void say_client(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "[btconsole] ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputs(with_console ? "\r\n" : "\n", stderr);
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
	/* LOCAL 0: a free port, which the client says once it's up; "0" alone isn't a REMOTE */
	if (a < 0 || a > 65535 || b < 1 || b > 65535 || !(s[0] >= '0' && s[0] <= '9'))
		return -1;
	f->local = a;
	f->remote = b;
	return 0;
}

int forward_parse_reverse(const char *s, struct forward_spec *f)
{
	char *end;
	long a, b;

	memset(f, 0, sizeof(*f));
	if (!(s[0] >= '0' && s[0] <= '9'))
		return -1;
	a = strtol(s, &end, 10);
	b = a;
	if (*end == ':')
		b = strtol(end + 1, &end, 10);
	if ((*end && strcmp(end, "/tcp")) || a < 1024 || a > 65535 || b < 1 || b > 65535)
		return -1;
	f->remote = a;
	f->local = b;
	return 0;
}

void forward_reverse(const struct forward_spec *f, int n)
{
	for (nrv = 0; nrv < n && nrv < (int)(sizeof(rv) / sizeof(rv[0])); nrv++) {
		rv[nrv].spec = f[nrv];
		rv[nrv].up = 0;
	}
}

/* An L2CAP socket to the box on psm, connecting. fd, or -1. */

static int bt_connect(unsigned psm, int imtu)
{
	struct sockaddr_l2 local = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = client_src,
				     .l2_bdaddr_type = client_le ? BDADDR_LE_PUBLIC : 0 };
	struct sockaddr_l2 to = box;
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
	if (imtu && !client_le)
		ask_imtu(fd, 0);
	to.l2_psm = htole16(psm);
	/* over LE always bound (to any adapter, if none was named): the MTU is set only on an LE socket */
	if (((client_le || bacmp(&client_src, &bt_addr_any)) && bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) ||
	    (imtu && client_le && (ask_imtu(fd, 1), 0)) ||
	    (connect(fd, (struct sockaddr *)&to, sizeof(to)) < 0 && errno != EINPROGRESS)) {
		int e = errno;

		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static const char *why_unreachable(int err)
{
	return err == EHOSTDOWN || err == ETIMEDOUT ? " (out of range, or it isn't connectable)" :
	       err == ECONNREFUSED ? " (it doesn't forward: btconsole serve too old, or forward-psm 0)" :
	       err == EACCES || err == ECONNRESET ? " (pair the devices first)" : "";
}

static void udp_idle(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	if (c->st == S_RELAY && now_ms() - c->last >= UDP_IDLE_MS) {
		c->net_eof = 1;		/* our end; the box answers with its own */
		update(c);
		return;
	}
	c->timer = ev_after(60000, udp_idle, c);
}

/* The client's connection on c starts: the channel is there and the box said ok. */
static void client_relay(struct fwd *c)
{
	ev_cancel(c->timer);
	c->timer = 0;
	c->st = S_RELAY;
	c->since = c->last = now_ms();
	if (c->discard)		/* the local side went while we waited */
		ctl_send(&cc, "reset %d", c->num);
	if (c->udp)
		c->timer = ev_after(60000, udp_idle, c);
	if (c->to_bt.len)
		bt_write(c);
	update(c);
}

/* A new data channel: connected, or not. */
static void on_data_connect(int fd, short revents, void *ud)
{
	struct fwd *c = ud;
	int err = 0;
	socklen_t len = sizeof(err);

	if (c->st != S_CONNECTING) {
		on_bt(fd, revents, ud);
		return;
	}
	getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
	if (err) {
		note(c, "the data channel didn't open: %s", strerror(err));
		if (c->rev)
			ctl_send(&cc, "refuse %d the data channel didn't open", c->num);
		fwd_close(c);
		return;
	}
	get_options(c);
	client_relay(c);
}

static void answer_timeout(void *ud)
{
	struct fwd *c = ud;

	c->timer = 0;
	if (c->st == S_CONNECTING)
		note(c, "the data channel didn't open within %d s", REQ_MS / 1000);
	else
		note(c, "no answer from %s within %d s", box_name, REQ_MS / 1000);
	fwd_close(c);
}

static void ask(struct fwd *c)
{
	if (c->num)
		ctl_send(&cc, "open %u %s %d 0x%04x", c->id, c->udp ? "udp" : "tcp", c->port, c->num);
	else
		ctl_send(&cc, "open %u %s %d", c->id, c->udp ? "udp" : "tcp", c->port);
	ev_cancel(c->timer);
	c->timer = ev_after(REQ_MS, answer_timeout, c);
}

static struct fwd *chan_by_num(int num)
{
	int i;

	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].num == num && fw[i].bt >= 0)
			return &fw[i];
	return NULL;
}

/* "incoming CH PORT": a connection to the box's -R port; to our localhost, on channel CH. */
static void incoming(int num, int port)
{
	struct forward_spec *f = NULL;
	struct fwd *c;
	char why[200];
	int i, sk;

	for (i = 0; i < nrv && !f; i++)
		if (rv[i].up && rv[i].spec.remote == port)
			f = &rv[i].spec;
	if (!f) {
		ctl_send(&cc, "refuse %d port %d wasn't asked for", num, port);
		return;
	}
	sk = connect_local(0, f->local, why, sizeof(why));
	if (sk < 0) {
		say_client("-R %d: %s", port, why);
		ctl_send(&cc, "refuse %d %s", num, why);
		return;
	}
	if ((c = chan_by_num(num))) {	/* one of ours, idle */
		if (c->st != S_IDLE) {
			close(sk);
			ctl_send(&cc, "refuse %d channel %d is busy", num, num);
			return;
		}
		c->rev = 1;
		c->udp = 0;
		c->port = port;
		c->net = sk;
		ev_add(sk, 0, on_net, c);
		ctl_send(&cc, "accepted %d", num);
		client_relay(c);
		return;
	}
	if (!(c = fwd_new())) {
		close(sk);
		ctl_send(&cc, "refuse %d %d channels open already", num, FWD_MAX);
		return;
	}
	c->rev = 1;
	c->le = client_le;
	c->port = port;
	c->num = num;
	c->net = sk;
	snprintf(c->peer, sizeof(c->peer), "%s", box_name);
	ev_add(sk, 0, on_net, c);
	c->bt = bt_connect(num, 1);
	if (c->bt < 0) {
		note(c, "the data channel didn't open: %s", strerror(errno));
		ctl_send(&cc, "refuse %d the data channel didn't open", num);
		fwd_close(c);
		return;
	}
	c->st = S_CONNECTING;
	c->timer = ev_after(REQ_MS, answer_timeout, c);
	ev_add(c->bt, POLLOUT, on_data_connect, c);
}

/* A line from the box. */
static void ctl_answer(struct ctl *k, const char *line)
{
	unsigned id;
	unsigned long long n;
	int i, num = 0, off = 0;
	struct fwd *c = NULL;

	if (!strcmp(line, "ping")) {
		ctl_send(&cc, "pong");
		return;
	}
	if (sscanf(line, "end %i %llu", &num, &n) == 2) {
		if ((c = chan_by_num(num)))
			peer_end(c, n);
		return;
	}
	if (sscanf(line, "reset %i", &num) == 1) {
		if ((c = chan_by_num(num)))
			peer_reset(c);
		return;
	}
	if (sscanf(line, "incoming %i %d", &num, &i) == 2) {
		incoming(num, i);
		return;
	}
	if (sscanf(line, "ok %u %i", &id, &num) != 2 && sscanf(line, "no %u %n", &id, &off) != 1)
		return;
	for (i = 0; i < nrv; i++)
		if (rv[i].id == id && !rv[i].up) {
			if (line[0] == 'n') {	/* the connection fails: what -R asked for isn't there */
				say_client("-R %d:%d: %s refused it: %s", rv[i].spec.remote, rv[i].spec.local, box_name, line + off);
				exit(1);
			}
			rv[i].up = 1;
			say_client("%s port %d/tcp -> 127.0.0.1:%d here", box_name, rv[i].spec.remote, rv[i].spec.local);
			return;
		}
	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used && fw[i].st == S_ASKED && fw[i].id == id)
			c = &fw[i];
	if (!c)
		return;
	if (line[0] == 'n') {
		note(c, "%s refused it: %s", box_name, line + off);
		if (c->bt >= 0) {		/* a channel we had: it waits for the next */
			conn_clear(c);
			c->st = S_IDLE;
			update(c);
		} else {
			fwd_close(c);
		}
		return;
	}
	if (c->bt >= 0) {
		client_relay(c);
		return;
	}
	c->num = num;
	c->bt = bt_connect(num, 1);
	if (c->bt < 0) {
		note(c, "the data channel didn't open: %s", strerror(errno));
		fwd_close(c);
		return;
	}
	c->st = S_CONNECTING;
	ev_cancel(c->timer);
	c->timer = ev_after(REQ_MS, answer_timeout, c);
	ev_add(c->bt, POLLOUT, on_data_connect, c);
}

/* The control channel went, or never came: the client ends (the box closes our data channels). */
/* The control channel is gone: -N ends; next to a console, only the forwards do. */
static void cc_down(const char *why)
{
	int i;

	if (!cc_up && !with_console && alt.set) {	/* -N: never came up this way; the other, quietly */
		alt.set = 0;
		if (client_verbose >= 2)
			say_client("control channel to %s over %s: %s; trying %s", box_name, client_le ? "LE" : "classic",
				   why, alt.le ? "LE" : "classic");
		if (cc.fd >= 0) {
			ev_del(cc.fd);
			close(cc.fd);
		}
		cc.fd = -1;
		if (cc_target(alt.address, alt.le, alt.src, alt.psm) == 0) {
			for (i = 0; i < FWD_MAX; i++)	/* asked for meanwhile: over the new way */
				if (fw[i].used && fw[i].st == S_ASKED)
					fw[i].le = client_le;
			cc_open();
			return;
		}
	}
	say_client("control channel to %s: %s%s", box_name, why, with_console ? "; forwarding stopped" : "");
	for (i = 0; i < nrv; i++)
		if (!rv[i].up) {	/* what -R asked for never came */
			if (cc_up)
				say_client("-R: the box closed it unanswered: it needs btconsole serve 0.6.5 or later");
			exit(1);
		}
	if (!with_console)
		exit(1);
	for (i = 0; i < FWD_MAX; i++)
		if (fw[i].used)
			fwd_close(&fw[i]);
	for (i = 0; i < nls; i++) {
		ev_del(ls[i].fd);
		close(ls[i].fd);
	}
	nls = 0;
	if (cc.fd >= 0) {
		ev_del(cc.fd);
		close(cc.fd);
	}
	cc.fd = -1;
	cc.used = cc_up = 0;
}

static void on_cc(int fd, short revents, void *ud)
{
	int err = 0, i;
	socklen_t len = sizeof(err);
	char why[160];

	if (!cc_up) {
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
		if (err) {
			snprintf(why, sizeof(why), "%s%s", strerror(err), why_unreachable(err));
			cc_down(why);
			return;
		}
		cc_up = 1;
		ev_set_events(fd, POLLIN);
		if (client_verbose)
			say_client("connected to %s", box_name);
		if (!with_console)	/* -N: up now; a console says so when it starts */
			forward_announce(1);
		for (i = 0; i < FWD_MAX; i++)	/* what came meanwhile */
			if (fw[i].used && fw[i].st == S_ASKED)
				ask(&fw[i]);
		for (i = 0; i < nrv; i++) {
			rv[i].id = ++next_id;
			ctl_send(&cc, "listen %u tcp %d", rv[i].id, rv[i].spec.remote);
		}
		return;
	}
	if (ctl_read(&cc, ctl_answer) < 0)
		cc_down("closed");
}

static void cc_open(void)
{
	cc.used = 1;
	cc.fd = bt_connect(le16toh(box.l2_psm), 0);
	if (cc.fd < 0) {
		cc_down(strerror(errno));
		return;
	}
	ev_add(cc.fd, POLLOUT, on_cc, NULL);
}

/* A new forwarded connection: on an idle channel if there is one, else on a new one. */
static struct fwd *start(struct listener *l)
{
	struct fwd *c = NULL;
	int i;

	for (i = 0; i < FWD_MAX && !c; i++)
		if (fw[i].used && fw[i].st == S_IDLE)
			c = &fw[i];
	if (!c && !(c = fwd_new())) {
		say_client("%d/%s: %d channels open already: refused", l->spec.remote, l->spec.udp ? "udp" : "tcp",
			   FWD_MAX);
		return NULL;
	}
	c->l = l;
	c->le = client_le;
	c->udp = l->spec.udp;
	c->port = l->spec.remote;
	c->id = ++next_id;
	c->st = S_ASKED;
	snprintf(c->peer, sizeof(c->peer), "%s", box_name);
	if (cc_up)
		ask(c);
	return c->used && c->st == S_ASKED ? c : NULL;
}

static void on_tcp_accept(int fd, short revents, void *ud)
{
	struct fwd *c;
	int sk = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

	if (sk < 0)
		return;
	c = start(ud);
	if (!c) {
		close(sk);
		return;
	}
	c->net = sk;
	ev_add(sk, 0, on_net, c);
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
		if (fw[i].used && fw[i].l == l && !fw[i].net_eof && fw[i].src.sin_port == src.sin_port &&
		    fw[i].src.sin_addr.s_addr == src.sin_addr.s_addr) {
			c = &fw[i];
			break;
		}
	if (!c) {
		c = start(l);	/* doesn't touch iobuf: the datagram is still there */
		if (!c)
			return;
		c->src = src;
		q_push_frame(c, &c->to_bt, iobuf, n);
		return;
	}
	c->last = now_ms();
	q_push_frame(c, &c->to_bt, iobuf, n);
	if (c->st == S_RELAY) {
		bt_write(c);
		update(c);
	}
}

int forward_listen(struct forward_spec *f, int n)
{
	int i;

	signal(SIGPIPE, SIG_IGN);
	for (i = 0; i < n && i < (int)(sizeof(ls) / sizeof(ls[0])); i++) {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(f[i].local),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		socklen_t len = sizeof(a);
		int one = 1, fd = socket(AF_INET, (f[i].udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || (!f[i].udp && listen(fd, 16) < 0) ||
		    getsockname(fd, (struct sockaddr *)&a, &len) < 0) {
			fprintf(stderr, "btconsole: -L %d:%d: 127.0.0.1 port %d: %s\n", f[i].local, f[i].remote,
				f[i].local, strerror(errno));
			return 1;
		}
		f[i].local = ntohs(a.sin_port);	/* the one the kernel picked, for LOCAL 0 */
		ls[nls].fd = fd;
		ls[nls].spec = f[i];
		ev_add(fd, POLLIN, f[i].udp ? on_udp : on_tcp_accept, &ls[nls]);
		nls++;
	}
	return 0;
}

int forward_connect(const char *address, int le, const char *name, const char *src, unsigned psm, int console)
{
	is_server = 0;
	with_console = console;
	box_name = name;
	if (cc_target(address, le, src, psm) < 0)
		return 2;
	cc.fd = -1;
	cc_open();
	return 0;
}

void forward_announce(int ports_to_stdout)
{
	int i;

	for (i = 0; i < nls; i++) {
		say_client("127.0.0.1:%d -> %s port %d/%s", ls[i].spec.local, box_name, ls[i].spec.remote,
			   ls[i].spec.udp ? "udp" : "tcp");
		if (ports_to_stdout)
			printf("%d\n", ls[i].spec.local);
	}
	fflush(stdout);
	if (client_verbose && !with_console)
		say_client("forwarding until interrupted (^C)%s", nls ? "; the box's access list says which ports -L may reach" : "");
}

int forward_run(void)
{
	return ev_run() < 0 ? 1 : 0;
}
