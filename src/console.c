// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The terminal loop of the clients: raw mode, "~." to quit, and the client's side of the terminal
 * size (term.h). The client runs it on a socket (RFCOMM, an L2CAP channel) or on GATT characteristics.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <termios.h>
#include <unistd.h>

#include "clientauth.h"
#include "console.h"
#include "ev.h"
#include "link.h"
#include "term.h"
#include "util.h"

static struct termios saved_tio;
static int tio_saved;

/* Keys the far end hasn't answered yet, in the cursor's shape (term.h). */
static int pend_on, pend, pend_shown, far_shape;
static long long pend_since;
static struct out_track out_at;

/* Also from a signal handler. */
static void cursor_back(void)
{
	char seq[8];

	if (pend_shown) {
		pend_shown = 0;
		(void)!write(STDOUT_FILENO, seq, cursor_shape_seq(seq, far_shape));
	}
}

void restore_tty(void)
{
	cursor_back();
	if (tio_saved)
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
}

/* What goes to the terminal. */
static void term_out(const void *buf, size_t n)
{
	write_all(STDOUT_FILENO, buf, n);
	out_track(&out_at, buf, n);
}

/* Killed (kill, the terminal closing): the terminal back as it was first, then the signal's own end. */
static void restore_and_die(int sig)
{
	restore_tty();
	signal(sig, SIG_DFL);
	raise(sig);
}

static ssize_t stream_recv(void *ud, void *buf, size_t len)
{
	ssize_t n = read(*(int *)ud, buf, len);

	return n > 0 ? n : -1;
}

static int stream_send(void *ud, const void *buf, size_t len)
{
	return write_all(*(int *)ud, buf, len);
}

struct console_io console_stream(int *fd)
{
	struct console_io io = { .fd = *fd, .recv = stream_recv, .send = stream_send, .ud = fd };

	return io;
}

/* ---- client side of the terminal size (see term.h) ---- */

struct cterm {
	const struct console_io *io;
	int mode_2048;
};

/* Our terminal's size, as a CSI 8 (reply to CSI 18 t) or CSI 48 (mode 2048) report. */
static void send_size(const struct console_io *io, int report)
{
	struct winsize ws;
	char msg[64];
	int n;

	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0 || !ws.ws_row || !ws.ws_col)
		return;
	if (report == 48)
		n = snprintf(msg, sizeof(msg), "\033[48;%u;%u;%u;%ut", ws.ws_row, ws.ws_col, ws.ws_ypixel,
			     ws.ws_xpixel);
	else
		n = snprintf(msg, sizeof(msg), "\033[8;%u;%ut", ws.ws_row, ws.ws_col);
	io->send(io->ud, msg, n);
}

/* Sequences from the server: we answer the size query and do mode 2048 ourselves. */
static int client_csi(void *ud, const struct csi *c)
{
	struct cterm *t = ud;

	if (csi_cursor_shape(c) >= 0) {	/* the shape to go back to */
		far_shape = csi_cursor_shape(c);
		return 0;
	}
	if (!c->priv && !c->inter && c->final == 't' && c->nparam == 1 && c->param[0] == 18) {
		send_size(t->io, 8);
		return 1;
	}
	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		t->mode_2048 = c->final == 'h';
		if (t->mode_2048)
			send_size(t->io, 48);
		return c->nparam == 1;	/* combined with other modes: let the terminal have those */
	}
	return 0;
}

#define CONSOLE_EV_MAX	384	/* the forwards' descriptors: as many as the event loop holds */

struct link_info console_link = LINK_UNKNOWN;
struct client_auth *console_auth;
int console_saw_box;
/* The forwards' login counts for this console: the token the box gave them, presented once the
 * box has had our own keys ("none" sent) and hasn't logged us in by one. */
static const char *via_token;
static int via_sent, logged_in_here;

static void via_send(const struct console_io *io)
{
	char osc[80];
	int n;

	if (!via_token || via_sent || logged_in_here || !console_auth || !console_auth->done)
		return;
	via_sent = 1;
	n = snprintf(osc, sizeof(osc), AUTH_OSC "via=%s\a", via_token);
	if (n > 0 && (size_t)n < sizeof(osc))
		io->send(io->ud, osc, (size_t)n);
}

void console_via(const struct console_io *io, const char *token)
{
	via_token = token;
	via_send(io);
}

/*
 * What console_prefetch() read before console_loop(): kept as it came, for console_loop to take
 * first; the auth messages in it already answered (pre_answered of them, which it then skips).
 */
static struct {
	char buf[16384];
	size_t len, off;
	int gone;		/* the far end closed after it */
	struct link_scan ls;
	int answered;
} pre;

/* The box's key-login messages (clientauth.h): the answers go back as they came, in AUTH_OSC. */
static void auth_messages(const struct console_io *io, struct link_scan *ls)
{
	char msg[200], reply[1100], osc[1200];
	int n;

	while (link_scan_auth(ls, msg, sizeof(msg))) {
		if (ls != &pre.ls && pre.answered > 0) {
			pre.answered--;	/* answered before console_loop() */
			continue;
		}
		if (ls == &pre.ls)
			pre.answered++;
		if (!console_auth)
			continue;
		switch (ca_answer(console_auth, msg, reply, sizeof(reply))) {
		case CA_REPLY:
			if (!strcmp(reply, "none") && console_auth->hint[0])
				fprintf(stderr, "\r\n[%s] %s\r\n", prog, console_auth->hint);
			n = snprintf(osc, sizeof(osc), AUTH_OSC "%s\a", reply);
			if (n > 0 && (size_t)n < sizeof(osc))
				io->send(io->ud, osc, (size_t)n);
			via_send(io);	/* after "none": the forwards' token, if they are logged in already */
			break;
		case CA_OFF:
			via_send(io);	/* a box that takes no keys still takes the forwards' token */
			break;
		case CA_OK:
			logged_in_here = 1;
			if (client_verbose)
				fprintf(stderr, "\r\n[%s] logged in as %s with %s\r\n", prog, console_auth->user, reply);
			break;
		default:
			break;
		}
	}
}

int console_prefetch(const struct console_io *io)
{
	char lbuf[sizeof(pre.buf) + LINK_SCAN_SLACK];
	size_t room = sizeof(pre.buf) - pre.len;
	ssize_t n;
	int found = 0;

	if (pre.gone)
		return -1;
	if (room == 0)
		return 1;	/* it waits in the link until console_loop(): nothing more to read here */
	n = io->recv(io->ud, pre.buf + pre.len, room);
	if (n < 0) {
		pre.gone = 1;
		return -1;
	}
	link_scan_feed(&pre.ls, pre.buf + pre.len, (size_t)n, lbuf, &found);
	pre.len += (size_t)n;
	if (found & AUTH_FOUND)
		auth_messages(io, &pre.ls);
	return 0;
}

int console_loop(const struct console_io *io, const char *no_output_hint)
{
	struct link_scan ls = { 0 };
	int link_shown = -1, link_done = 0;
	int at_line_start = 1, tilde = 0, received = 0, wfd;
	static const char refused[] = "\r\nbtconsole: refused: ";
	char first[sizeof(refused) - 1];	/* the start of what came: a refusal is a failure */
	size_t nfirst = 0;
	char buf[4096];
	uint8_t obuf[sizeof(buf) + LINK_SCAN_SLACK + CSI_SCAN_SLACK];
	char lbuf[sizeof(buf) + LINK_SCAN_SLACK];
	struct csi_scan scan = { .hold = 1 };
	struct cterm term = { .io = io };
	struct esc_track et = { 0 };
	sigset_t winch;

	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
		struct termios raw = saved_tio;

		cfmakeraw(&raw);
		tio_saved = 1;
		atexit(restore_tty);
		/* raw mode turns ^C into a key for the far end; these come from outside */
		signal(SIGTERM, restore_and_die);
		signal(SIGHUP, restore_and_die);
		signal(SIGINT, restore_and_die);
		signal(SIGQUIT, restore_and_die);
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
		pend_on = isatty(STDOUT_FILENO);
	}
	signal(SIGPIPE, SIG_IGN);

	/* Window size changes, for mode 2048. */
	sigemptyset(&winch);
	sigaddset(&winch, SIGWINCH);
	sigprocmask(SIG_BLOCK, &winch, NULL);
	wfd = signalfd(-1, &winch, SFD_CLOEXEC);

	if (console_link.encrypted == 0)	/* no need to wait for the server to say so */
		link_news(prog, &console_link, NULL, &link_shown);

	for (;;) {
		/* after the console's own three: the forwards' (-L), whose event loop this runs */
		struct pollfd p[3 + CONSOLE_EV_MAX] = {
			{ .fd = STDIN_FILENO, .events = POLLIN },
			{ .fd = io->fd, .events = POLLIN },
			{ .fd = wfd, .events = POLLIN },
		};
		int stashed = pre.off < pre.len || pre.gone;
		int more = stashed || (io->pending && io->pending(io->ud));
		int wait = more ? 0 : scan.len || (ls.have && !ls.in_report) ? FLUSH_MS : -1, timeout = wait;
		int nev;

		if (pend && !pend_shown) {	/* when the cursor would change */
			long long left = PENDING_MS - (now_ms() - pend_since);

			left = left < 0 ? 0 : left;
			if (timeout < 0 || left < timeout)
				timeout = (int)left;
		}
		nev = ev_fill(p + 3, CONSOLE_EV_MAX, &timeout);
		long long t0 = now_ms();
		ssize_t n;
		int r = poll(p, 3 + nev, timeout);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		ev_dispatch(p + 3, nev);
		if (pend && !pend_shown && now_ms() - pend_since >= PENDING_MS) {
			if (out_between(&out_at)) {
				char seq[8];

				write_all(STDOUT_FILENO, seq, cursor_shape_seq(seq, pending_shape(far_shape)));
				pend_shown = 1;
			} else {
				pend = 0;	/* the far end stopped inside a sequence: leave it */
			}
		}
		if (r == 0 && !more && wait >= 0 && now_ms() - t0 >= wait) {
			/* an unfinished escape sequence: it wasn't one of ours */
			n = link_scan_flush(&ls, lbuf);
			n = csi_feed(&scan, (uint8_t *)lbuf, n, obuf, client_csi, &term);
			term_out(obuf, n);
			n = csi_flush(&scan, obuf);
			term_out(obuf, n);
			continue;
		}
		if (wfd >= 0 && p[2].revents) {
			struct signalfd_siginfo si;

			if (read(wfd, &si, sizeof(si)) == sizeof(si) && term.mode_2048)
				send_size(io, 48);
		}
		if (p[1].revents || more) {
			if (pre.off < pre.len) {	/* what console_prefetch() read, first */
				n = pre.len - pre.off < sizeof(buf) ? pre.len - pre.off : sizeof(buf);
				memcpy(buf, pre.buf + pre.off, (size_t)n);
				pre.off += (size_t)n;
			} else {
				n = pre.gone ? -1 : io->recv(io->ud, buf, sizeof(buf));
			}
			if (n < 0) {
				restore_tty();
				if (client_verbose)
					fprintf(stderr, "\r\n[%s] connection closed\r\n", prog);
				else
					fprintf(stderr, "\r\n");
				if (!received && no_output_hint)
					fprintf(stderr, "  (%s)\n", no_output_hint);
				if (nfirst == sizeof(first) && !memcmp(first, refused, sizeof(first)))
					return 1;
				return received || !no_output_hint ? 0 : 1;
			}
			if (n > 0) {
				int found = 0;
				size_t take = sizeof(first) - nfirst < (size_t)n ? sizeof(first) - nfirst : (size_t)n;

				memcpy(first + nfirst, buf, take);
				nfirst += take;
				received = 1;
				pend = 0;	/* the keys got through */
				cursor_back();
				n = link_scan_feed(&ls, buf, n, lbuf, &found);
				if (found & AUTH_FOUND)
					auth_messages(io, &ls);
				if (found & LINK_FOUND) {
					link_news(prog, &console_link, ls.report, &link_shown);
					link_done = 1;
					console_saw_box = 1;	/* only btconsole serve sends it */
				} else if (!link_done && !ls.have && !ls.in_report) {
					/* output, and no report before it: all we know is what we saw */
					link_news(prog, &console_link, NULL, &link_shown);
					link_done = 1;
				}
				n = csi_feed(&scan, (uint8_t *)lbuf, n, obuf, client_csi, &term);
				term_out(obuf, n);
			}
		}
		if (p[0].revents) {
			char out[2 * sizeof(buf)];
			size_t o = 0;
			ssize_t i;

			n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				break;
			for (i = 0; i < n; i++) {
				char c = buf[i];

				if (tilde) {
					tilde = 0;
					at_line_start = 0;
					if (c == '.') {
						io->send(io->ud, out, o);
						restore_tty();
						if (client_verbose)
							fprintf(stderr, "\r\n[%s] closed\r\n", prog);
						else
							fprintf(stderr, "\r\n");
						return 0;
					}
					if (c != '~')
						out[o++] = '~';
				} else if (at_line_start && c == '~' && !et.state) {
					tilde = 1;
					continue;
				}
				out[o++] = c;
				if (!esc_track(&et, c))
					at_line_start = (c == '\r' || c == '\n');
			}
			if (o && pend_on && !pend) {
				pend = 1;
				pend_since = now_ms();
			}
			if (o && io->send(io->ud, out, o) < 0)
				break;
		}
	}
	restore_tty();
	return 0;
}

/* ---- the pong line ---- */

static void fmt_uptime(long long s, char *out, size_t len)
{
	if (s < 0)
		snprintf(out, len, "?");
	else if (s >= 86400)
		snprintf(out, len, "%lldd %lldh", s / 86400, s % 86400 / 3600);
	else if (s >= 3600)
		snprintf(out, len, "%lldh %lldm", s / 3600, s % 3600 / 60);
	else
		snprintf(out, len, "%lldm", s / 60);
}

/* "btconsole-pong k=v ..." -> a readable description. */
void describe_pong(const char *line, char *out, size_t len)
{
	char host[128] = "?", version[64] = "", up[32];
	long long uptime = -1;
	int sessions = -1, enrolled = 1;
	const char *p;

	if ((p = strstr(line, "host=")))
		sscanf(p + 5, "%127s", host);
	if ((p = strstr(line, "version=")))
		sscanf(p + 8, "%63s", version);
	text_clean(host);	/* the box's words, on our terminal */
	text_clean(version);
	if ((p = strstr(line, "uptime=")))
		uptime = strtol(p + 7, NULL, 10);
	if ((p = strstr(line, "sessions=")))
		sessions = atoi(p + 9);
	if (strstr(line, "enrolled=no"))
		enrolled = 0;
	if (!enrolled) {
		snprintf(out, len, "host %s (this device isn't enrolled: it gets a passkey prompt first)", host);
		return;
	}
	if (strstr(line, "access=no")) {
		snprintf(out, len, "host %s (its access list gives this device no console)", host);
		return;
	}
	fmt_uptime(uptime, up, sizeof(up));
	snprintf(out, len, "host %s, btconsole %s, up %s, %d session%s open", host, version, up, sessions,
		 sessions == 1 ? "" : "s");
}
