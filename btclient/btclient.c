// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btclient: the console client and nothing else, for machines where every kilobyte counts.
 *
 *   btclient [options] ADDRESS [CHANNEL]     open the console ("~." at the start of a line quits)
 *   btclient -P [options] ADDRESS|NAME       pair with the box first
 *   btclient -S                              list the boxes in range
 *
 * It connects to a btconsole serve box by address, over the box's L2CAP channel (Bluetooth LE),
 * RFCOMM or the GATT service, and relays this terminal. With the Makefile's KEYS it logs in with
 * an ssh key. It has no hosts file, no BLE serial adapters, no port forwarding and no ping:
 * btconsole has those.
 *
 * Every link is one the kernel was asked to encrypt, the GATT service's too, which needs the key of
 * a pairing: where btclient looks after the adapter it connects only to a box it has a key for. Where
 * bluetoothd or btconsole serve runs, the kernel has it from them. Where neither runs, btclient
 * loads the stored keys itself, and scans (-S) and pairs (-P): own.c.
 *
 * The code in this file uses no stdio. The GATT client and the key login are btconsole's sources
 * and do; printf.c stands in for the C library's printf there.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#include "btclient.h"
#include "../src/term.h"

/*
 * What can be built in on top, from btconsole's own sources (the Makefile's GATT=1 and KEYS=1):
 * each brings stdio and more with it, and the sizes say so.
 *   BTCLIENT_GATT   the box's GATT service (Nordic UART) when neither stream opens
 *   BTCLIENT_KEYS   a login with an ssh key (-u USER, -I FILE; ssh-agent, ~/.ssh/id_ed25519, id_ecdsa)
 */
#ifdef BTCLIENT_GATT
#include "../src/ble.h"
static struct gatt gatt;
static int gatt_on;
#endif
#ifdef BTCLIENT_KEYS
#include "../src/clientauth.h"
static struct client_auth ca;
#endif

#ifndef VERSION
#define VERSION "0.1"
#endif

#define DEFAULT_CHANNEL		22
#define DEFAULT_PSM		0xc3
#define KMSG_REPLAY_MARKER	"\033]btconsole;kmsg-replay\007"

#define HEAD_START_MS	500	/* the L2CAP channel alone, before RFCOMM starts too */
#define LE_TIMEOUT_MS	20000	/* the kernel would wait 30 to 45 s */
#define FLUSH_MS	30	/* an unfinished escape sequence waits this long for its end */

/* ---- saying things, without stdio ---- */

int write_full(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

void say(const char *s, ...)
{
	char line[400];
	size_t n = 0, l;
	va_list ap;

	va_start(ap, s);
	for (; s; s = va_arg(ap, const char *)) {
		l = strlen(s);
		if (l > sizeof(line) - n)
			l = sizeof(line) - n;
		memcpy(line + n, s, l);
		n += l;
	}
	va_end(ap);
	write_full(STDERR_FILENO, line, n);
}

size_t put_num(char *p, unsigned v)
{
	char tmp[10];
	size_t n = 0, i;

	do
		tmp[n++] = (char)('0' + v % 10);
	while (v /= 10);
	for (i = 0; i < n; i++)
		p[i] = tmp[n - 1 - i];
	return n;
}

/* Why a connection failed: the errors Bluetooth sockets give, in words; the rest by number. */
static const char *why(int e)
{
	static char other[20] = "error ";

	switch (e) {
	case EHOSTDOWN:
	case ETIMEDOUT:
	case EHOSTUNREACH:
		return "no answer (out of range, switched off, not connectable, or not paired with this machine)";
	case ECONNREFUSED:
		return "refused (nothing listens there, or the box is busy)";
	case EACCES:
	case ECONNRESET:
	case EPERM:
		return "not allowed (pair the two first)";
	case EAFNOSUPPORT:
	case EPROTONOSUPPORT:
		return "this kernel doesn't have it";
	case ENETDOWN:
	case ENODEV:
	case EADDRNOTAVAIL:
		return "no Bluetooth adapter that is switched on";
	case EBUSY:
		return "busy (a connection to the box is still closing, or something else holds one)";
	}
	other[6 + put_num(other + 6, (unsigned)e)] = 0;
	return other;
}

/* ---- the arguments ---- */

char *put_addr(char *p, const uint8_t a[6])
{
	int i;

	for (i = 5; i >= 0; i--) {
		*p++ = "0123456789ABCDEF"[a[i] >> 4];
		*p++ = "0123456789ABCDEF"[a[i] & 15];
		if (i)
			*p++ = ':';
	}
	return p;
}

int hex(char c)
{
	return bt_hex(c);
}

int parse_addr(const char *s, bdaddr_t *ba)
{
	return str2ba(s, ba);
}

/* A number, decimal or 0x hex, up to MAX; -1 if it isn't one. */
static long parse_num(const char *s, long max)
{
	int base = 10, d;
	long v = 0;

	if (s[0] == '0' && (s[1] | 0x20) == 'x') {
		base = 16;
		s += 2;
	}
	if (!*s)
		return -1;
	for (; *s; s++) {
		d = hex(*s);
		if (d < 0 || d >= base)
			return -1;
		v = v * base + d;
		if (v > max)
			return -1;
	}
	return v;
}

static const char usage[] =
	"btclient " VERSION ": a small console client for btconsole serve\n"
	"\n"
	"usage: btclient [options] ADDRESS [CHANNEL]   open the console\n"
	"       btclient -P [options] ADDRESS|NAME     pair with the box, then open the console\n"
	"       btclient -S [-i hciN]                  list the btconsole boxes in range\n"
	"\n"
	"  ADDRESS   the box's Bluetooth address (AA:BB:CC:DD:EE:FF)\n"
	"  NAME      with -P: the box's name, or a part of it that only one box has\n"
	"  CHANNEL   the box's RFCOMM channel (default 22)\n"
	"  -P        pair with the box first. The box must be in pairing mode\n"
	"  -S        scan for a few seconds and list the boxes found\n"
	"  -c        use RFCOMM only\n"
	"  -l        use Bluetooth LE only\n"
	"  -r        ADDRESS is an LE random address (implies -l)\n"
	"  -p PSM    the PSM of the box's L2CAP channel, if it is not 0xc3\n"
	"  -i hciN   use this adapter (default: the first)\n"
#ifdef BTCLIENT_KEYS
	"  -u USER   log in as USER with an ssh key\n"
	"  -I FILE   offer this key file first\n"
#endif
	"  -k        print the kernel log that the box has buffered (a box run with --kmsg)\n"
	"  -s DIR    the directory that holds btclient's pairing keys (default " DEFAULT_STORE ")\n"
	"  -V        print the version\n"
	"\n"
	"-P and -S need root, and work where no bluetoothd and no btconsole serve manages\n"
	"the adapter. Type \"~.\" at the start of a line to quit.\n";

/* ---- connecting ---- */

enum { LE, RF };

struct target {
	bdaddr_t addr, src;	/* src: the adapter to connect from (-i), or none */
	int random, channel, psm;
};

/* Start a connect; a socket to poll for POLLOUT, or -errno. */
static int start(const struct target *t, int how)
{
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd, e;

	if (how == RF) {
		struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_bdaddr = t->src };

		fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_RFCOMM);
		if (fd < 0)
			return -errno;
		/* no encryption asked for, no connect: a socket that can't be told isn't used without */
		if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) == 0 &&
		    (!bacmp(&t->src, &bt_addr_any) || bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0)) {
			a.rc_bdaddr = t->addr;
			a.rc_channel = (uint8_t)t->channel;
			if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 || errno == EINPROGRESS)
				return fd;
		}
	} else {
		struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = t->src,
					 .l2_bdaddr_type = BDADDR_LE_PUBLIC };

		fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);
		if (fd < 0)
			return -errno;
		/* bound to an LE address type: that is what makes the connect an LE one */
		if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
		    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) == 0) {
			a.l2_psm = htole16((uint16_t)t->psm);
			a.l2_bdaddr = t->addr;
			a.l2_bdaddr_type = t->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;
			if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 || errno == EINPROGRESS)
				return fd;
		}
	}
	e = errno;
	close(fd);
	return -e;
}

/*
 * The L2CAP channel and RFCOMM, as btconsole races them: the channel first, RFCOMM after a head
 * start or at once when the channel fails, and the first to open wins. MODES: bits 1 << LE and
 * 1 << RF. The open socket (blocking), and *how; or -1 with err[] saying why each failed (0: not
 * tried).
 */
static int race(const struct target *t, int modes, int *how, int err[2])
{
	int fd[2] = { -1, -1 }, todo = modes, busy = 0, i, head;

	err[LE] = err[RF] = 0;
	head = modes == 3 ? HEAD_START_MS : -1;
	for (;;) {
		struct pollfd p[2];
		int at[2], n = 0, r, timeout;

		/* the first one now, the second when its time has come or the first is gone */
		for (i = 0; i < 2; i++) {
			if (!(todo & 1 << i) || (i == RF && head >= 0 && fd[LE] >= 0))
				continue;
			todo &= ~(1 << i);
			fd[i] = start(t, i);
			if (fd[i] < 0)
				err[i] = -fd[i];
		}
		for (i = 0; i < 2; i++)
			if (fd[i] >= 0) {
				at[n] = i;
				p[n++] = (struct pollfd){ .fd = fd[i], .events = POLLOUT };
			}
		if (!n)
			return -1;
		timeout = (todo & 1 << RF) ? head : fd[LE] >= 0 ? LE_TIMEOUT_MS : -1;
		r = poll(p, (nfds_t)n, timeout);
		if (r < 0 && errno != EINTR)
			return -1;
		if (r == 0) {
			if (todo & 1 << RF) {
				head = -1;	/* the head start is over */
			} else {
				close(fd[LE]);
				fd[LE] = -1;
				err[LE] = ETIMEDOUT;
			}
			continue;
		}
		for (i = 0; r > 0 && i < n; i++) {
			socklen_t len = sizeof(int);
			int e = 0, k = at[i];

			if (!p[i].revents)
				continue;
			if (getsockopt(fd[k], SOL_SOCKET, SO_ERROR, &e, &len) < 0)
				e = errno;
			if (!e) {
				if (fd[!k] >= 0)
					close(fd[!k]);	/* the loser, before anything is sent */
				fcntl(fd[k], F_SETFL, fcntl(fd[k], F_GETFL) & ~O_NONBLOCK);
				*how = k;
				return fd[k];
			}
			close(fd[k]);
			fd[k] = -1;
			err[k] = e;
			/* RFCOMM, busy: the last connection to the box is still closing */
			if (k == RF && e == EBUSY && busy++ < 5) {
				poll(NULL, 0, 1000);
				todo |= 1 << RF;
				head = -1;
			}
		}
	}
}

/* ---- the session ---- */

/* To the box and from it: the socket, or the GATT service's characteristics. */
static int link_write(int fd, const void *buf, size_t n)
{
#ifdef BTCLIENT_GATT
	if (gatt_on)
		return gatt_send(&gatt, buf, n);
#endif
	return write_full(fd, buf, n);
}

/* > 0: that many bytes; 0: nothing this time; < 0: the box is gone. */
static ssize_t link_read(int fd, void *buf, size_t n)
{
	ssize_t r;

#ifdef BTCLIENT_GATT
	if (gatt_on)
		return gatt_recv(&gatt, buf, n);
#endif
	r = read(fd, buf, n);
	return r > 0 ? r : -1;
}

static int link_pending(void)
{
#ifdef BTCLIENT_GATT
	return gatt_on && gatt.qlen;
#else
	return 0;
#endif
}

static struct termios saved_tio;
static int tio_saved;

static void tty_restore(void)
{
	if (tio_saved)
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
	tio_saved = 0;
}

static void tty_raw(void)
{
	struct termios raw;

	if (tcgetattr(STDIN_FILENO, &saved_tio) < 0)
		return;		/* not a terminal */
	raw = saved_tio;
	raw.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
	raw.c_oflag &= ~(tcflag_t)OPOST;
	raw.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
	raw.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
	raw.c_cflag |= CS8;
	raw.c_cc[VMIN] = 1;
	raw.c_cc[VTIME] = 0;
	tio_saved = 1;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
}

struct session {
	int fd;
	int mode_2048;
};

/* This terminal's size, as a CSI 8 (the answer to CSI 18 t) or CSI 48 (mode 2048) report. */
static void send_size(const struct session *s, int report)
{
	struct winsize ws;
	char msg[48] = "\033[";
	size_t n = 2;

	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0 || !ws.ws_row || !ws.ws_col)
		return;
	n += put_num(msg + n, (unsigned)report);
	msg[n++] = ';';
	n += put_num(msg + n, ws.ws_row);
	msg[n++] = ';';
	n += put_num(msg + n, ws.ws_col);
	if (report == 48) {
		msg[n++] = ';';
		n += put_num(msg + n, ws.ws_ypixel);
		msg[n++] = ';';
		n += put_num(msg + n, ws.ws_xpixel);
	}
	msg[n++] = 't';
	link_write(s->fd, msg, n);
}

/* The box's sequences: the size query and mode 2048 are answered here (term.h). */
static int on_csi(void *ud, const struct csi *c)
{
	struct session *s = ud;

	if (!c->priv && !c->inter && c->final == 't' && c->nparam == 1 && c->param[0] == 18) {
		send_size(s, 8);
		return 1;
	}
	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		s->mode_2048 = c->final == 'h';
		if (s->mode_2048)
			send_size(s, 48);
		return c->nparam == 1;	/* with other modes: the terminal gets those */
	}
	return 0;
}

/*
 * The box's own messages, ESC ] btconsole; ... BEL, taken out of what goes to the terminal. The
 * one this client reads is the link report (src/link.h): how the link is protected.
 */
static const char OSC[] = "\033]btconsole;";
#define OSC_LEN		(sizeof(OSC) - 1)
#define OSC_SLACK	OSC_LEN

struct osc {
	size_t have;	/* bytes of OSC matched, and held back */
	int in;		/* in a message */
	size_t len;
	char msg[200];
	int fd;		/* where an answer goes */
	int reported;	/* the box's link report came */
};

/* The value of KEY= in the report S, or NULL. */
static const char *field(const char *s, const char *key)
{
	size_t kl = strlen(key);

	for (; *s; s++)
		if (!strncmp(s, key, kl) && s[kl] == '=')
			return s + kl + 1;
	return NULL;
}

/* Warn unless the box says Secure Connections and a full key; the kernel already saw to encryption. */
static void link_report(char *m)
{
	const char *enc = field(m, "encryption"), *size = field(m, "keysize");
	int weak = !enc || strncmp(enc, "sc", 2), ks = 0;
	char *p;

	for (; size && *size >= '0' && *size <= '9'; size++)
		ks = ks * 10 + (*size - '0');
	if (ks > 0 && ks < 16)
		weak = 1;
	if (!weak)
		return;
	for (p = m; *p; p++)	/* the box's words, on our terminal */
		if (*p < 0x20 || *p > 0x7e)
			*p = '?';
	say("\r\n[btclient] WARNING: this link is ", enc && !strncmp(enc, "none", 4) ? "NOT ENCRYPTED" :
	    "only weakly protected", ": anyone in radio range may be able to read it.\r\n[btclient] The box says: ",
	    m, "\r\n\r\n", NULL);
}

#ifdef BTCLIENT_KEYS
/* The box's side of a key login (src/clientauth.h): the answer goes back as it came. */
static void auth_message(int fd, const char *msg)
{
	char reply[1100];

	if (ca_answer(&ca, msg, reply, sizeof(reply)) != CA_REPLY)
		return;
	if (!strcmp(reply, "none") && ca.hint[0])
		say("\r\n[btclient] ", ca.hint, "\r\n", NULL);
	link_write(fd, AUTH_OSC, sizeof(AUTH_OSC) - 1);
	link_write(fd, reply, strlen(reply));
	link_write(fd, "\a", 1);
}
#endif

/* N bytes from the box; what is for the terminal goes to OUT (n + OSC_SLACK bytes). */
static size_t osc_feed(struct osc *o, const char *in, size_t n, char *out)
{
	size_t i, k = 0;

	for (i = 0; i < n; i++) {
		char c = in[i];

		if (o->in) {
			if (c != '\a') {
				if (o->len < sizeof(o->msg) - 1)
					o->msg[o->len++] = c;
				continue;
			}
			o->msg[o->len] = 0;
			o->in = 0;
			if (!strncmp(o->msg, "link ", 5)) {
				o->reported = 1;
				link_report(o->msg + 5);
			}
#ifdef BTCLIENT_KEYS
			else if (!strncmp(o->msg, "auth ", 5))
				auth_message(o->fd, o->msg + 5);
#endif
			continue;
		}
		if (c == OSC[o->have]) {
			if (++o->have == OSC_LEN) {
				o->have = 0;
				o->in = 1;
				o->len = 0;
			}
			continue;
		}
		memcpy(out + k, OSC, o->have);	/* not one of ours after all */
		k += o->have;
		o->have = c == OSC[0];
		if (!o->have)
			out[k++] = c;
	}
	return k;
}

static size_t osc_flush(struct osc *o, char *out)
{
	size_t k = o->have;

	memcpy(out, OSC, k);
	o->have = 0;
	return k;
}

/* Relay until "~.", the end of input, a signal or the box closing. The exit status. */
static int session(int fd, int how)
{
	struct session s = { .fd = fd };
	struct csi_scan scan = { .hold = 1 };
	struct esc_track et = { 0 };
	struct osc osc = { .fd = fd };
	int at_line_start = 1, tilde = 0, received = 0, sfd, status = 0;
	char buf[2048], mid[sizeof(buf) + OSC_SLACK];
	uint8_t obuf[sizeof(mid) + CSI_SCAN_SLACK];
	sigset_t sigs;
	size_t k;

	/* no handlers: the signals that would end us, and the window's size changing, come by signalfd */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGPIPE);
	sigprocmask(SIG_BLOCK, &sigs, NULL);	/* a write to a closed pipe: an error, not a signal */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGWINCH);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGQUIT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	tty_raw();

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = STDIN_FILENO, .events = POLLIN },
			{ .fd = fd, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
		};
		ssize_t n;
		int more = link_pending();
		int r = poll(p, 3, more ? 0 : osc.have || scan.len ? FLUSH_MS : -1);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0 && !more) {	/* an unfinished escape sequence: it wasn't one of ours */
			k = osc_flush(&osc, mid);
			k = csi_feed(&scan, (uint8_t *)mid, k, obuf, on_csi, &s);
			k += csi_flush(&scan, obuf + k);
			write_full(STDOUT_FILENO, obuf, k);
			continue;
		}
		if (p[2].revents) {
			struct signalfd_siginfo si;

			if (read(sfd, &si, sizeof(si)) == sizeof(si)) {
				if (si.ssi_signo != SIGWINCH) {
					status = 128 + (int)si.ssi_signo;
					break;
				}
				if (s.mode_2048)
					send_size(&s, 48);
			}
		}
		if (p[1].revents || more) {
			n = link_read(fd, buf, sizeof(buf));
			if (n < 0) {
				tty_restore();
				say("\r\n", NULL);
				if (!received) {
					say("btclient: closed before any output", how == RF ?
					    ": is this device paired with the box? Its log says why" : "", "\n", NULL);
					return 1;
				}
				return 0;
			}
			if (n > 0) {
				received = 1;
				k = osc_feed(&osc, buf, (size_t)n, mid);
				if (k && !osc.reported) {
					/* a box says how the link is protected before anything else: this one didn't
					 * (one run with --no-winsize doesn't either; its refusal of a session isn't a session) */
					osc.reported = 1;
					if (k < 20 || memcmp(mid, "\r\nbtconsole: refused", 20))
						say("\r\n[btclient] WARNING: the box didn't say how this link is protected. "
						    "Think before typing a password.\r\n\r\n", NULL);
				}
				k = csi_feed(&scan, (uint8_t *)mid, k, obuf, on_csi, &s);
				write_full(STDOUT_FILENO, obuf, k);
			}
		}
		if (p[0].revents) {
			ssize_t i;

			n = read(STDIN_FILENO, buf, sizeof(buf) / 2);
			if (n <= 0)
				break;
			/* "~." at the start of a line quits, "~~" is a tilde; keys' own sequences aren't typing */
			for (i = 0, k = 0; i < n; i++) {
				char c = buf[i];

				if (tilde) {
					tilde = 0;
					at_line_start = 0;
					if (c == '.') {
						link_write(fd, mid, k);
						tty_restore();
						say("\r\n", NULL);
						return 0;
					}
					if (c != '~')
						mid[k++] = '~';
				} else if (at_line_start && c == '~' && !et.state) {
					tilde = 1;
					continue;
				}
				mid[k++] = c;
				if (!esc_track(&et, (uint8_t)c))
					at_line_start = c == '\r' || c == '\n';
			}
			if (k && link_write(fd, mid, k) < 0)
				break;
		}
	}
	tty_restore();
	return status;
}

int own_adapter(int index, bdaddr_t *addr)
{
	struct hci_dev_info di;
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI), r;

	if (fd < 0)
		return -1;
	memset(&di, 0, sizeof(di));
	di.dev_id = (uint16_t)index;
	r = ioctl(fd, HCIGETDEVINFO, &di);
	close(fd);
	if (r < 0)
		return -1;
	*addr = di.bdaddr;
	return 0;
}

#ifdef BTCLIENT_GATT
/* A connect to the box over LE, PSM 0 for its ATT channel, with LE_TIMEOUT_MS to finish: the socket, or -errno. */
static int le_connect(const struct target *t, unsigned psm)
{
	struct pollfd p = { .events = POLLOUT };
	char address[18];
	int e;

	ba2str(&t->addr, address);
	p.fd = ble_connect_start(bacmp(&t->src, &bt_addr_any) ? &t->src : NULL, address, t->random, psm);
	if (p.fd < 0)
		return p.fd;
	e = poll(&p, 1, LE_TIMEOUT_MS) > 0 ? ble_connect_finish(p.fd) : -ETIMEDOUT;
	if (e) {
		close(p.fd);
		return e;
	}
	return p.fd;
}

/*
 * Neither stream opened: the box's GATT service. It names the L2CAP channel's PSM: where that is
 * another than the one tried, the channel after all; else the service itself, as a phone's
 * terminal app would use it. The socket, or -1.
 */
static int service(const struct target *t, const char *who, int *err)
{
	struct gatt_want want = { 0 };
	int att = le_connect(t, 0), fd, ok;

	if (att < 0) {
		*err = -att;
		return -1;
	}
	gatt.fd = att;
	/*
	 * An ATT channel opens on a link that isn't encrypted, and a box asks for encryption itself; a
	 * device that only says it is the box wouldn't. So ask here, as the two streams do, before a
	 * login prompt can cross it.
	 */
	if (gatt_encrypt(&gatt) < 0) {
		struct bt_security sec = { 0 };
		socklen_t len = sizeof(sec);
		int e = errno;

		/* EINVAL is also the kernel's answer when the link is encrypted already (the channel that
		 * was tried first saw to it): then the link's own level says so, and nothing else will do */
		if (e != EINVAL || getsockopt(att, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) < 0 ||
		    sec.level < BT_SECURITY_MEDIUM) {
			*err = e;
			close(att);
			return -1;
		}
	}
	ok = gatt_setup(&gatt, &want) == 0;
	if (ok && gatt.psm) {	/* found, and nothing subscribed to yet */
		if (gatt.psm != (unsigned)t->psm && (fd = le_connect(t, gatt.psm)) >= 0) {
			close(att);
			return fd;
		}
		want.no_channel = 1;
		gatt.psm = 0;
		ok = gatt_setup(&gatt, &want) == 0;
	}
	if (!ok) {
		say("btclient: ", who, ": its GATT service: ", gatt.err, "\n", NULL);
		close(att);
		*err = 0;	/* said */
		return -1;
	}
	gatt_on = 1;
	return att;
}
#endif

int main(int argc, char **argv)
{
	struct target t = { .channel = DEFAULT_CHANNEL, .psm = DEFAULT_PSM };
	int modes = 1 << LE | 1 << RF, dmesg = 0, how = LE, err[2], fd, i;
	const char *who = NULL, *channel = NULL, *store = NULL;
	int adapter = -1, pairing = 0, scanning = 0, named = 0, own;
	long v;
#ifdef BTCLIENT_KEYS
	const char *user = NULL, *identity = NULL;
	char msg[1100], address[18];
#endif

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (a[0] != '-' || !a[1]) {
			if (!who)
				who = a;
			else if (!channel)
				channel = a;
			else
				goto bad;
			continue;
		}
		for (a++; *a; a++) {
			switch (*a) {
			case 'c': modes = 1 << RF; break;
			case 'l': modes = 1 << LE; break;
			case 'r': t.random = 1; modes = 1 << LE; break;
			case 'k': dmesg = 1; break;
			case 'P': pairing = 1; break;
			case 'S': scanning = 1; break;
			case 'i':
			case 's':
				if (i + 1 >= argc || a[1])
					goto bad;
				if (*a == 's') {
					store = argv[++i];
					if (strlen(store) > 150)
						goto bad;
					break;
				}
				i++;
				v = parse_num(argv[i] + (strncmp(argv[i], "hci", 3) ? 0 : 3), 99);
				if (v < 0 || own_adapter((int)v, &t.src) < 0) {
					say("btclient: -i ", argv[i], ": no such adapter (hci0, hci1, ...)\n", NULL);
					return 2;
				}
				adapter = (int)v;
				break;
			case 'p':
				v = i + 1 < argc && !a[1] ? parse_num(argv[++i], 0xff) : -1;
				if (v < 0x80) {
					say("btclient: -p: an LE PSM, 0x80 to 0xff\n", NULL);
					return 2;
				}
				t.psm = (int)v;
				break;
#ifdef BTCLIENT_KEYS
			case 'u':
			case 'I':
				if (i + 1 >= argc || a[1])
					goto bad;
				if (*a == 'u')
					user = argv[++i];
				else
					identity = argv[++i];
				break;
#endif
			case 'V':
				write_full(STDOUT_FILENO, "btclient " VERSION "\n", sizeof("btclient " VERSION "\n") - 1);
				return 0;
			case 'h':
				write_full(STDOUT_FILENO, usage, sizeof(usage) - 1);
				return 0;
			default:
				goto bad;
			}
		}
	}
	if (!who && !scanning)
		goto bad;
	named = who && parse_addr(who, &t.addr) < 0;
	if (named && !pairing && !scanning) {
		say("btclient: ", who, ": not an address (AA:BB:CC:DD:EE:FF). A name works with -P, to pair; "
		    "btclient -S lists the boxes in range with their addresses\n", NULL);
		return 2;
	}
	if (channel) {
		v = parse_num(channel, 30);
		if (v < 1) {
			say("btclient: channel ", channel, ": 1-30\n", NULL);
			return 2;
		}
		t.channel = (int)v;
	}

	/*
	 * The controller: with no bluetoothd and no btconsole serve on this machine it is ours to
	 * switch on and give its keys (own.c), and -P pairs. Otherwise it is theirs, or root's.
	 */
#ifdef BTCLIENT_NO_OWN
	(void)store;
	(void)adapter;
	own = OWN_THEIRS;
#else
	if (adapter < 0)
		for (adapter = 0; adapter < 15 && own_adapter(adapter, &(bdaddr_t){ { 0 } }) < 0; adapter++)
			;
	if (adapter == 15) {
		say("btclient: no Bluetooth adapter on this machine (no hci device: is its driver loaded, and its firmware?)\n", NULL);
		return 1;
	}
	own = own_setup(adapter, store);
	if (own == OWN_FAILED)
		return 1;
#endif
	if (scanning && own != OWN_OURS) {
		say("btclient: -S: ", own == OWN_THEIRS ?
		    "bluetoothd or btconsole serve looks after this adapter: scan with it (bluetoothctl: scan le)\n" :
		    "scanning needs root (sudo btclient -S), or btshare's helper for your group\n", NULL);
		return 1;
	}
	if (pairing && own != OWN_OURS) {
		say("btclient: -P: ", own == OWN_THEIRS ?
		    "bluetoothd or btconsole serve looks after this adapter: pair with it (bluetoothctl: scan le, pair ADDRESS)\n" :
		    "pairing needs root (sudo btclient -P ...), or btshare's helper for your group\n", NULL);
		return 1;
	}
#ifndef BTCLIENT_NO_OWN
	if (scanning) {
		i = own_scan(NULL, NULL, NULL) < 0;
		own_leave();
		return i;
	}
	if (named) {	/* -P NAME: find the box's address first */
		char address[18];
		int type;

		say("btclient: looking for \"", who, "\"...\n", NULL);
		if (own_scan(who, &t.addr, &type) < 0)
			return 1;
		if (type == BDADDR_LE_RANDOM) {
			t.random = 1;
			modes = 1 << LE;
		}
		*put_addr(address, t.addr.b) = 0;	/* not ba2str: that is printf */
		say("btclient: ", who, " is ", address, t.random ? " (a random address: connect with -r)" : "", "\n", NULL);
	}
#endif
	if (pairing) {
#ifndef BTCLIENT_NO_OWN
		say("btclient: pairing with ", who, " (the box must be in pairing mode: btconsole pairing --now)...\n", NULL);
		if (own_pair(&t.addr, modes == 1 << RF ? BDADDR_BREDR : t.random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC,
			     modes == 1 << RF ? t.channel : t.psm) < 0)
			return 1;
		say("btclient: paired\n", NULL);
#endif
	}
#ifndef BTCLIENT_NO_OWN
	fd = own_channel();	/* the channel that came with a pairing */
	how = modes == 1 << RF ? RF : LE;
	/*
	 * No key for this box, and the kernel would pair with whatever answers at its address, with no
	 * word here: the box itself refuses that outside pairing mode, a device in its place doesn't.
	 * And only over the kinds of link there is a key for: the other would be paired for the same way.
	 */
	if (fd < 0 && own == OWN_OURS) {
		int have = own_knows(&t.addr, store);

		if (have >= 0)
			modes &= (have & OWN_KEY_LE ? 1 << LE : 0) | (have & OWN_KEY_CLASSIC ? 1 << RF : 0);
		if (!modes) {
			say("btclient: no pairing with ", who, have ? " for that kind of link" : "",
			    " is stored here: pair first (btclient -P ", who, ", with the box in pairing mode)\n", NULL);
			own_leave();
			return 1;
		}
	}
	own_leave();
	if (fd < 0)
#endif
	fd = race(&t, modes, &how, err);
#ifdef BTCLIENT_GATT
	if (fd < 0 && (modes & 1 << LE))
		fd = service(&t, who, &err[LE]);
#endif
	if (fd < 0) {
		if (err[LE])
			say("btclient: ", who, " over LE: ", why(err[LE]), "\n", NULL);
		if (err[RF])
			say("btclient: ", who, " over RFCOMM: ", why(err[RF]), "\n", NULL);
		return 1;
	}
	/* the key login's first message, the kernel log's marker, then the CR that wakes the box's session */
#ifdef BTCLIENT_KEYS
	ba2str(&t.addr, address);
	ca_init(&ca, user, user != NULL, address, address, "console", identity);
	ca_first(&ca, msg, sizeof(msg));
	link_write(fd, AUTH_OSC, sizeof(AUTH_OSC) - 1);
	link_write(fd, msg, strlen(msg));
	link_write(fd, "\a", 1);
#endif
	if (dmesg)
		link_write(fd, KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
#ifdef BTCLIENT_KEYS
	link_write(fd, AUTH_KILL, 1);	/* a box before 0.7 takes the message as typed: this erases it */
#endif
	link_write(fd, "\r", 1);
	i = session(fd, how);
	close(fd);
	return i;
bad:
	write_full(STDERR_FILENO, usage, sizeof(usage) - 1);
	return 2;
}
