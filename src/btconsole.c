// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole: a login console over Bluetooth RFCOMM, and a client for it.
 *
 *   btconsole serve [options] [-- command ...]   run the console server (as root)
 *   btconsole pairing [options]                   pairing mode, e.g. on a button press (pairing.c)
 *   btconsole devices [untrust|remove|enrol WHO]  paired devices, by name (devices.c)
 *   btconsole passkey set|clear|status            enrolment passkey (enrol.c)
 *   btconsole NAME|ADDRESS [channel]              connect to a console ("~." quits)
 *
 * The server accepts RFCOMM connections itself and runs a getty on a pseudo-terminal for each
 * one, instead of BlueZ's rfcomm(1) approach of a getty on the kernel's /dev/rfcommN tty:
 *  - rfcomm(1) waits for its getty in a ppoll() loop with a 200 ns timeout, so it spins a CPU
 *    core for as long as a session is open. Everything here blocks in poll().
 *  - login(1) calls vhangup() on its terminal. On an RFCOMM tty a hangup closes the Bluetooth
 *    link, so the session dies as soon as a user name is entered. A pty takes the hangup.
 *  - No CONFIG_BT_RFCOMM_TTY needed, several sessions at once, and the adapter is kept
 *    connectable (page scan) through the kernel's management socket.
 *
 * Socket and SDP code follow BlueZ's tools/rfcomm.c and tools/sdptool.c (GPL-2.0-or-later).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <pwd.h>
#include <sys/stat.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/sysinfo.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>

#include <sys/un.h>

#include "bt.h"
#include "term.h"

#include "enrol.h"
#ifdef HAVE_SDBUS
#include "devices.h"
#endif

#ifndef VERSION
#define VERSION "0.1"
#endif

#define DEFAULT_CHANNEL 22
#define DEFAULT_MAX_SESSIONS 4

/*
 * The default session command: the first of these that's installed, so the same binary does the
 * usual thing on Debian-likes (util-linux agetty), OpenWrt (login.sh: a login or a root shell, as
 * system.@system[0].ttylogin says for its serial console), Alpine and other busybox systems.
 */
static const char *const default_commands[][6] = {
	{ "/sbin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/sbin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/bin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/libexec/login.sh", NULL },
	{ "/sbin/getty", "-i", "115200", "{pty}", "xterm-256color", NULL },
	{ "/bin/login", NULL },
};

static char **default_command(void)
{
	size_t i;

	for (i = 0; i < sizeof(default_commands) / sizeof(default_commands[0]); i++)
		if (access(default_commands[i][0], X_OK) == 0)
			return (char **)default_commands[i];
	return NULL;
}

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= n;
	}
	return 0;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* ---- which adapters: all, hciN, or an address ---- */

struct adapter_sel {
	const char *name;	/* as given, or NULL: all adapters */
	int by_addr;
	uint16_t index;		/* hciN */
	bdaddr_t addr;
};

/* hciN or an address; -1 if it's neither. */
static int parse_adapter(const char *s, struct adapter_sel *a)
{
	unsigned long n;
	char *end;

	memset(a, 0, sizeof(*a));
	a->name = s;
	if (str2ba(s, &a->addr) == 0) {
		a->by_addr = 1;
		return 0;
	}
	if (strncmp(s, "hci", 3))
		return -1;
	n = strtoul(s + 3, &end, 10);
	if (end == s + 3 || *end || n >= HCI_DEV_NONE)
		return -1;
	a->index = n;
	return 0;
}

/* The address of adapter hciINDEX, or -1 if there's none. */
static int index_address(uint16_t index, bdaddr_t *ba)
{
	struct hci_dev_info di;
	int fd, r;

	memset(&di, 0, sizeof(di));
	di.dev_id = index;
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	r = ioctl(fd, HCIGETDEVINFO, &di);
	close(fd);
	if (r < 0)
		return -1;
	*ba = di.bdaddr;
	return 0;
}

static int adapter_selected(const struct adapter_sel *a, uint16_t index)
{
	bdaddr_t ba;

	if (!a->name)
		return 1;
	if (!a->by_addr)
		return index == a->index;
	return index_address(index, &ba) == 0 && !bacmp(&ba, &a->addr);
}

/* ---- adapter management (kernel mgmt API) ---- */

#define MGMT_OP_READ_INDEX_LIST	0x0003
#define MGMT_OP_SET_CONNECTABLE	0x0007
#define MGMT_EV_CMD_COMPLETE	0x0001
#define MGMT_EV_CMD_STATUS	0x0002
#define MGMT_EV_INDEX_ADDED	0x0004
#define MGMT_EV_NEW_SETTINGS	0x0006
#define MGMT_SETTING_POWERED	(1 << 0)
#define MGMT_SETTING_CONNECTABLE (1 << 1)

struct mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

static int mgmt_open(void)
{
	struct sockaddr_hci addr;
	int fd;

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.hci_family = AF_BLUETOOTH;
	addr.hci_dev = HCI_DEV_NONE;
	addr.hci_channel = HCI_CHANNEL_CONTROL;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void mgmt_set_connectable(int fd, uint16_t index)
{
	struct {
		struct mgmt_hdr hdr;
		uint8_t val;
	} __attribute__((packed)) cmd = {
		{ htole16(MGMT_OP_SET_CONNECTABLE), htole16(index), htole16(1) }, 1
	};

	if (write(fd, &cmd, sizeof(cmd)) < 0)
		logmsg("hci%u: set connectable: %s", index, strerror(errno));
}

/*
 * The kernel answers "busy" while another management command for the adapter is under way, e.g.
 * bluetoothd's own changes after a power-on or a replug. Try again a second later, a few times.
 */
#define MGMT_STATUS_BUSY	0x0a
#define RETRY_MS		1000
#define RETRY_MAX		10
#define RETRY_SLOTS		8

static struct retry {
	int used;
	uint16_t index;
	int tries;
	long at;		/* now_ms() */
} retries[RETRY_SLOTS];

static void retry_later(uint16_t index)
{
	struct retry *r = NULL;
	int i;

	for (i = 0; i < RETRY_SLOTS; i++)
		if (retries[i].used && retries[i].index == index)
			r = &retries[i];
	for (i = 0; !r && i < RETRY_SLOTS; i++)
		if (!retries[i].used)
			r = &retries[i];
	if (!r) {
		logmsg("hci%u: adapter busy, not retrying (too many adapters waiting)", index);
		return;
	}
	if (!r->used) {
		r->used = 1;
		r->index = index;
		r->tries = 0;
	}
	if (++r->tries > RETRY_MAX) {
		logmsg("hci%u: adapter still busy after %d tries, giving up", index, RETRY_MAX);
		r->used = 0;
		return;
	}
	r->at = now_ms() + RETRY_MS;
	logmsg("hci%u: adapter busy, trying again in %d s", index, RETRY_MS / 1000);
}

static void retry_done(uint16_t index)
{
	int i;

	for (i = 0; i < RETRY_SLOTS; i++)
		if (retries[i].used && retries[i].index == index)
			retries[i].used = 0;
}

/* Send the retries that are due. The time until the next one, for poll(), or -1. */
static int retry_run(int fd)
{
	long now = now_ms(), next = -1;
	int i;

	for (i = 0; i < RETRY_SLOTS; i++) {
		if (!retries[i].used || retries[i].at == LONG_MAX)
			continue;
		if (retries[i].at <= now) {
			retries[i].at = LONG_MAX;	/* until the answer comes */
			mgmt_set_connectable(fd, retries[i].index);
		} else if (next < 0 || retries[i].at - now < next) {
			next = retries[i].at - now;
		}
	}
	return (int)next;
}

/* Ask for the adapters there are now; the answer comes as an event (mgmt_event). */
static void mgmt_read_index_list(int fd)
{
	struct mgmt_hdr hdr = { htole16(MGMT_OP_READ_INDEX_LIST), htole16(HCI_DEV_NONE), 0 };

	if (write(fd, &hdr, sizeof(hdr)) < 0)
		logmsg("mgmt: read index list: %s", strerror(errno));
}

/*
 * bluetoothd doesn't keep the adapter connectable, and it resets when the adapter is powered
 * off or re-added. Watch the settings and turn it back on whenever it goes off, on each selected
 * adapter: the ones there at the start, and any plugged in later.
 */
static void mgmt_event(int fd, const struct adapter_sel *sel)
{
	uint8_t buf[512];
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) >= (ssize_t)sizeof(struct mgmt_hdr)) {
		struct mgmt_hdr *h = (struct mgmt_hdr *)buf;
		uint16_t ev = le16toh(h->opcode), idx = le16toh(h->index), op;
		uint8_t *p = buf + sizeof(*h);
		size_t plen = n - sizeof(*h), k, count, found = 0;
		uint32_t settings;

		switch (ev) {
		case MGMT_EV_INDEX_ADDED:
			if (adapter_selected(sel, idx))
				mgmt_set_connectable(fd, idx);
			break;
		case MGMT_EV_NEW_SETTINGS:
			if (plen < 4 || !adapter_selected(sel, idx))
				break;
			settings = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
			if ((settings & MGMT_SETTING_POWERED) && !(settings & MGMT_SETTING_CONNECTABLE)) {
				logmsg("hci%u: no longer connectable, turning it back on", idx);
				mgmt_set_connectable(fd, idx);
			}
			break;
		case MGMT_EV_CMD_COMPLETE:
		case MGMT_EV_CMD_STATUS:
			if (plen < 3)
				break;
			op = p[0] | p[1] << 8;
			if (op == MGMT_OP_READ_INDEX_LIST) {
				count = plen >= 5 && !p[2] ? (size_t)(p[3] | p[4] << 8) : 0;
				for (k = 0; k < count && 5 + 2 * k + 2 <= plen; k++) {
					uint16_t ix = p[5 + 2 * k] | p[6 + 2 * k] << 8;

					if (adapter_selected(sel, ix)) {
						mgmt_set_connectable(fd, ix);
						found++;
					}
				}
				if (!found && sel->name)
					logmsg("no adapter %s yet: waiting for it", sel->name);
				else if (!found)
					logmsg("no adapter yet: waiting for one");
				break;
			}
			if (op != MGMT_OP_SET_CONNECTABLE)
				break;
			if (p[2] == MGMT_STATUS_BUSY) {
				retry_later(idx);
				break;
			}
			retry_done(idx);
			if (p[2])
				logmsg("hci%u: set connectable failed, mgmt status 0x%02x", idx, p[2]);
			else
				logmsg("hci%u: connectable", idx);
			break;
		}
	}
}

/* ---- SDP record (needs bluetoothd --compat for the local SDP socket) ---- */

#define SDP_UNIX_PATH		"/var/run/sdp"
#define SDP_ERROR_RSP		0x01
#define SDP_SVC_REGISTER_REQ	0x75
#define SDP_SVC_REGISTER_RSP	0x76

/*
 * The Serial Port record, as SDP data elements: a sequence of (attribute id, value) pairs.
 * 0x35 n: sequence of n bytes, 0x09: uint16, 0x19: UUID16, 0x08: uint8, 0x25 n: text.
 */
static const uint8_t sdp_record[] = {
	0x35, 0x4c,
	0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,		/* ServiceClassIDList: SerialPort */
	0x09, 0x00, 0x04, 0x35, 0x0c,				/* ProtocolDescriptorList: */
	      0x35, 0x03, 0x19, 0x01, 0x00,			/*   L2CAP */
	      0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x00,		/*   RFCOMM, channel (byte 26) */
	0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,		/* BrowseGroupList: public */
	0x09, 0x00, 0x09, 0x35, 0x08,				/* ProfileDescriptorList: */
	      0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x00,	/*   SerialPort 1.0 */
	0x09, 0x01, 0x00, 0x25, 0x0b, 'S', 'e', 'r', 'i', 'a', 'l', ' ', 'P', 'o', 'r', 't',
	0x09, 0x01, 0x01, 0x25, 0x09, 'b', 't', 'c', 'o', 'n', 's', 'o', 'l', 'e',
};
#define SDP_RECORD_CHANNEL	26
_Static_assert(sizeof(sdp_record) == 2 + 0x4c, "SDP record length");

/*
 * Register the record with bluetoothd over its local SDP socket (bluetoothd --compat). It stays
 * published as long as the returned socket is open. -1 on failure.
 */
static int sdp_publish(uint8_t channel)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX, .sun_path = SDP_UNIX_PATH };
	uint8_t req[5 + 1 + sizeof(sdp_record)], rsp[64];
	size_t got = 0;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		logmsg("no local SDP server (run bluetoothd with --compat to publish a Serial Port record): %s",
		       strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	/* PDU header (id, transaction id, parameter length; big endian), flags (0: not persistent). */
	memset(req, 0, sizeof(req));
	req[0] = SDP_SVC_REGISTER_REQ;
	req[2] = 1;
	req[3] = (sizeof(req) - 5) >> 8;
	req[4] = (sizeof(req) - 5) & 0xff;
	memcpy(req + 6, sdp_record, sizeof(sdp_record));
	req[6 + SDP_RECORD_CHANNEL] = channel;
	errno = 0;
	if (write(fd, req, sizeof(req)) != (ssize_t)sizeof(req))
		goto fail;
	while (got < 5 || got < 5 + (size_t)(rsp[3] << 8 | rsp[4])) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (got == sizeof(rsp) || poll(&p, 1, 3000) <= 0)
			goto fail;
		n = read(fd, rsp + got, sizeof(rsp) - got);
		if (n <= 0)
			goto fail;
		got += n;
	}
	if (rsp[0] != SDP_SVC_REGISTER_RSP) {
		logmsg("SDP: registering the Serial Port record failed (%s)",
		       rsp[0] == SDP_ERROR_RSP ? "bluetoothd refused it" : "unexpected reply");
		close(fd);
		return -1;
	}
	logmsg("SDP: Serial Port record published for channel %u", channel);
	return fd;
fail:
	logmsg("SDP: registering the Serial Port record failed: %s", errno ? strerror(errno) : "no reply");
	close(fd);
	return -1;
}

/* ---- one console session: getty on a pty, relayed to the RFCOMM socket ---- */

static void exec_command(char **command, const char *pty_path)
{
	const char *pty_name = pty_path + strlen("/dev/");
	char *argv[64];
	sigset_t none;
	int i;

	for (i = 0; command[i] && i < 63; i++)
		argv[i] = strcmp(command[i], "{pty}") ? command[i] : (char *)pty_name;
	argv[i] = NULL;

	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGPIPE, SIG_DFL);
	setsid();
	/* for commands that don't set it themselves, as a getty does (login.sh, a shell) */
	setenv("TERM", "xterm-256color", 0);
	/*
	 * Give the command the pty as its controlling terminal and stdio, so any command works
	 * (a shell, picocom on a UART, ...). A getty given {pty} opens it again itself.
	 */
	i = open(pty_path, O_RDWR);
	if (i >= 0) {
		ioctl(i, TIOCSCTTY, 0);
		dup2(i, STDIN_FILENO);
		dup2(i, STDOUT_FILENO);
		dup2(i, STDERR_FILENO);
		if (i > STDERR_FILENO)
			close(i);
	}
	execv(argv[0], argv);
	logmsg("exec %s: %s", argv[0], strerror(errno));
	_exit(127);
}

/* ---- terminal size (see term.h) ---- */

static int winsize_enabled = 1;

/*
 * --idle-timeout: a session with no input from the client for this long is logged out, with a
 * warning a minute before. Input, not output: a forgotten "top" or "tail -f" mustn't keep a
 * logged-in console open for good. 0: off.
 */
static long idle_ms;
#define IDLE_WARN_MS	60000

/*
 * --first-input-timeout: a connection that hasn't sent a key this long after connecting is
 * dropped, without a warning; nobody is there to read one. The client's wake-up CR and its
 * terminal-size replies don't count. 0: off.
 */
static long first_input_ms = 30000;

#define WINSIZE_QUERY	"\033[18t" "\0337\033[999;999H\033[6n\0338" "\033[?2048h"
#define PROBE_MS	3000	/* how long a reply to the start-up query counts as one */
#define FLUSH_MS	30	/* an unfinished escape sequence from the client waits this long */

struct sess {
	int master;
	const char *peer;
	int probing, got_report, app_2048, reenable;
	unsigned short rows, cols;
};

static void set_size(struct sess *s, int rows, int cols, int ypx, int xpx, const char *how)
{
	struct winsize ws = { .ws_row = rows, .ws_col = cols, .ws_xpixel = xpx, .ws_ypixel = ypx };

	if (rows < 2 || cols < 2 || rows > 9999 || cols > 9999)
		return;
	if (rows == s->rows && cols == s->cols)
		return;
	if (!s->rows)
		logmsg("%s: terminal %dx%d (%s)", s->peer, cols, rows, how);
	s->rows = rows;
	s->cols = cols;
	ioctl(s->master, TIOCSWINSZ, &ws);	/* the kernel sends SIGWINCH to the foreground */
}

/* Sequences from the client: size reports are taken out (unless a program asked for them). */
static int input_csi(void *ud, const struct csi *c)
{
	struct sess *s = ud;

	if (c->priv || c->inter)
		return 0;
	if (c->final == 't' && c->nparam >= 3 && c->param[0] == 8) {		/* reply to CSI 18 t */
		set_size(s, c->param[1], c->param[2], 0, 0, "size report");
		if (s->probing && !s->got_report) {
			s->got_report = 1;
			return 1;
		}
		return 0;	/* a program in the session asked */
	}
	if (c->final == 't' && c->nparam >= 3 && c->param[0] == 48) {		/* mode 2048 */
		set_size(s, c->param[1], c->param[2], c->nparam > 3 ? c->param[3] : 0,
			 c->nparam > 4 ? c->param[4] : 0, "resize report");
		return !s->app_2048;
	}
	if (c->final == 'R' && c->nparam == 2 && s->probing) {			/* our cursor query */
		if (!s->got_report)
			set_size(s, c->param[0], c->param[1], 0, 0, "cursor position");
		s->probing = 0;
		return 1;
	}
	return 0;
}

/* Sequences from the session: notice a program switching mode 2048 itself. */
static int output_csi(void *ud, const struct csi *c)
{
	struct sess *s = ud;

	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		s->app_2048 = c->final == 'h';
		s->reenable = c->final == 'l';	/* we still want the reports */
	}
	return 0;
}

/*
 * "btconsole ping": a client that sends PING_MARKER first gets one pong line and no session.
 * Every client sends its first byte (a CR) as soon as it connects, so waiting for that byte costs
 * them nothing; only something that sends nothing waits PING_WAIT_MS before its login prompt.
 * What isn't a ping is handed back in PRE for the session to use as its first input. (Not
 * MSG_PEEK: after a peek on RFCOMM, a read can block for good once the client hangs up.)
 */
#define PING_MARKER	"\033]btconsole;ping\007"
#define PING_WAIT_MS	300

static int ping_check(int sk, const char *peer, int sessions, char *pre, size_t prelen, ssize_t *npre)
{
	static const char marker[] = PING_MARKER;
	const size_t mlen = sizeof(marker) - 1;
	char host[256] = "?", msg[512];
	long end = now_ms() + PING_WAIT_MS;
	struct sysinfo si;
	size_t have = 0;
	int len;

	*npre = 0;
	for (;;) {
		struct pollfd p = { .fd = sk, .events = POLLIN };
		long left = end - now_ms();
		ssize_t n;

		if (left <= 0 || poll(&p, 1, left) <= 0)
			break;
		n = recv(sk, pre + have, prelen - have, MSG_DONTWAIT);
		if (n == 0)
			break;			/* gone: the session's own read sees that */
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			break;
		}
		have += n;
		if (memcmp(pre, marker, have < mlen ? have : mlen))
			break;			/* not a ping */
		if (have >= mlen)
			goto pong;
	}
	*npre = have;
	return 0;

pong:
	gethostname(host, sizeof(host) - 1);
	if (enrol_required() && !enrol_check(peer)) {
		/* paired, but hasn't entered the enrolment passkey: no more than its name */
		len = snprintf(msg, sizeof(msg), "\r\nbtconsole-pong host=%s enrolled=no\r\n", host);
	} else {
		if (sysinfo(&si) < 0)
			si.uptime = -1;
		len = snprintf(msg, sizeof(msg), "\r\nbtconsole-pong host=%s version=%s uptime=%ld sessions=%d\r\n",
			       host, VERSION, (long)si.uptime, sessions);
	}
	write_all(sk, msg, len);
	logmsg("%s: ping", peer);
	/*
	 * Let the client hang up first: closing straight after the write can overtake the data
	 * (IOBluetooth on macOS reports the close and drops what was still on its way).
	 */
	{
		struct pollfd p = { .fd = sk, .events = POLLIN };
		long until = now_ms() + 2000;
		char junk[64];

		while (now_ms() < until && poll(&p, 1, (int)(until - now_ms())) > 0) {
			ssize_t n = recv(sk, junk, sizeof(junk), MSG_DONTWAIT);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR) ||
			    (n < 0 && (p.revents & (POLLHUP | POLLERR))))
				break;
		}
	}
	return 1;
}

static void session(int sk, const char *peer, char **command, int sessions)
{
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	struct csi_scan in_scan = { .hold = 1 }, out_scan = { .hold = 0 };
	struct sess st = { .peer = peer };
	char buf[4096], pts[64], pre[256];
	ssize_t npre = 0;
	uint8_t fbuf[sizeof(buf) + CSI_SCAN_SLACK];
	long probe_end = 0, last_input = now_ms(), first_end = first_input_ms ? last_input + first_input_ms : 0;
	int master, hold, sfd, first_input = 1, warned = 0;
	sigset_t sigs;
	pid_t pid;

	if (ping_check(sk, peer, sessions, pre, sizeof(pre), &npre)) {
		shutdown(sk, SHUT_RDWR);
		_exit(0);
	}

	/* With an enrolment passkey set, a paired device enters it once before its first login. */
	if (enrol_required() && !enrol_check(peer)) {
		npre = 0;		/* the client's wake-up CR; the prompt would skip it anyway */
		if (enrol_session(sk, peer) < 0) {
			shutdown(sk, SHUT_RDWR);
			_exit(0);
		}
		first_input = 0;	/* the passkey prompt had the client's first byte */
	}

	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
	    ptsname_r(master, pts, sizeof(pts))) {
		logmsg("%s: no pty: %s", peer, strerror(errno));
		_exit(1);
	}
	ioctl(master, TIOCSWINSZ, &ws);
	st.master = master;
	/* Ask the terminal its size, and for resize reports; the replies come in with the input. */
	if (winsize_enabled && write_all(sk, WINSIZE_QUERY, sizeof(WINSIZE_QUERY) - 1) == 0) {
		st.probing = 1;
		probe_end = now_ms() + PROBE_MS;
	}

	/*
	 * Keep the pty slave open ourselves. Without it the master reports a hangup (and reads fail
	 * with EIO) whenever nobody has it open, e.g. before the getty opens it. login's vhangup()
	 * hangs this descriptor up too; it's reopened below.
	 */
	hold = open(pts, O_RDWR | O_NOCTTY | O_CLOEXEC);

	pid = fork();
	if (pid < 0) {
		logmsg("%s: fork: %s", peer, strerror(errno));
		_exit(1);
	}
	if (pid == 0) {
		close(sk);
		exec_command(command, pts);
	}
	logmsg("%s: session started on %s (pid %d)", peer, pts, pid);

	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = sk, .events = POLLIN },
			{ .fd = master, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
		};
		ssize_t n;
		long now = now_ms();
		int timeout = -1, r;

		if (st.probing && now >= probe_end)
			st.probing = 0;	/* no (complete) reply: a client that isn't a terminal */
		if (st.probing)
			timeout = (int)(probe_end - now);
		if (in_scan.len && (timeout < 0 || timeout > FLUSH_MS))
			timeout = FLUSH_MS;
		if (npre)
			timeout = 0;	/* the bytes ping_check read come first */
		if (idle_ms) {
			long warn_at = last_input + idle_ms - IDLE_WARN_MS, end = last_input + idle_ms;
			long next = !warned && idle_ms >= 2 * IDLE_WARN_MS && warn_at > now ? warn_at : end;

			if (timeout < 0 || next - now < timeout)
				timeout = next > now ? (int)(next - now) : 0;
		}
		if (first_end && (timeout < 0 || first_end - now < timeout))
			timeout = first_end > now ? (int)(first_end - now) : 0;
		r = poll(p, 3, timeout);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (first_end && now_ms() >= first_end) {
			logmsg("%s: no input within %ld s of connecting: dropped", peer, first_input_ms / 1000);
			break;
		}
		if (idle_ms) {
			static const char bye[] = "\r\n[btconsole] no input: logged out\r\n";
			char msg[96];
			int len;

			now = now_ms();
			if (now >= last_input + idle_ms) {
				write_all(sk, bye, sizeof(bye) - 1);
				logmsg("%s: no input for %ld s: logged out", peer, idle_ms / 1000);
				break;
			}
			if (!warned && idle_ms >= 2 * IDLE_WARN_MS && now >= last_input + idle_ms - IDLE_WARN_MS) {
				warned = 1;
				len = snprintf(msg, sizeof(msg),
					       "\r\n[btconsole] no input for %ld min: logging out in 1 min\r\n",
					       (idle_ms - IDLE_WARN_MS) / 60000);
				write_all(sk, msg, len);
			}
		}
		if (r == 0 && !npre) {
			n = csi_flush(&in_scan, fbuf);	/* e.g. the Escape key on its own */
			if (n)
				first_end = 0;
			if (n && write_all(master, fbuf, n) < 0)
				break;
			continue;
		}

		if (p[2].revents) {
			struct signalfd_siginfo si;
			int status;

			if (read(sfd, &si, sizeof(si)) != sizeof(si))
				continue;
			if (si.ssi_signo != SIGCHLD)
				break;
			if (waitpid(pid, &status, WNOHANG) == pid) {
				/* Send what the session printed last, then end. */
				fcntl(master, F_SETFL, O_NONBLOCK);
				while ((n = read(master, buf, sizeof(buf))) > 0)
					write_all(sk, buf, n);
				if (winsize_enabled)
					write_all(sk, "\033[?2048l", 8);
				if (WIFSIGNALED(status))
					logmsg("%s: session ended (signal %d)", peer, WTERMSIG(status));
				else
					logmsg("%s: session ended (exit %d)", peer, WEXITSTATUS(status));
				shutdown(sk, SHUT_RDWR);
				_exit(0);
			}
		}

		if (p[0].revents || npre) {
			if (npre) {
				memcpy(buf, pre, npre);
				n = npre;
				npre = 0;
			} else {
				/*
				 * Not a blocking read: after the client hangs up, RFCOMM can report
				 * POLLHUP with nothing to read and no end-of-file either.
				 */
				n = recv(sk, buf, sizeof(buf), MSG_DONTWAIT);
				if (n < 0 && (errno == EAGAIN || errno == EINTR) &&
				    !(p[0].revents & (POLLHUP | POLLERR)))
					continue;
			}
			if (n <= 0) {
				logmsg("%s: disconnected", peer);
				break;
			}
			last_input = now_ms();
			warned = 0;
			if (winsize_enabled)
				n = csi_feed(&in_scan, (uint8_t *)buf, n, fbuf, input_csi, &st);
			else
				memcpy(fbuf, buf, n);
			/*
			 * The clients send a CR on connecting, to wake a getty that's already waiting
			 * (rfcomm watch, a serial getty). The command here has only just started: a
			 * getty flushes it, but login(1) would take it as an empty user name, and a
			 * shell would print a second prompt.
			 */
			if (n && first_input) {
				first_input = 0;
				if (fbuf[0] == '\r')
					memmove(fbuf, fbuf + 1, --n);
			}
			if (n)
				first_end = 0;	/* a key: someone is there */
			if (n && write_all(master, fbuf, n) < 0)
				break;
		}

		if (p[1].revents & POLLIN) {
			n = read(master, buf, sizeof(buf));
			if (n > 0) {
				if (winsize_enabled)
					csi_feed(&out_scan, (uint8_t *)buf, n, fbuf, output_csi, &st);
				if (write_all(sk, buf, n) < 0) {
					logmsg("%s: write: %s", peer, strerror(errno));
					break;
				}
				if (st.reenable) {
					st.reenable = 0;
					write_all(sk, "\033[?2048h", 8);
				}
				continue;
			}
		}
		if (p[1].revents & (POLLHUP | POLLERR | POLLIN)) {
			/*
			 * No one has the slave open: login's vhangup() hung up our descriptor too.
			 * Reopen it. If that fails (the hangup is still in progress), wait briefly.
			 */
			if (hold >= 0)
				close(hold);
			hold = open(pts, O_RDWR | O_NOCTTY | O_CLOEXEC);
			if (hold < 0)
				usleep(20000);
		}
	}

	/* Link gone or told to stop: hang up the session. */
	if (winsize_enabled)
		write_all(sk, "\033[?2048l", 8);	/* fails harmlessly if the link is gone */
	kill(-pid, SIGHUP);
	kill(pid, SIGHUP);
	_exit(0);
}

/* ---- server ---- */

/*
 * Is the peer bonded, i.e. did bluetoothd store a link key for it? An encrypted link alone
 * doesn't prove that: with no pairing agent the kernel accepts "just works" pairing without
 * bonding from any device, which gives an encrypted link with a throwaway key.
 */
static int peer_bonded(int sk, const bdaddr_t *peer, const char *storage)
{
	struct sockaddr_rc local;
	socklen_t len = sizeof(local);
	char la[18], pa[18], path[PATH_MAX], line[256];
	int found = 0;
	FILE *f;

	if (getsockname(sk, (struct sockaddr *)&local, &len) < 0)
		return 0;
	ba2str(&local.rc_bdaddr, la);
	ba2str(peer, pa);
	snprintf(path, sizeof(path), "%s/%s/%s/info", storage, la, pa);
	f = fopen(path, "re");
	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = !strncmp(line, "[LinkKey]", 9);
	fclose(f);
	return found;
}

/* "90", "90s", "15m", "1h" -> milliseconds; -1 if it's none of those, or over 30 days. */
static long parse_duration_ms(const char *s)
{
	unsigned long v;
	char *end;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (end == s || errno || *s == '-')
		return -1;
	if (*end == 'h')
		v *= 3600, end++;
	else if (*end == 'm')
		v *= 60, end++;
	else if (*end == 's')
		end++;
	if (*end || v > 30UL * 24 * 3600)
		return -1;
	return (long)v * 1000;
}

static void usage(FILE *f)
{
	fprintf(f,
		"btconsole " VERSION ": a login console over Bluetooth RFCOMM\n"
		"\n"
		"usage: btconsole [-i ADAPTER] NAME|ADDRESS [channel]   connect to a console\n"
		"       btconsole ping [-c N] [-i ADAPTER] NAME|ADDRESS [channel]   is the console there?\n"
		"       btconsole --list                       known hosts and paired devices\n"
		"       btconsole serve [options] [-- command ...]   run the server (below)\n"
		"       btconsole pairing [options]            pairing mode (btconsole pairing --help)\n"
		"       btconsole devices [untrust|remove|enrol ...] paired devices (btconsole devices --help)\n"
		"       btconsole passkey set|clear|status     enrolment passkey for newly paired devices\n"
		"\n"
		"NAME is a name from ~/.btconsole/hosts (\"name address [channel]\" lines) or of a\n"
		"device paired with this machine; one found that way is added to the hosts file.\n"
		"It connects from the adapter paired with that device (-i: from this one).\n"
		"ADAPTER is hciN or the adapter's address.\n"
		"\n"
		"serve options:\n"
		"  -i, --adapter ADAPTER only this adapter (default: every adapter, including ones\n"
		"                        plugged in later). hciN: keep it connectable; an address:\n"
		"                        that adapter only, whichever hciN it gets\n"
		"  -c, --channel N       RFCOMM channel (default %d)\n"
		"  -n, --max-sessions N  concurrent sessions (default %d)\n"
		"      --insecure        accept any device, paired or not, and unencrypted links\n"
		"      --storage DIR     bluetoothd's state directory, to check bonds (default\n"
		"                        /var/lib/bluetooth)\n"
		"      --no-connectable  don't manage the adapter's connectable setting\n"
		"      --no-sdp          don't publish a Serial Port SDP record\n"
		"      --idle-timeout T  log a session out after T with no input from the client\n"
		"                        (seconds, or e.g. 15m, 1h; 0 = never, the default). It\n"
		"                        warns a minute before\n"
		"      --first-input-timeout T\n"
		"                        drop a connection that sends no key within T of\n"
		"                        connecting, without a warning (default 30s; 0 = never)\n"
		"      --no-winsize      don't ask the client's terminal for its size (for clients\n"
		"                        that aren't terminals)\n"
		"  command               run for each session on a pty (its stdin, stdout and\n"
		"                        controlling tty); {pty} becomes the pty name, e.g. pts/3\n"
		"                        (default: agetty --noissue {pty} 115200 xterm-256color;\n"
		"                        without agetty: /usr/libexec/login.sh (OpenWrt), busybox\n"
		"                        getty, or /bin/login)\n",
		DEFAULT_CHANNEL, DEFAULT_MAX_SESSIONS);
}

static int serve(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "adapter", required_argument, NULL, 'i' },
		{ "channel", required_argument, NULL, 'c' },
		{ "max-sessions", required_argument, NULL, 'n' },
		{ "insecure", no_argument, NULL, 'I' },
		{ "storage", required_argument, NULL, 's' },
		{ "no-connectable", no_argument, NULL, 'C' },
		{ "no-sdp", no_argument, NULL, 'S' },
		{ "no-winsize", no_argument, NULL, 'W' },
		{ "idle-timeout", required_argument, NULL, 'T' },
		{ "first-input-timeout", required_argument, NULL, 'F' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	int channel = DEFAULT_CHANNEL, max_sessions = DEFAULT_MAX_SESSIONS, sessions = 0, i;
	pid_t *kids;	/* the session processes, max_sessions slots, 0 = free */
	int insecure = 0, connectable = 1, sdp = 1, opt, sk, mfd = -1, sfd;
	struct adapter_sel sel = { NULL };	/* all adapters */
	char **command = NULL;
	const char *storage = "/var/lib/bluetooth";
	struct sockaddr_rc addr;
	struct bt_security sec;
	int sdp_fd = -1;
	sigset_t sigs;

	while ((opt = getopt_long(argc, argv, "+i:c:n:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'i':
			if (parse_adapter(optarg, &sel) < 0) {
				logmsg("--adapter %s: not hciN or an address", optarg);
				return 2;
			}
			break;
		case 'c':
			channel = atoi(optarg);
			break;
		case 'n':
			max_sessions = atoi(optarg);
			break;
		case 'I':
			insecure = 1;
			break;
		case 's':
			storage = optarg;
			break;
		case 'C':
			connectable = 0;
			break;
		case 'S':
			sdp = 0;
			break;
		case 'T':
			idle_ms = parse_duration_ms(optarg);
			if (idle_ms < 0) {
				logmsg("--idle-timeout %s: give seconds, or a number with s, m or h", optarg);
				return 2;
			}
			break;
		case 'F':
			first_input_ms = parse_duration_ms(optarg);
			if (first_input_ms < 0) {
				logmsg("--first-input-timeout %s: give seconds, or a number with s, m or h", optarg);
				return 2;
			}
			break;
		case 'W':
			winsize_enabled = 0;
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}
	if (optind < argc)
		command = argv + optind;
	else if (!(command = default_command())) {
		logmsg("no agetty, getty or login found: give the session command after --");
		return 1;
	}
	if (channel < 1 || channel > 30 || max_sessions < 1 || max_sessions > 1000) {
		usage(stderr);
		return 2;
	}
	kids = calloc(max_sessions, sizeof(*kids));
	if (!kids)
		return 1;

	/* Block the signals we handle; they're read from a signalfd. */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);

	sk = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
	if (sk < 0) {
		logmsg("RFCOMM socket: %s (is CONFIG_BT_RFCOMM enabled?)", strerror(errno));
		return 1;
	}
	/* Medium = encrypted link. Encryption alone doesn't mean paired: see peer_bonded(). */
	memset(&sec, 0, sizeof(sec));
	sec.level = insecure ? BT_SECURITY_LOW : BT_SECURITY_MEDIUM;
	if (setsockopt(sk, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0)
		logmsg("BT_SECURITY: %s", strerror(errno));

	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	/* By address: listen on that adapter only. It doesn't have to be there yet. */
	addr.rc_bdaddr = sel.by_addr ? sel.addr : bt_addr_any;
	addr.rc_channel = channel;
	if (bind(sk, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sk, 4) < 0) {
		logmsg("RFCOMM channel %d: %s", channel, strerror(errno));
		return 1;
	}

	if (connectable) {
		mfd = mgmt_open();
		if (mfd < 0)
			logmsg("mgmt socket: %s (needs CAP_NET_ADMIN); not managing connectable",
			       strerror(errno));
		else
			mgmt_read_index_list(mfd);
	}
	if (sdp)
		sdp_fd = sdp_publish(channel);

	logmsg("btconsole " VERSION ": listening on RFCOMM channel %d%s, sessions run %s", channel,
	       insecure ? " (insecure)" : "", command[0]);

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = sk, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = mfd, .events = POLLIN },
		};

		if (poll(p, mfd >= 0 ? 3 : 2, mfd >= 0 ? retry_run(mfd) : -1) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}
		if (mfd >= 0)
			retry_run(mfd);

		if (p[1].revents) {
			struct signalfd_siginfo si;

			if (read(sfd, &si, sizeof(si)) != sizeof(si))
				continue;
			if (si.ssi_signo == SIGCHLD) {
				pid_t pid;

				while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
					for (i = 0; i < max_sessions; i++)
						if (kids[i] == pid) {
							kids[i] = 0;
							sessions--;
						}
				continue;
			}
			logmsg("signal %d: stopping", si.ssi_signo);
			break;
		}

		if (mfd >= 0 && p[2].revents)
			mgmt_event(mfd, &sel);

		if (p[0].revents) {
			struct sockaddr_rc raddr;
			socklen_t alen = sizeof(raddr);
			char peer[18];
			int nsk;
			pid_t pid;

			nsk = accept4(sk, (struct sockaddr *)&raddr, &alen, SOCK_CLOEXEC);
			if (nsk < 0) {
				if (errno != EINTR && errno != ECONNABORTED)
					logmsg("accept: %s", strerror(errno));
				continue;
			}
			ba2str(&raddr.rc_bdaddr, peer);
			if (!insecure && !peer_bonded(nsk, &raddr.rc_bdaddr, storage)) {
				logmsg("%s: refused: not paired with this adapter (no stored link key)", peer);
				close(nsk);
				continue;
			}
			if (sessions >= max_sessions) {
				static const char msg[] = "\r\nbtconsole: too many sessions\r\n";

				logmsg("%s: refused, %d sessions open", peer, sessions);
				write_all(nsk, msg, sizeof(msg) - 1);
				close(nsk);
				continue;
			}
			pid = fork();
			if (pid == 0) {
				close(sk);
				close(sfd);
				if (mfd >= 0)
					close(mfd);
				session(nsk, peer, command, sessions);
			}
			if (pid > 0) {
				for (i = 0; kids[i]; i++)
					;	/* a free slot: sessions < max_sessions */
				kids[i] = pid;
				sessions++;
			} else
				logmsg("fork: %s", strerror(errno));
			close(nsk);
		}
	}

	/*
	 * Hang up the sessions; each hangs up its command on the pty. Only them: the process group
	 * can be a supervisor's (runsv), which a kill(0) would take down too.
	 */
	for (i = 0; i < max_sessions; i++)
		if (kids[i])
			kill(kids[i], SIGTERM);
	if (sdp_fd >= 0)
		close(sdp_fd);	/* bluetoothd drops the record */
	return 0;
}

/* ---- client ---- */

static struct termios saved_tio;
static int tio_saved;

static void restore_tty(void)
{
	if (tio_saved)
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
}

/* ---- ~/.btconsole/hosts: "name address [channel]" ---- */

static void btconsole_dir(char *buf, size_t len)
{
	const char *home = getenv("HOME");
	struct passwd *pw;

	if (!home || !*home) {
		pw = getpwuid(getuid());
		home = pw ? pw->pw_dir : "/";
	}
	snprintf(buf, len, "%s/.btconsole", home);
}

static int is_address(const char *s)
{
	int i;

	if (strlen(s) != 17)
		return 0;
	for (i = 0; i < 17; i++)
		if (i % 3 == 2 ? (s[i] != ':' && s[i] != '-') : !isxdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

/* Calls fn for each entry; stops when it returns nonzero, and returns that. */
static int hosts_each(int (*fn)(const char *name, const char *addr, int channel, void *ud), void *ud)
{
	char path[PATH_MAX], line[512], name[128], addr[32];
	int channel, n, r = 0;
	FILE *f;

	btconsole_dir(path, sizeof(path) - 8);
	strcat(path, "/hosts");
	f = fopen(path, "re");
	if (!f)
		return 0;
	while (!r && fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');

		if (hash)
			*hash = 0;
		channel = -1;
		n = sscanf(line, "%127s %31s %d", name, addr, &channel);
		if (n >= 2 && is_address(addr))
			r = fn(name, addr, n == 3 ? channel : -1, ud);
	}
	fclose(f);
	return r;
}

struct lookup {
	const char *name;
	char *addr;
	int *channel;
};

static int lookup_fn(const char *name, const char *addr, int channel, void *ud)
{
	struct lookup *l = ud;

	if (strcasecmp(name, l->name))
		return 0;
	snprintf(l->addr, 18, "%s", addr);
	if (channel > 0)
		*l->channel = channel;
	return 1;
}

static int print_fn(const char *name, const char *addr, int channel, void *ud)
{
	printf("  %-24s %s  channel %d\n", name, addr, channel > 0 ? channel : DEFAULT_CHANNEL);
	(*(int *)ud)++;
	return 0;
}

static void __attribute__((unused)) hosts_add(const char *name, const char *addr, int channel, const char *comment)
{
	char dir[PATH_MAX], path[PATH_MAX + 8], clean[128];
	struct stat st;
	FILE *f;
	int i, fresh;

	for (i = 0; name[i] && i < 127; i++)
		clean[i] = isspace((unsigned char)name[i]) ? '-' : name[i];
	clean[i] = 0;
	btconsole_dir(dir, sizeof(dir));
	mkdir(dir, 0700);
	snprintf(path, sizeof(path), "%s/hosts", dir);
	fresh = stat(path, &st) < 0;
	f = fopen(path, "ae");
	if (!f)
		return;
	if (fresh)
		fputs("# btconsole hosts: name  address  [channel]\n"
		      "# \"btconsole NAME\" connects to ADDRESS. A name found among the paired devices is added here.\n",
		      f);
	fprintf(f, "%-16s %s %d    # %s\n", clean, addr, channel, comment);
	fclose(f);
	fprintf(stderr, "[btconsole] saved as \"%s\" in %s\r\n", clean, path);
}

static int list_hosts(void)
{
	char dir[PATH_MAX];
	int n = 0;

	btconsole_dir(dir, sizeof(dir));
	printf("%s/hosts:\n", dir);
	hosts_each(print_fn, &n);
	if (!n)
		printf("  (none)\n");
#ifdef HAVE_SDBUS
	printf("paired with this machine (connect by name, or a unique part of it):\n");
	if (dbus_print_paired() == 0)
		printf("  (none)\n");
#endif
	return 0;
}

/* WHO: an address, a name from ~/.btconsole/hosts, or (with D-Bus) a paired device's name. */
static int resolve(const char *who, char address[18], int *channel)
{
	struct lookup l = { who, address, channel };

	if (is_address(who)) {
		int i;

		for (i = 0; i < 17; i++)
			address[i] = who[i] == '-' ? ':' : who[i];
		address[17] = 0;
		return 0;
	}
	if (hosts_each(lookup_fn, &l))
		return 0;
#ifdef HAVE_SDBUS
	{
		char name[128];
		int r = dbus_find_paired(who, address, name, sizeof(name));

		if (r == 0) {
			fprintf(stderr, "[btconsole] %s: %s (%s)\r\n", who, name, address);
			hosts_add(who, address, *channel, name);
			return 0;
		}
		if (r == -2)
			return -1;
	}
#endif
	fprintf(stderr, "btconsole: don't know \"%s\": not an address, not in ~/.btconsole/hosts%s\n", who,
#ifdef HAVE_SDBUS
		", not a paired device"
#else
		""
#endif
		);
	fprintf(stderr, "  (btconsole --list shows what is known)\n");
	return -1;
}

/* ---- client side of the terminal size (see term.h) ---- */

struct cterm {
	int sk;
	int mode_2048;
};

/* Our terminal's size, as a CSI 8 (reply to CSI 18 t) or CSI 48 (mode 2048) report. */
static void send_size(int sk, int report)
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
	write_all(sk, msg, n);
}

/* Sequences from the server: we answer the size query and do mode 2048 ourselves. */
static int client_csi(void *ud, const struct csi *c)
{
	struct cterm *t = ud;

	if (!c->priv && !c->inter && c->final == 't' && c->nparam == 1 && c->param[0] == 18) {
		send_size(t->sk, 8);
		return 1;
	}
	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		t->mode_2048 = c->final == 'h';
		if (t->mode_2048)
			send_size(t->sk, 48);
		return c->nparam == 1;	/* combined with other modes: let the terminal have those */
	}
	return 0;
}

/* An encrypted RFCOMM connection from SRC (all zeroes: the kernel picks the adapter). fd, or -errno. */
static int rc_connect(const bdaddr_t *src, const struct sockaddr_rc *addr)
{
	struct sockaddr_rc local;
	struct bt_security sec;
	int sk = -1, rc, e = 0, tries = 0;

	memset(&local, 0, sizeof(local));
	local.rc_family = AF_BLUETOOTH;
	local.rc_bdaddr = *src;
	memset(&sec, 0, sizeof(sec));
	sec.level = BT_SECURITY_MEDIUM;
	/* EBUSY: the previous connection to this device is still closing; retry for a few seconds. */
	do {
		if (sk >= 0) {
			close(sk);
			sleep(1);
		}
		sk = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
		if (sk < 0)
			return -errno;
		setsockopt(sk, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
		if (bacmp(src, &bt_addr_any) && bind(sk, (struct sockaddr *)&local, sizeof(local)) < 0) {
			e = errno;
			close(sk);
			return -e;
		}
		rc = connect(sk, (const struct sockaddr *)addr, sizeof(*addr));
		e = errno;
	} while (rc < 0 && e == EBUSY && tries++ < 5);
	if (rc < 0) {
		close(sk);
		return -e;
	}
	return sk;
}

/* hciN or an adapter's address -> its address. */
static int adapter_address(const char *adapter, char out[18])
{
	struct adapter_sel a;

	if (parse_adapter(adapter, &a) < 0 || (!a.by_addr && index_address(a.index, &a.addr) < 0))
		return -1;
	ba2str(&a.addr, out);
	return 0;
}

/*
 * Which local adapter(s) to connect from: -i, else the one(s) paired with the server, else let
 * the kernel pick (it takes the newest adapter, so with two plugged in say which). Count, or -1.
 */
static int pick_sources(const char *adapter, const char *address, char from[4][18])
{
	int n = 0;

	if (adapter) {
		if (adapter_address(adapter, from[n++]) < 0) {
			fprintf(stderr, "btconsole: no adapter %s\n", adapter);
			return -1;
		}
	}
#ifdef HAVE_SDBUS
	else {
		n = dbus_paired_adapters(address, from, 4);
	}
#endif
	if (!n)
		snprintf(from[n++], 18, "00:00:00:00:00:00");
	return n;
}

/* ---- btconsole ping ---- */

#define PING_REPLY_MS	3000	/* how long to wait for the pong once connected */
#define SDP_MS		5000

/*
 * Is the box there at all? An SDP ServiceSearch for Serial Port records (L2CAP PSM 1, no root
 * needed): bluetoothd answers it whether or not btconsole runs. 0 and the number of records
 * (-1 for an SDP error reply), or -errno.
 */
static int sdp_ping(const bdaddr_t *src, const bdaddr_t *dst, int *records)
{
	static const uint8_t req[] = {
		0x02, 0x00, 0x01, 0x00, 0x08,		/* ServiceSearchRequest, transaction 1, 8 bytes */
		0x35, 0x03, 0x19, 0x11, 0x01,		/* pattern: UUID16 0x1101 (Serial Port) */
		0x00, 0x10,				/* at most 16 records */
		0x00,					/* no continuation */
	};
	struct sockaddr_l2 a;
	struct pollfd p;
	uint8_t rsp[64];
	int sk, e;
	ssize_t n;

	sk = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);
	if (sk < 0)
		return -errno;
	memset(&a, 0, sizeof(a));
	a.l2_family = AF_BLUETOOTH;
	a.l2_bdaddr = *src;
	if (bacmp(src, &bt_addr_any) && bind(sk, (struct sockaddr *)&a, sizeof(a)) < 0)
		goto fail;
	a.l2_bdaddr = *dst;
	a.l2_psm = htole16(1);	/* SDP */
	if (connect(sk, (struct sockaddr *)&a, sizeof(a)) < 0 || send(sk, req, sizeof(req), 0) < 0)
		goto fail;
	p.fd = sk;
	p.events = POLLIN;
	if (poll(&p, 1, SDP_MS) <= 0) {
		close(sk);
		return -ETIMEDOUT;
	}
	n = recv(sk, rsp, sizeof(rsp), 0);
	if (n < 0)
		goto fail;
	close(sk);
	*records = n >= 9 && rsp[0] == 0x03 ? (rsp[5] << 8 | rsp[6]) : -1;
	return 0;
fail:
	e = errno;
	close(sk);
	return -e;
}

static void fmt_uptime(long s, char *out, size_t len)
{
	if (s < 0)
		snprintf(out, len, "?");
	else if (s >= 86400)
		snprintf(out, len, "%ldd %ldh", s / 86400, s % 86400 / 3600);
	else if (s >= 3600)
		snprintf(out, len, "%ldh %ldm", s / 3600, s % 3600 / 60);
	else
		snprintf(out, len, "%ldm", s / 60);
}

/* "btconsole-pong k=v ..." -> a readable description. */
static void describe_pong(const char *line, char *out, size_t len)
{
	char host[128] = "?", version[64] = "", up[32];
	long uptime = -1;
	int sessions = -1, enrolled = 1;
	const char *p;

	if ((p = strstr(line, "host=")))
		sscanf(p + 5, "%127s", host);
	if ((p = strstr(line, "version=")))
		sscanf(p + 8, "%63s", version);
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
	fmt_uptime(uptime, up, sizeof(up));
	snprintf(out, len, "host %s, btconsole %s, up %s, %d session%s open", host, version, up, sessions,
		 sessions == 1 ? "" : "s");
}

/* One round. 1: pong, 0: no pong. Prints one line. */
static int ping_once(const char *who, const char *address, int channel, char from[4][18], int n,
		     long *connect_ms)
{
	struct sockaddr_rc addr;
	bdaddr_t src, dst;
	char line[512], desc[512];
	size_t len = 0;
	long t0, t1, end;
	int sk = -1, i, records = -1, e, r;

	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	addr.rc_channel = channel;
	str2ba(address, &addr.rc_bdaddr);
	dst = addr.rc_bdaddr;

	t0 = now_ms();
	for (i = 0; i < n; i++) {
		str2ba(from[i], &src);
		sk = rc_connect(&src, &addr);
		if (sk >= 0 || (sk != -EHOSTDOWN && sk != -ETIMEDOUT) || i + 1 == n)
			break;
	}
	t1 = now_ms();
	if (sk >= 0) {
		printf("connected to %s (%s) channel %d in %ld ms\n", who, address, channel, t1 - t0);
		write_all(sk, PING_MARKER, sizeof(PING_MARKER) - 1);
		end = t1 + PING_REPLY_MS;
		line[0] = 0;
		for (;;) {
			struct pollfd p = { .fd = sk, .events = POLLIN };
			long left = end - now_ms();
			ssize_t got;
			char *nl;

			if (left <= 0 || poll(&p, 1, left) <= 0)
				break;
			got = read(sk, line + len, sizeof(line) - 1 - len);
			if (got <= 0)
				break;
			len += got;
			line[len] = 0;
			if ((nl = strstr(line, "btconsole-pong")) && strchr(nl, '\n')) {
				long t2 = now_ms();

				close(sk);
				describe_pong(nl, desc, sizeof(desc));
				printf("  pong in %ld ms: %s\n", t2 - t1, desc);
				*connect_ms = t1 - t0;
				return 1;
			}
			if (strstr(line, "too many sessions")) {
				close(sk);
				printf("  btconsole answers, but all its sessions are in use\n");
				return 0;
			}
			if (len == sizeof(line) - 1)
				break;
		}
		close(sk);
		printf("  no pong within %d s: an older btconsole, or another service on that channel\n",
		       PING_REPLY_MS / 1000);
		return 0;
	}

	/* No console: is the box there? */
	e = -sk;
	r = sdp_ping(&src, &dst, &records);
	if (r == 0) {
		long t2 = now_ms();

		printf("%s (%s): the box answers (SDP in %ld ms", who, address, t2 - t1);
		if (records >= 0)
			printf(", %d Serial Port record%s", records, records == 1 ? "" : "s");
		printf("), but channel %d doesn't: %s", channel, strerror(e));
		if (e == ECONNREFUSED)
			printf(" (btconsole isn't running, or listens on another channel)");
		else if (e == EACCES || e == ECONNRESET)
			printf(" (not paired with this machine?)");
		printf("\n");
	} else {
		printf("no answer from %s (%s): %s", who, address, strerror(e));
		if (e == EHOSTDOWN || e == ETIMEDOUT)
			printf(" (out of range, switched off, or not connectable)");
		printf("\n");
	}
	return 0;
}

static int ping_main(int argc, char **argv)
{
	const char *adapter = NULL;
	char address[18], from[4][18];
	int count = 1, channel = DEFAULT_CHANNEL, channel_arg = -1, n, i, pongs = 0, c;
	long ms, min = -1, max = 0, sum = 0;

	while ((c = getopt(argc, argv, "+c:i:h")) != -1) {
		switch (c) {
		case 'c':
			count = atoi(optarg);
			break;
		case 'i':
			adapter = optarg;
			break;
		default:
			fprintf(c == 'h' ? stdout : stderr,
				"usage: btconsole ping [-c COUNT] [-i hciN] NAME|ADDRESS [channel]\n"
				"  connects, asks the console for a pong without starting a login, and says how long\n"
				"  it took. Without an answer, an SDP query says whether the box itself is there.\n"
				"  Exit status 0 if any pong came back.\n");
			return c == 'h' ? 0 : 2;
		}
	}
	if (optind >= argc || count < 1) {
		fprintf(stderr, "usage: btconsole ping [-c COUNT] [-i hciN] NAME|ADDRESS [channel]\n");
		return 2;
	}
	if (optind + 1 < argc)
		channel_arg = atoi(argv[optind + 1]);
	if (channel_arg > 0)
		channel = channel_arg;
	if (resolve(argv[optind], address, &channel) < 0)
		return 2;
	if (channel_arg > 0)
		channel = channel_arg;
	if (channel < 1 || channel > 30) {
		fprintf(stderr, "btconsole: channel must be 1-30\n");
		return 2;
	}
	n = pick_sources(adapter, address, from);
	if (n < 0)
		return 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	for (i = 0; i < count; i++) {
		if (i)
			sleep(1);
		if (ping_once(argv[optind], address, channel, from, n, &ms)) {
			pongs++;
			sum += ms;
			if (min < 0 || ms < min)
				min = ms;
			if (ms > max)
				max = ms;
		}
	}
	if (count > 1) {
		printf("%d pings, %d pongs", count, pongs);
		if (pongs)
			printf(", connect min/avg/max %ld/%ld/%ld ms", min, sum / pongs, max);
		printf("\n");
	}
	return pongs ? 0 : 1;
}

static int client(const char *who, int channel_arg, const char *adapter)
{
	struct sockaddr_rc addr;
	int sk = -1, at_line_start = 1, tilde = 0, received = 0, channel = DEFAULT_CHANNEL, i, n = 0, wfd;
	char buf[4096], address[18], from[4][18];
	uint8_t obuf[sizeof(buf) + CSI_SCAN_SLACK];
	struct csi_scan scan = { .hold = 1 };
	struct cterm term = { 0 };
	struct esc_track et = { 0 };
	sigset_t winch;

	if (channel_arg > 0)
		channel = channel_arg;
	if (resolve(who, address, &channel) < 0)
		return 2;
	if (channel_arg > 0)
		channel = channel_arg;

	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	addr.rc_channel = channel;
	if (str2ba(address, &addr.rc_bdaddr) < 0 || channel < 1 || channel > 30) {
		usage(stderr);
		return 2;
	}

	n = pick_sources(adapter, address, from);
	if (n < 0)
		return 2;

	for (i = 0; i < n; i++) {
		bdaddr_t src;

		str2ba(from[i], &src);
		sk = rc_connect(&src, &addr);
		if (sk >= 0 || (sk != -EHOSTDOWN && sk != -ETIMEDOUT) || i + 1 == n)
			break;
		fprintf(stderr, "[btconsole] %s: not reachable from %s, trying %s\r\n", address, from[i], from[i + 1]);
	}
	if (sk < 0) {
		int e = -sk;

		fprintf(stderr, "btconsole: connect to %s channel %d: %s\n", address, channel, strerror(e));
		if (e == EHOSTDOWN)
			fprintf(stderr, "  (out of range, or the device isn't connectable)\n");
		else if (e == ECONNREFUSED)
			fprintf(stderr, "  (nothing listens on that channel)\n");
		else if (e == EACCES || e == ECONNRESET)
			fprintf(stderr, "  (pair the devices first)\n");
		else if (e == EADDRNOTAVAIL)
			fprintf(stderr, "  (adapter %s is down)\n", from[i]);
		return 1;
	}
	if (n > 1 || adapter)
		fprintf(stderr, "[btconsole] from adapter %s\r\n", from[i]);
	fprintf(stderr, "[btconsole] connected to %s channel %d; ~. to quit\r\n", address, channel);

	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
		struct termios raw = saved_tio;

		cfmakeraw(&raw);
		tio_saved = 1;
		atexit(restore_tty);
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
	}
	signal(SIGPIPE, SIG_IGN);
	write_all(sk, "\r", 1);

	/* Window size changes, for mode 2048. */
	sigemptyset(&winch);
	sigaddset(&winch, SIGWINCH);
	sigprocmask(SIG_BLOCK, &winch, NULL);
	wfd = signalfd(-1, &winch, SFD_CLOEXEC);
	term.sk = sk;

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = STDIN_FILENO, .events = POLLIN },
			{ .fd = sk, .events = POLLIN },
			{ .fd = wfd, .events = POLLIN },
		};
		ssize_t n;
		int r = poll(p, wfd >= 0 ? 3 : 2, scan.len ? FLUSH_MS : -1);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0) {	/* an unfinished escape sequence: it wasn't one of ours */
			n = csi_flush(&scan, obuf);
			write_all(STDOUT_FILENO, obuf, n);
			continue;
		}
		if (wfd >= 0 && p[2].revents) {
			struct signalfd_siginfo si;

			if (read(wfd, &si, sizeof(si)) == sizeof(si) && term.mode_2048)
				send_size(sk, 48);
		}
		if (p[1].revents) {
			n = read(sk, buf, sizeof(buf));
			if (n <= 0) {
				restore_tty();
				fprintf(stderr, "\r\n[btconsole] connection closed\r\n");
				if (!received)
					fprintf(stderr, "  (before any output: is this device paired with the server?"
						" Its log says why)\n");
				return received ? 0 : 1;
			}
			received = 1;
			n = csi_feed(&scan, (uint8_t *)buf, n, obuf, client_csi, &term);
			write_all(STDOUT_FILENO, obuf, n);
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
						write_all(sk, out, o);
						restore_tty();
						fprintf(stderr, "\r\n[btconsole] closed\r\n");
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
			if (write_all(sk, out, o) < 0)
				break;
		}
	}
	restore_tty();
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version")) {
		puts("btconsole " VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "serve"))
		return serve(argc - 1, argv + 1);
	if (!strcmp(argv[1], "--list") || !strcmp(argv[1], "-l"))
		return list_hosts();
	if (!strcmp(argv[1], "ping"))
		return ping_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "passkey"))
		return passkey_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "pairing") || !strcmp(argv[1], "devices")) {
#ifdef HAVE_SDBUS
		return (argv[1][0] == 'p' ? pairing_main : devices_main)(argc - 1, argv + 1);
#else
		fprintf(stderr, "btconsole: built without D-Bus support (DBUS=0): no \"%s\"\n", argv[1]);
		return 2;
#endif
	}
	if ((!strcmp(argv[1], "-i") || !strcmp(argv[1], "--adapter")) && argc > 3)
		return client(argv[3], argc > 4 ? atoi(argv[4]) : -1, argv[2]);
	return client(argv[1], argc > 2 ? atoi(argv[2]) : -1, NULL);
}
