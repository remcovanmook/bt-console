// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole -L for Windows: port forwarding to a box's localhost (docs/FORWARDING.md).
 *
 * Winsock's Bluetooth sockets do RFCOMM only, so this speaks to the box's RFCOMM side; the protocol
 * is the one Linux and macOS speak (src/forward.c). One control channel, on the box's forward channel
 * (btconsole serve --forward-channel, 23), asks for each connection: "open ID tcp 22", or "open ID tcp
 * 22 CH" on the idle data channel CH. The box answers "ok ID CH", or "no ID why". Data channels are
 * reused, never closed while this runs: each end says "end CH BYTES" on the control channel when it
 * has sent its last byte (the receiver reads up to that byte), and "reset CH" when its local side
 * failed. The control channel lasts as long as this does: when it closes, btconsole ends. On a data
 * channel TCP's bytes go as they are, and UDP's datagrams each behind its length (2 bytes, big endian).
 *
 * -R BOX:LOCAL asks "listen ID tcp BOX"; the box answers "ok ID 0", or "no ID why" and btconsole ends.
 * Then it says "incoming CH BOX" for each connection there: we connect to 127.0.0.1:LOCAL (or ::1) and
 * open RFCOMM channel CH, or say "accepted CH" for an idle one of ours, or "refuse CH why".
 *
 * Threads and blocking sockets: RFCOMM has flow control, so a blocking send() is the back-pressure.
 * Each data channel has a reader thread, for as long as it lives; each connection a thread that
 * sends toward the box (from the TCP connection, or from a UDP sender's bounded queue: the oldest
 * datagram goes when it's full). The control channel has a reader thread.
 *
 * Logging in comes first (docs/FORWARDING.md "Logging in"): "auth want=L|R|LR user=..." and the key
 * exchange, or a password, on the main thread before anything is asked; the reader thread answers the
 * box's pings meanwhile and hands it the "auth" lines.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2bth.h>
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/clientauth.h"
#include "../src/link.h"
#include "../src/sshkey.h"
#include "forward.h"

#define Q_MAX		(256 * 1024)
#define UDP_IDLE_MS	(5 * 60 * 1000)
#define ANSWER_MS	10000
#define MAX_CHANS	64

/* A data channel, and the connection it carries, if any. Its fields are under its lock. */
enum chan_state { C_FREE, C_OPENING, C_IDLE, C_BUSY, C_DEAD };

struct chan {
	enum chan_state st;
	int num;
	SOCKET bt;
	int refs;			/* its reader thread's, and its connection's */
	CRITICAL_SECTION lock;
	CONDITION_VARIABLE cv;
	/* the connection */
	const struct fwd_spec *spec;
	SOCKET net;			/* TCP: the local connection */
	SOCKET udp;			/* UDP: the listener's socket */
	struct sockaddr_in src;		/* UDP: the local program */
	unsigned long long sent, rcvd, peer_total;
	int end_sent, peer_end, in_done, discard, local_end;
	unsigned char *q;		/* UDP, toward the box: framed datagrams */
	size_t qlen;
	DWORD last;
	unsigned long dropped;
	unsigned char *ubuf;		/* UDP, from the box: a frame in the making */
	size_t uhave;
};

static BTH_ADDR box;
static const char *box_name;
static int box_channel;
static int with_console;	/* beside a console: the forwards end without it, and lines end in \r\n */
static struct fwd_listener *listeners;
static int nlisteners;
static struct fwd_spec rspecs[FWD_MAX_SPECS];	/* -R: remote is the box's port */
static unsigned rids[FWD_MAX_SPECS];
static volatile int rup[FWD_MAX_SPECS];
static int nrspecs;
static struct chan chans[MAX_CHANS];
static CRITICAL_SECTION pool_lock;	/* each chan's st (C_FREE, C_IDLE: who takes it) and refs */

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("[btconsole] ", stderr);
	vfprintf(stderr, fmt, ap);
	fputs(with_console ? "\r\n" : "\n", stderr);
	va_end(ap);
}

int fwd_parse(const char *s, struct fwd_spec *f)
{
	char buf[32], *slash, *colon, *end;
	long a, b;

	if (strlen(s) >= sizeof(buf))
		return -1;
	strcpy(buf, s);
	f->udp = 0;
	if ((slash = strchr(buf, '/'))) {
		if (!strcmp(slash, "/udp"))
			f->udp = 1;
		else if (strcmp(slash, "/tcp"))
			return -1;
		*slash = 0;
	}
	colon = strchr(buf, ':');
	if (colon)
		*colon = 0;
	a = strtol(buf, &end, 10);
	if (!*buf || *end)
		return -1;
	b = a;
	if (colon) {
		b = strtol(colon + 1, &end, 10);
		if (!colon[1] || *end)
			return -1;
	}
	if (a < 0 || a > 65535 || b < 1 || b > 65535)	/* LOCAL 0: a port of the system's choosing */
		return -1;
	f->local = (int)a;
	f->remote = (int)b;
	return 0;
}

int fwd_parse_reverse(const char *s, struct fwd_spec *f)
{
	char *end;
	long a, b;

	a = b = strtol(s, &end, 10);
	if (end == s)
		return -1;
	if (*end == ':') {
		const char *p = end + 1;

		b = strtol(p, &end, 10);
		if (end == p)
			return -1;
	}
	if (strcmp(end, "") && strcmp(end, "/tcp"))
		return -1;
	if (a < 1024 || a > 65535 || b < 1 || b > 65535 || strchr(s, '-') || strchr(s, '+') || strchr(s, ' '))
		return -1;
	f->remote = (int)a;
	f->local = (int)b;
	f->udp = 0;
	return 0;
}

void fwd_reverse(const struct fwd_spec *f, int n)
{
	memcpy(rspecs, f, n * sizeof(*f));
	nrspecs = n;
}

static const char *proto(const struct fwd_spec *s) { return s->udp ? "udp" : "tcp"; }

static int send_all(SOCKET s, const void *buf, int n)
{
	const char *p = buf;

	while (n > 0) {
		int w = send(s, p, n, 0);

		if (w <= 0)
			return -1;
		p += w;
		n -= w;
	}
	return 0;
}

/* An RFCOMM connection to the box on channel ch, encrypted: the socket, or INVALID_SOCKET (e). */
static SOCKET bt_connect(int ch, int *e)
{
	SOCKADDR_BTH a;
	ULONG on = TRUE;
	SOCKET s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);

	if (s == INVALID_SOCKET) {
		*e = WSAGetLastError();
		return s;
	}
	setsockopt(s, SOL_RFCOMM, SO_BTH_ENCRYPT, (const char *)&on, sizeof(on));
	memset(&a, 0, sizeof(a));
	a.addressFamily = AF_BTH;
	a.btAddr = box;
	a.port = ch;
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) == SOCKET_ERROR) {
		*e = WSAGetLastError();
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

/* ---- the control channel ---- */

#define MAX_ASKS 64

struct asking {
	unsigned id;
	HANDLE done;
	char answer[200];		/* empty: the control channel went */
};

static SOCKET ctl = INVALID_SOCKET;
static CRITICAL_SECTION ctl_lock;	/* ctl, and asks[]; taken before a channel's lock, never after */
static struct asking *asks[MAX_ASKS];
static volatile LONG next_id;

/* The control channel went: btconsole -N ends (the box closes our data channels). Beside a console the
 * listeners close and the console goes on. */
static volatile LONG fl_state;
enum { FL_NONE, FL_SENT, FL_IN };
static HANDLE fl_ev;		/* auto-reset: a line in fl_msgs, or the channel closed */
static char fl_msgs[4][200];
static int fl_n, fl_closed;	/* under ctl_lock */

static void ctl_gone(void)
{
	int i;

	if (fl_state == FL_SENT) {	/* logging in: the main thread decides (fwd_start) */
		EnterCriticalSection(&ctl_lock);
		if (ctl != INVALID_SOCKET)
			closesocket(ctl);
		ctl = INVALID_SOCKET;
		fl_closed = 1;
		LeaveCriticalSection(&ctl_lock);
		SetEvent(fl_ev);
		return;
	}

	for (i = 0; i < nrspecs; i++)
		if (!rup[i]) {		/* what -R asked for never came: btconsole fails */
			say("control channel to %s: closed", box_name);
			say("-R: the box closed it unanswered: it needs btconsole serve 0.6.5 or later");
			wincon_restore();
			exit(1);
		}
	if (!with_console) {
		say("control channel to %s: closed", box_name);
		exit(1);
	}
	EnterCriticalSection(&ctl_lock);
	if (ctl != INVALID_SOCKET) {
		say("control channel to %s: closed; forwarding stopped", box_name);
		for (i = 0; i < nlisteners; i++)
			closesocket(listeners[i].sock);
		closesocket(ctl);
		ctl = INVALID_SOCKET;
	}
	LeaveCriticalSection(&ctl_lock);
}

/* A line to the box (no channel's lock held). */
static void ctl_send(const char *fmt, ...)
{
	char line[400];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	/* the length it would have had (a long localized error), or -1 (msvcrt): what fits */
	if (n < 0 || n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	EnterCriticalSection(&ctl_lock);
	if (ctl != INVALID_SOCKET && send_all(ctl, line, n) < 0) {
		LeaveCriticalSection(&ctl_lock);
		ctl_gone();
		return;
	}
	LeaveCriticalSection(&ctl_lock);
}

static struct chan *chan_by_num(int num)
{
	int i;

	/* opening too: a connection's "end" or "reset" can come before its channel's connect returns */
	for (i = 0; i < MAX_CHANS; i++)
		if ((chans[i].st == C_IDLE || chans[i].st == C_BUSY || chans[i].st == C_OPENING) && chans[i].num == num)
			return &chans[i];
	return NULL;
}

/* "end CH BYTES" or "reset CH", from the box. */
static void peer_says(const char *line)
{
	unsigned long long n;
	int num;
	struct chan *c;
	int end = sscanf(line, "end %d %llu", &num, &n) == 2;

	if (!end && sscanf(line, "reset %d", &num) != 1)
		return;
	EnterCriticalSection(&pool_lock);
	c = chan_by_num(num);
	LeaveCriticalSection(&pool_lock);
	if (!c)
		return;
	EnterCriticalSection(&c->lock);
	if ((c->st == C_BUSY || c->st == C_OPENING) && c->spec) {
		if (end && !c->peer_end) {
			c->peer_end = 1;
			c->peer_total = n;
			if (c->rcvd >= n) {
				c->in_done = 1;
				if (!c->spec->udp && c->net != INVALID_SOCKET)
					shutdown(c->net, SD_SEND);
			}
		} else if (!end && !c->discard) {
			c->discard = 1;	/* the box's side went: ours stops, and our end follows */
			if (c->net != INVALID_SOCKET)
				shutdown(c->net, SD_BOTH);
		}
		WakeAllConditionVariable(&c->cv);
	}
	LeaveCriticalSection(&c->lock);
}

/* The answer to a -R "listen": 1 if it was one. A refusal ends btconsole. */
static int rev_answer(const char *line)
{
	char word[8];
	unsigned id;
	int i, off = 0;

	if (sscanf(line, "%7s %u %n", word, &id, &off) < 2)
		return 0;
	for (i = 0; i < nrspecs; i++)
		if (rids[i] == id && !rup[i])
			break;
	if (i == nrspecs)
		return 0;
	if (!strcmp(word, "no")) {
		say("-R %d:%d: %s refused it: %s", rspecs[i].remote, rspecs[i].local, box_name, off ? line + off : "?");
		wincon_restore();
		exit(1);
	}
	if (strcmp(word, "ok"))
		return 0;
	rup[i] = 1;
	say("%s port %d/tcp -> 127.0.0.1:%d here", box_name, rspecs[i].remote, rspecs[i].local);
	return 1;
}

static DWORD WINAPI rev_conn(void *ud);

static DWORD WINAPI ctl_reader(void *ud)
{
	SOCKET s = (SOCKET)ud;
	char line[200], ch;
	int n = 0, i;

	while (recv(s, &ch, 1, 0) == 1) {
		unsigned id;

		if (ch != '\n') {
			if (n < (int)sizeof(line) - 1)
				line[n++] = ch;
			continue;
		}
		line[n] = 0;
		if (n && line[n - 1] == '\r')
			line[n - 1] = 0;
		n = 0;
		plain_name(line);	/* the box's words: some are printed (a refusal's reason) */
		if (!strcmp(line, "ping")) {	/* the box checks we're here */
			ctl_send("pong");
			continue;
		}
		if (fl_state == FL_SENT) {	/* logging in: its answers to the main thread, nothing else counts */
			/* its "link" and "token" lines (a box from 0.7.2, to our rev=2) go the same way, in order,
			 * marked: they aren't answers to a key or a password */
			int auth = !strncmp(line, "auth ", 5);

			if (auth || !strncmp(line, "link ", 5) || !strncmp(line, "token ", 6)) {
				EnterCriticalSection(&ctl_lock);
				if (fl_n < 4)
					snprintf(fl_msgs[fl_n++], sizeof(fl_msgs[0]), "%s%s", auth ? "" : "\001", auth ? line + 5 : line);
				LeaveCriticalSection(&ctl_lock);
				SetEvent(fl_ev);
			}
			continue;
		}
		if (!strncmp(line, "end ", 4) || !strncmp(line, "reset ", 6)) {
			peer_says(line);
			continue;
		}
		if (!strncmp(line, "incoming ", 9)) {	/* -R: a thread connects and opens it */
			int *arg = malloc(2 * sizeof(int));

			if (arg && sscanf(line, "incoming %d %d", &arg[0], &arg[1]) == 2)
				CloseHandle(CreateThread(NULL, 0, rev_conn, arg, 0, NULL));
			else
				free(arg);
			continue;
		}
		if (rev_answer(line))
			continue;
		if (sscanf(line, "%*s %u", &id) != 1)
			continue;
		EnterCriticalSection(&ctl_lock);
		for (i = 0; i < MAX_ASKS; i++)
			if (asks[i] && asks[i]->id == id) {
				snprintf(asks[i]->answer, sizeof(asks[i]->answer), "%s", line);
				SetEvent(asks[i]->done);
			}
		LeaveCriticalSection(&ctl_lock);
	}
	EnterCriticalSection(&ctl_lock);
	i = ctl == s;		/* not one closed before (a box that took no login: there's a new one) */
	LeaveCriticalSection(&ctl_lock);
	if (i)
		ctl_gone();
	return 0;
}

/* ---- data channels ---- */

static void put(struct chan *c)
{
	EnterCriticalSection(&pool_lock);
	if (!--c->refs && c->st == C_DEAD) {
		closesocket(c->bt);
		c->bt = INVALID_SOCKET;
		c->st = C_FREE;
	}
	LeaveCriticalSection(&pool_lock);
}

/* The channel failed: its connection ends, and it leaves the pool. */
static void chan_dead(struct chan *c)
{
	EnterCriticalSection(&c->lock);
	EnterCriticalSection(&pool_lock);
	if (c->st == C_BUSY && c->spec)
		say("%d/%s: the data channel closed", c->spec->remote, proto(c->spec));
	c->st = C_DEAD;
	LeaveCriticalSection(&pool_lock);
	if (c->net != INVALID_SOCKET)
		shutdown(c->net, SD_BOTH);
	WakeAllConditionVariable(&c->cv);
	LeaveCriticalSection(&c->lock);
}

/* What the box sends on a channel, to its connection's local side. */
static DWORD WINAPI chan_reader(void *ud)
{
	struct chan *c = ud;
	char buf[16384];
	int n;

	while ((n = recv(c->bt, buf, sizeof(buf), 0)) > 0) {
		int ok = 1, udp;
		SOCKET net;

		EnterCriticalSection(&c->lock);
		if (c->st != C_BUSY || !c->spec || (c->peer_end && c->rcvd + n > c->peer_total)) {
			LeaveCriticalSection(&c->lock);
			say("channel %d: %d bytes out of turn: closed", c->num, n);
			break;
		}
		udp = c->spec->udp;
		net = c->discard ? INVALID_SOCKET : c->net;
		LeaveCriticalSection(&c->lock);
		if (udp && !c->discard) {	/* only this thread touches ubuf */
			size_t len;

			memcpy(c->ubuf + c->uhave, buf, n);	/* ubuf holds a whole frame and a read more */
			c->uhave += n;
			while (c->uhave >= 2 && c->uhave >= 2 + (len = (size_t)c->ubuf[0] << 8 | c->ubuf[1])) {
				sendto(c->udp, (char *)c->ubuf + 2, (int)len, 0, (struct sockaddr *)&c->src, sizeof(c->src));
				memmove(c->ubuf, c->ubuf + 2 + len, c->uhave - 2 - len);
				c->uhave -= 2 + len;
			}
			c->last = GetTickCount();
		} else if (net != INVALID_SOCKET) {
			ok = send_all(net, buf, n) == 0;
		}
		EnterCriticalSection(&c->lock);
		c->rcvd += n;
		if (!ok && !c->discard) {	/* the local program went: the box stops */
			c->discard = 1;
			LeaveCriticalSection(&c->lock);
			ctl_send("reset %d", c->num);
			EnterCriticalSection(&c->lock);
			shutdown(c->net, SD_BOTH);
		}
		if (c->peer_end && c->rcvd >= c->peer_total && !c->in_done) {
			c->in_done = 1;
			if (!udp && !c->discard)
				shutdown(c->net, SD_SEND);
		}
		WakeAllConditionVariable(&c->cv);
		LeaveCriticalSection(&c->lock);
	}
	chan_dead(c);
	put(c);
	return 0;
}

/* A connection's fields, on channel c. */
static void conn_init(struct chan *c, const struct fwd_spec *spec, SOCKET net, SOCKET udp, const struct sockaddr_in *src)
{
	EnterCriticalSection(&c->lock);
	c->spec = spec;
	c->net = net;
	c->udp = udp;
	if (src)
		c->src = *src;
	c->sent = c->rcvd = c->peer_total = 0;
	c->end_sent = c->peer_end = c->in_done = c->discard = c->local_end = 0;
	c->qlen = 0;
	c->uhave = 0;
	c->dropped = 0;
	c->last = GetTickCount();
	LeaveCriticalSection(&c->lock);
}

/* A new data channel to RFCOMM channel num, for c (C_OPENING, a ref taken): connected, its reader
 * started, C_BUSY. 0, or -1 (e). */
static int chan_open(struct chan *c, int num, int *e)
{
	EnterCriticalSection(&pool_lock);
	c->num = num;		/* before the connect: what the box says of it meanwhile finds it */
	LeaveCriticalSection(&pool_lock);
	c->bt = bt_connect(num, e);
	if (c->bt == INVALID_SOCKET)
		return -1;
	if (!c->ubuf)
		c->ubuf = malloc(2 * 65536 + 2);
	EnterCriticalSection(&pool_lock);
	c->st = C_BUSY;
	c->refs++;	/* its reader's */
	LeaveCriticalSection(&pool_lock);
	CloseHandle(CreateThread(NULL, 0, chan_reader, c, 0, NULL));
	return 0;
}

/* A channel for a new connection, its connection's fields set: an idle one, asked for again, or a
 * new one. 0, or -1. */
static int get_chan(struct chan **out, const struct fwd_spec *spec, SOCKET net, SOCKET udp, const struct sockaddr_in *src)
{
	struct asking a = { 0 };
	struct chan *c = NULL;
	int i, n, e = 0, slot = -1, num, reuse = 0;
	unsigned id;
	char req[64];

	EnterCriticalSection(&pool_lock);
	for (i = 0; i < MAX_CHANS && !c; i++)
		if (chans[i].st == C_IDLE)
			c = &chans[i], reuse = 1;
	for (i = 0; i < MAX_CHANS && !c; i++)
		if (chans[i].st == C_FREE)
			c = &chans[i];
	if (c) {
		if (!reuse)
			c->num = 0;	/* none until the box names one */
		c->st = reuse ? C_BUSY : C_OPENING;
		c->refs++;
	}
	LeaveCriticalSection(&pool_lock);
	if (!c) {
		say("%d/%s: %d channels open already: refused", spec->remote, proto(spec), MAX_CHANS);
		return -1;
	}
	conn_init(c, spec, net, udp, src);

	EnterCriticalSection(&ctl_lock);
	for (i = 0; i < MAX_ASKS && slot < 0; i++)
		if (!asks[i])
			slot = i;
	if (slot < 0) {
		LeaveCriticalSection(&ctl_lock);
		say("%d/%s: too many connections opening at once", spec->remote, proto(spec));
		goto fail;
	}
	a.id = (unsigned)InterlockedIncrement(&next_id);
	a.done = CreateEvent(NULL, TRUE, FALSE, NULL);
	asks[slot] = &a;
	if (reuse)
		n = snprintf(req, sizeof(req), "open %u %s %d %d\n", a.id, proto(spec), spec->remote, c->num);
	else
		n = snprintf(req, sizeof(req), "open %u %s %d\n", a.id, proto(spec), spec->remote);
	send_all(ctl, req, n);
	LeaveCriticalSection(&ctl_lock);
	WaitForSingleObject(a.done, ANSWER_MS);
	EnterCriticalSection(&ctl_lock);
	asks[slot] = NULL;
	LeaveCriticalSection(&ctl_lock);
	CloseHandle(a.done);
	if (sscanf(a.answer, "ok %u %d", &id, &num) == 2) {
		if (reuse) {
			*out = c;
			return 0;
		}
		if (chan_open(c, num, &e) < 0) {
			say("%d/%s: the data channel didn't open: %s", spec->remote, proto(spec), win_error(e));
			goto fail;
		}
		*out = c;
		return 0;
	}
	if (!strncmp(a.answer, "no ", 3) && (n = 0, sscanf(a.answer, "no %u %n", &id, &n) == 1) && n)
		say("%d/%s: %s refused it: %s", spec->remote, proto(spec), box_name, a.answer + n);
	else if (!*a.answer)
		say("%d/%s: no answer from %s within %d s", spec->remote, proto(spec), box_name, ANSWER_MS / 1000);
fail:
	EnterCriticalSection(&pool_lock);
	if (c->st == C_BUSY)
		c->st = C_IDLE;		/* refused, on a channel we had: it waits for the next */
	else if (c->st == C_OPENING)
		c->st = C_DEAD;
	LeaveCriticalSection(&pool_lock);
	EnterCriticalSection(&c->lock);
	c->spec = NULL;
	c->net = INVALID_SOCKET;
	LeaveCriticalSection(&c->lock);
	put(c);
	return -1;
}

/* Our side is done (all of it sent): say so, wait for the box's, and the channel is idle again. */
static void finish(struct chan *c)
{
	int dead;

	EnterCriticalSection(&c->lock);
	dead = c->st != C_BUSY;
	if (!dead && !c->end_sent) {
		unsigned long long sent = c->sent;

		c->end_sent = 1;
		LeaveCriticalSection(&c->lock);
		ctl_send("end %d %llu", c->num, sent);
		EnterCriticalSection(&c->lock);
	}
	while (c->st == C_BUSY && !c->in_done)
		SleepConditionVariableCS(&c->cv, &c->lock, INFINITE);
	if (c->net != INVALID_SOCKET)
		closesocket(c->net);
	if (c->dropped)
		say("%d/udp: %lu datagram%s dropped (the channel was slower than they came)", c->spec->remote,
		    c->dropped, c->dropped == 1 ? "" : "s");
	c->net = INVALID_SOCKET;
	c->spec = NULL;
	free(c->q);
	c->q = NULL;
	c->qlen = 0;
	EnterCriticalSection(&pool_lock);
	if (c->st == C_BUSY)
		c->st = C_IDLE;
	LeaveCriticalSection(&pool_lock);
	LeaveCriticalSection(&c->lock);
	put(c);
}

/* ---- TCP ---- */

/* The local program to the box, on c, then our end. */
static void tcp_relay(struct chan *c, SOCKET net)
{
	char buf[16384];
	int n;

	while ((n = recv(net, buf, sizeof(buf), 0)) > 0) {
		if (send_all(c->bt, buf, n) < 0)
			break;		/* the channel failed: its reader ends the connection */
		EnterCriticalSection(&c->lock);
		c->sent += n;
		LeaveCriticalSection(&c->lock);
	}
	EnterCriticalSection(&c->lock);
	/* The local connection failed (a reset): it ends as at its end, as ssh does; what comes for it
	 * now has nowhere to go. No "reset": that would have the box drop what it hasn't passed on yet. */
	if (n < 0)
		c->discard = 1;
	LeaveCriticalSection(&c->lock);
	finish(c);
}

static DWORD WINAPI tcp_conn(void *ud)	/* a channel, then the local program to the box */
{
	struct fwd_listener *l = ((void **)ud)[0];
	SOCKET net = (SOCKET)((void **)ud)[1];
	struct chan *c;

	free(ud);
	if (get_chan(&c, &l->spec, net, INVALID_SOCKET, NULL) < 0) {
		closesocket(net);
		return 0;
	}
	tcp_relay(c, net);
	return 0;
}

/* A TCP connection to port on this computer's localhost: 127.0.0.1, else ::1. INVALID_SOCKET (e). */
static SOCKET connect_local(int port, int *e)
{
	struct sockaddr_in a4;
	struct sockaddr_in6 a6;
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);

	memset(&a4, 0, sizeof(a4));
	a4.sin_family = AF_INET;
	a4.sin_port = htons((u_short)port);
	a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (s != INVALID_SOCKET && connect(s, (struct sockaddr *)&a4, sizeof(a4)) == 0)
		return s;
	*e = WSAGetLastError();
	if (s != INVALID_SOCKET)
		closesocket(s);
	if (*e != WSAECONNREFUSED)
		return INVALID_SOCKET;
	memset(&a6, 0, sizeof(a6));
	a6.sin6_family = AF_INET6;
	a6.sin6_port = htons((u_short)port);
	a6.sin6_addr.s6_addr[15] = 1;
	s = socket(AF_INET6, SOCK_STREAM, 0);
	if (s != INVALID_SOCKET && connect(s, (struct sockaddr *)&a6, sizeof(a6)) == 0)
		return s;
	if (s != INVALID_SOCKET)
		closesocket(s);
	return INVALID_SOCKET;
}

/* -R: "incoming CH PORT", a connection to the box's PORT: to our localhost, on channel CH. */
static DWORD WINAPI rev_conn(void *ud)
{
	int num = ((int *)ud)[0], port = ((int *)ud)[1], i, e = 0, isnew = 0;
	const struct fwd_spec *spec = NULL;
	struct chan *c = NULL;
	SOCKET net;

	free(ud);
	for (i = 0; i < nrspecs && !spec; i++)
		if (rup[i] && rspecs[i].remote == port)
			spec = &rspecs[i];
	if (!spec) {
		ctl_send("refuse %d port %d wasn't asked for", num, port);
		return 0;
	}
	net = connect_local(spec->local, &e);
	if (net == INVALID_SOCKET) {
		say("-R %d: nothing on localhost port %d (%s)", port, spec->local, win_error(e));
		ctl_send("refuse %d nothing on localhost port %d (%s)", num, spec->local, win_error(e));
		return 0;
	}
	EnterCriticalSection(&pool_lock);
	for (i = 0; i < MAX_CHANS && !c; i++)
		if ((chans[i].st == C_IDLE || chans[i].st == C_BUSY || chans[i].st == C_OPENING) &&
		    chans[i].num == num && chans[i].bt != INVALID_SOCKET)
			c = &chans[i];
	if (c && c->st != C_IDLE) {
		LeaveCriticalSection(&pool_lock);
		closesocket(net);
		ctl_send("refuse %d channel %d is busy", num, num);
		return 0;
	}
	for (i = 0; i < MAX_CHANS && !c; i++)
		if (chans[i].st == C_FREE)
			c = &chans[i], isnew = 1;
	if (c) {
		if (isnew)
			c->num = 0;	/* chan_open() sets it */
		c->st = isnew ? C_OPENING : C_BUSY;
		c->refs++;
	}
	LeaveCriticalSection(&pool_lock);
	if (!c) {
		closesocket(net);
		say("-R %d: %d channels open already: refused", port, MAX_CHANS);
		ctl_send("refuse %d %d channels open already", num, MAX_CHANS);
		return 0;
	}
	conn_init(c, spec, net, INVALID_SOCKET, NULL);
	if (!isnew) {
		ctl_send("accepted %d", num);
	} else if (chan_open(c, num, &e) < 0) {
		say("-R %d: the data channel didn't open: %s", port, win_error(e));
		ctl_send("refuse %d the data channel didn't open", num);
		EnterCriticalSection(&pool_lock);
		c->st = C_DEAD;
		LeaveCriticalSection(&pool_lock);
		EnterCriticalSection(&c->lock);
		c->spec = NULL;
		c->net = INVALID_SOCKET;
		LeaveCriticalSection(&c->lock);
		closesocket(net);
		put(c);
		return 0;
	}
	tcp_relay(c, net);
	return 0;
}

static DWORD WINAPI tcp_listen(void *ud)
{
	struct fwd_listener *l = ud;

	for (;;) {
		SOCKET s = accept(l->sock, NULL, NULL);
		void **arg;

		if (s == INVALID_SOCKET) {
			if (WSAGetLastError() == WSAENOTSOCK || WSAGetLastError() == WSAEINTR)
				return 0;	/* closed: forwarding stopped */
			continue;
		}
		arg = malloc(2 * sizeof(void *));
		if (!arg) {
			closesocket(s);
			continue;
		}
		arg[0] = l;
		arg[1] = (void *)s;
		CloseHandle(CreateThread(NULL, 0, tcp_conn, arg, 0, NULL));
	}
	return 0;
}

/* ---- UDP ---- */

/* A UDP sender's connection: what its datagrams go into until the channel is there. */
struct pending {
	const struct fwd_spec *spec;
	SOCKET udp;
	struct sockaddr_in src;
	struct chan *c;			/* once there */
	unsigned char *q;
	size_t qlen;
	unsigned long dropped;
	int gone;
	CRITICAL_SECTION lock;
};

#define MAX_UDP 64
#define UDP_BUF 65536
static struct pending *udp_conns[MAX_UDP];
static CRITICAL_SECTION table_lock;

static void q_add(unsigned char **qp, size_t *qlen, unsigned long *dropped, const unsigned char *d, size_t n)
{
	unsigned char *q = *qp;

	while (*qlen && *qlen + 2 + n > Q_MAX) {	/* full: the oldest whole datagrams go */
		size_t first = 2 + ((size_t)q[0] << 8 | q[1]);

		memmove(q, q + first, *qlen - first);
		*qlen -= first;
		++*dropped;
	}
	if (*qlen + 2 + n > Q_MAX || !(q = realloc(q, *qlen + 2 + n))) {
		++*dropped;
		return;
	}
	q[*qlen] = (unsigned char)(n >> 8);
	q[*qlen + 1] = (unsigned char)n;
	memcpy(q + *qlen + 2, d, n);
	*qlen += 2 + n;
	*qp = q;
}

static DWORD WINAPI udp_conn(void *ud)	/* a channel, then what is queued, to the box */
{
	struct pending *p = ud;
	struct chan *c;
	int i;

	if (get_chan(&c, p->spec, INVALID_SOCKET, p->udp, &p->src) < 0) {
		c = NULL;
		goto out;
	}
	EnterCriticalSection(&p->lock);	/* what came while we waited */
	EnterCriticalSection(&c->lock);
	c->q = p->q;
	c->qlen = p->qlen;
	c->dropped = p->dropped;
	p->q = NULL;
	p->c = c;
	LeaveCriticalSection(&c->lock);
	LeaveCriticalSection(&p->lock);
	EnterCriticalSection(&c->lock);
	while (c->st == C_BUSY && !c->discard && !c->in_done) {
		if (!c->qlen) {
			if (!SleepConditionVariableCS(&c->cv, &c->lock, 30000) && GetTickCount() - c->last >= UDP_IDLE_MS)
				break;
			continue;
		}
		{
			unsigned char *q = c->q;
			size_t n = c->qlen;
			int failed;

			c->q = NULL;
			c->qlen = 0;
			LeaveCriticalSection(&c->lock);
			failed = send_all(c->bt, q, (int)n) < 0;
			free(q);
			EnterCriticalSection(&c->lock);
			c->sent += n;
			if (failed)
				break;
		}
	}
	LeaveCriticalSection(&c->lock);
out:
	EnterCriticalSection(&table_lock);	/* new datagrams from this sender: a new connection */
	for (i = 0; i < MAX_UDP; i++)
		if (udp_conns[i] == p)
			udp_conns[i] = NULL;
	LeaveCriticalSection(&table_lock);
	EnterCriticalSection(&p->lock);
	p->gone = 1;
	LeaveCriticalSection(&p->lock);
	if (c)
		finish(c);
	DeleteCriticalSection(&p->lock);
	free(p->q);
	free(p);
	return 0;
}

static DWORD WINAPI udp_listen(void *ud)
{
	struct fwd_listener *l = ud;
	unsigned char *buf = malloc(UDP_BUF);	/* one per listener thread: each recvfrom()s into its own */

	if (!buf)
		return 0;

	for (;;) {
		struct sockaddr_in from;
		int flen = sizeof(from), n, i, slot = -1;
		struct pending *p = NULL;

		n = recvfrom(l->sock, (char *)buf, UDP_BUF, 0, (struct sockaddr *)&from, &flen);
		if (n < 0 && (WSAGetLastError() == WSAENOTSOCK || WSAGetLastError() == WSAEINTR))
			break;		/* closed: forwarding stopped */
		if (n < 0 || n > 65535)
			continue;
		EnterCriticalSection(&table_lock);
		for (i = 0; i < MAX_UDP; i++) {
			struct pending *u = udp_conns[i];

			if (!u) {
				if (slot < 0)
					slot = i;
			} else if (u->spec == &l->spec && u->src.sin_port == from.sin_port &&
				   u->src.sin_addr.s_addr == from.sin_addr.s_addr) {
				p = u;
			}
		}
		if (!p && slot >= 0 && (p = calloc(1, sizeof(*p)))) {
			p->spec = &l->spec;
			p->udp = l->sock;
			p->src = from;
			InitializeCriticalSection(&p->lock);
			udp_conns[slot] = p;
			CloseHandle(CreateThread(NULL, 0, udp_conn, p, 0, NULL));
		}
		if (p) {	/* p lives while it's in the table, and we hold table_lock */
			EnterCriticalSection(&p->lock);
			if (p->c) {
				struct chan *c = p->c;

				EnterCriticalSection(&c->lock);
				q_add(&c->q, &c->qlen, &c->dropped, buf, n);
				c->last = GetTickCount();
				WakeAllConditionVariable(&c->cv);
				LeaveCriticalSection(&c->lock);
			} else if (!p->gone) {
				q_add(&p->q, &p->qlen, &p->dropped, buf, n);
			}
			LeaveCriticalSection(&p->lock);
		}
		LeaveCriticalSection(&table_lock);
	}
	free(buf);
	return 0;
}

int fwd_listen(struct fwd_listener *ls, int n)
{
	int i;

	InitializeCriticalSection(&table_lock);
	InitializeCriticalSection(&ctl_lock);
	InitializeCriticalSection(&pool_lock);
	for (i = 0; i < MAX_CHANS; i++) {
		chans[i].bt = chans[i].net = INVALID_SOCKET;
		InitializeCriticalSection(&chans[i].lock);
		InitializeConditionVariable(&chans[i].cv);
	}
	listeners = ls;
	nlisteners = n;
	for (i = 0; i < n; i++) {
		struct sockaddr_in a;
		int alen = sizeof(a);
		BOOL one = TRUE;

		ls[i].sock = socket(AF_INET, ls[i].spec.udp ? SOCK_DGRAM : SOCK_STREAM, 0);
		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_port = htons((u_short)ls[i].spec.local);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		/* exclusive: on Windows SO_REUSEADDR would let another program take the port too */
		setsockopt(ls[i].sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof(one));
		if (ls[i].sock == INVALID_SOCKET || bind(ls[i].sock, (struct sockaddr *)&a, sizeof(a)) == SOCKET_ERROR ||
		    (!ls[i].spec.udp && listen(ls[i].sock, 16) == SOCKET_ERROR)) {
			fprintf(stderr, "btconsole: -L %d: 127.0.0.1 port %d: %s\n", ls[i].spec.local, ls[i].spec.local,
				win_error(WSAGetLastError()));
			return 1;
		}
		if (getsockname(ls[i].sock, (struct sockaddr *)&a, &alen) == 0)
			ls[i].spec.local = ntohs(a.sin_port);	/* the port taken, for LOCAL 0 */
	}
	return 0;
}

void fwd_announce(const char *name, int ports_to_stdout)
{
	int i;

	for (i = 0; i < nlisteners; i++)
		say("127.0.0.1:%d -> %s port %d/%s", listeners[i].spec.local, name, listeners[i].spec.remote,
		    proto(&listeners[i].spec));
	if (ports_to_stdout)
		for (i = 0; i < nlisteners; i++)
			printf("%d\n", listeners[i].spec.local);
	fflush(stdout);
}

/* ---- logging in ---- */

static struct client_auth fca;
static int fl_wanted;
static HANDLE pw_in = INVALID_HANDLE_VALUE;
static DWORD pw_mode;

static BOOL WINAPI pw_ctrl(DWORD type)
{
	(void)type;
	if (pw_in != INVALID_HANDLE_VALUE)
		SetConsoleMode(pw_in, pw_mode);	/* echo back on; then the default: the process ends */
	return FALSE;
}

/* PROMPT on stderr, and a line from the console without echo, in UTF-8: 0, or -1 (stdin isn't a console). */
static int read_password(const char *prompt, char *out, size_t len)
{
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	WCHAR w[256];
	DWORD mode, got = 0;
	BOOL ok;
	int n;

	if (in == INVALID_HANDLE_VALUE || !in || !GetConsoleMode(in, &mode))
		return -1;
	fputs(prompt, stderr);
	fflush(stderr);
	pw_in = in;
	pw_mode = mode;
	SetConsoleCtrlHandler(pw_ctrl, TRUE);
	SetConsoleMode(in, (mode | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT) & ~(DWORD)ENABLE_ECHO_INPUT);
	ok = ReadConsoleW(in, w, sizeof(w) / sizeof(w[0]) - 1, &got, NULL);
	SetConsoleMode(in, mode);
	SetConsoleCtrlHandler(pw_ctrl, FALSE);
	pw_in = INVALID_HANDLE_VALUE;
	fputs("\n", stderr);
	if (!ok)
		got = 0;
	w[got] = 0;
	w[wcscspn(w, L"\r\n")] = 0;
	n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)len, NULL, NULL);
	SecureZeroMemory(w, sizeof(w));
	if (n <= 0)
		out[0] = 0;
	return 0;
}

static char fl_token[33];	/* what the box gave the login, for the console beside it; "": none */

const char *fwd_token(void)
{
	return fl_state == FL_IN && fl_token[0] ? fl_token : NULL;
}

/*
 * How the control channel's link is protected, before anything is signed or a password typed: the
 * box's report (NULL: a box from before 0.7.2 sent none; Windows tells a program nothing of its own).
 * Beside a console only a warning: the console says the rest for its own link.
 */
static void link_told(const char *report)
{
	static const struct link_info none = LINK_UNKNOWN;
	static int told, shown = -1;
	int quiet = client_verbose;

	if (told)
		return;
	told = 1;
	if (with_console)
		client_verbose = 0;
	link_news("btconsole", &none, report, &shown);
	client_verbose = quiet;
}

void fwd_login(const char *user, int explicit, const char *identity, const char *classic)
{
	fl_wanted = 1;
	ca_init(&fca, user, explicit, classic, NULL, "forward", identity);
}

/* Logging in failed: forwarding stops (btconsole too for -N, or -R). 1. */
static int login_failed(const char *why)
{
	int i;

	fl_state = FL_NONE;
	ca_wipe(&fca);
	say("%s: %s%s", box_name, why, with_console ? "; forwarding stopped" : "");
	if (!with_console || nrspecs)
		exit(1);
	EnterCriticalSection(&ctl_lock);
	if (ctl != INVALID_SOCKET)
		closesocket(ctl);
	ctl = INVALID_SOCKET;
	LeaveCriticalSection(&ctl_lock);
	for (i = 0; i < nlisteners; i++)
		closesocket(listeners[i].sock);
	return 1;
}

#define LOGIN_WAIT_MS	130000	/* the box gives up after 120 s */

/* The login on the control channel (its reader runs): 0 logged in, 1 not (said why), 2 the box took no login. */
static int login(void)
{
	char first[1100], msg[200], out[1100], pw[400], b64[600], why[220];
	ULONGLONG end = GetTickCount64() + LOGIN_WAIT_MS;
	int heard = 0;

	if (!fl_ev)
		fl_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	EnterCriticalSection(&ctl_lock);
	fl_n = fl_closed = 0;
	LeaveCriticalSection(&ctl_lock);
	fl_state = FL_SENT;
	if (!fca.user[0])	/* a Windows name with a space in it, say: the box asks nobody's name here */
		return login_failed("not logged in: this account's name isn't one a box takes: name the box's user with -l USER");
	ca_first(&fca, first, sizeof(first));
	/* rev=2: the box says how the link is protected first, and gives the login a token for the
	 * console of this same btconsole */
	ctl_send("auth want=%s%s rev=2 %s", nlisteners ? "L" : "", nrspecs ? "R" : "", first);
	for (;;) {
		ULONGLONG now = GetTickCount64();
		int have = 0, closed;

		EnterCriticalSection(&ctl_lock);
		if (fl_n) {
			memcpy(msg, fl_msgs[0], sizeof(msg));
			memmove(fl_msgs[0], fl_msgs[1], sizeof(fl_msgs[0]) * (size_t)--fl_n);
			have = 1;
		}
		closed = fl_closed;
		LeaveCriticalSection(&ctl_lock);
		if (!have && closed) {
			if (heard)
				return login_failed("closed during the login");
			fl_state = FL_NONE;
			return 2;
		}
		if (!have) {
			if (now >= end)
				return login_failed("not logged in: no answer");
			WaitForSingleObject(fl_ev, (DWORD)(end - now));
			continue;
		}
		heard = 1;
		if (msg[0] == 1) {
			if (!strncmp(msg + 1, "link ", 5))
				link_told(msg + 6);
			else if (strlen(msg + 7) == sizeof(fl_token) - 1)
				memcpy(fl_token, msg + 7, sizeof(fl_token));
			continue;
		}
		if (!strcmp(msg, "password") || !strncmp(msg, "challenge ", 10))
			link_told(NULL);	/* no "link" line came first */
		switch (ca_answer(&fca, msg, out, sizeof(out))) {
		case CA_REPLY:
			if (!strcmp(out, "none") && fca.hint[0])
				say("%s", fca.hint);
			ctl_send("auth %s", out);
			break;
		case CA_OK:
			if (client_verbose)
				say("forwarding: logged in as %s with %s", fca.user, out);
			ca_wipe(&fca);
			fl_state = FL_IN;
			return 0;
		case CA_WRONG:
			say("%s", out[0] ? out : "wrong password");
			/* FALLTHROUGH */
			__attribute__((fallthrough));
		case CA_PASSWORD:
			snprintf(why, sizeof(why), "%.32s@%.120s's password (for forwarding): ", fca.user, box_name);
			if (read_password(why, pw, sizeof(pw)) < 0)
				return login_failed("not logged in: no key worked, and there's no terminal to ask the password at");
			b64_encode((const uint8_t *)pw, strlen(pw), b64, sizeof(b64));
			SecureZeroMemory(pw, sizeof(pw));
			ctl_send("auth password=%s", b64);
			SecureZeroMemory(b64, sizeof(b64));
			end = GetTickCount64() + LOGIN_WAIT_MS;
			break;
		case CA_REFUSED:
			snprintf(why, sizeof(why), "refused: %.180s", out);
			return login_failed(why);
		default:
			break;
		}
	}
}

/* The control channel, and its reader: 0, or 1 (said why; -R: exits). */
static int ctl_open(int console)
{
	int i, e;

	ctl = bt_connect(box_channel, &e);
	if (ctl == INVALID_SOCKET) {
		say("can't reach %s on channel %d: %s%s%s", box_name, box_channel, win_error(e),
		    e == WSAECONNREFUSED ? " (does it forward? btconsole serve --forward-channel)" : "",
		    console ? "; no forwards" : "");
		if (nrspecs) {		/* -R can't be had: btconsole fails, console or not (as on Linux and macOS) */
			say("-R: no control channel to %s", box_name);
			exit(1);
		}
		for (i = 0; console && i < nlisteners; i++)
			closesocket(listeners[i].sock);
		return 1;
	}
	if (client_verbose)
		say("forwards: connected to %s", box_name);
	CloseHandle(CreateThread(NULL, 0, ctl_reader, (void *)ctl, 0, NULL));
	return 0;
}

int fwd_start(BTH_ADDR address, const char *name, int channel, int console)
{
	int i;

	box = address;
	box_name = name;
	box_channel = channel;
	with_console = console;
	if (ctl_open(console))
		return 1;
	if (fl_wanted && (i = login()) != 0) {
		if (i == 1)
			return 1;
		/* closed at the login's first line, unanswered: a box from before 0.7, which takes no login */
		if (client_verbose)
			say("%s takes no login on the control channel (btconsole serve before 0.7): forwarding as before",
			    box_name);
		Sleep(500);
		if (ctl_open(console))
			return 1;
	}
	for (i = 0; i < nrspecs; i++) {
		rids[i] = (unsigned)InterlockedIncrement(&next_id);
		ctl_send("listen %u tcp %d", rids[i], rspecs[i].remote);
	}
	for (i = 0; i < nlisteners; i++)
		CloseHandle(CreateThread(NULL, 0, listeners[i].spec.udp ? udp_listen : tcp_listen, &listeners[i], 0, NULL));
	return 0;
}

/*
 * Ctrl-C with -N. Not left to the default, which ends the process the long way (every library told,
 * with threads of ours inside Winsock's Bluetooth calls): seen not to end. Nothing of the console's
 * was changed here, so there is nothing to put back: the process is ended at once, and Windows
 * closes the channels.
 */
static BOOL WINAPI main_ctrl(DWORD type)
{
	(void)type;
	if (client_verbose)
		say("interrupted");
	fflush(stderr);
	TerminateProcess(GetCurrentProcess(), 0);
	return TRUE;
}

int fwd_main(BTH_ADDR address, const char *name, int channel, struct fwd_listener *ls, int n)
{
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode;

	if (fwd_listen(ls, n) || fwd_start(address, name, channel, 0))
		return 1;
	/* a console left without input processing (a program before this one) gives no Ctrl-C at all */
	if (GetConsoleMode(in, &mode) && !(mode & ENABLE_PROCESSED_INPUT))
		SetConsoleMode(in, mode | ENABLE_PROCESSED_INPUT);
	SetConsoleCtrlHandler(main_ctrl, TRUE);
	fwd_announce(name, 1);
	if (client_verbose)
		say("forwarding until interrupted (Ctrl-C)%s", n ? "; the box's access list says which ports -L may reach" : "");
	Sleep(INFINITE);
	return 0;
}
