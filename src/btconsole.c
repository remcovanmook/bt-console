// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole: a login console over Bluetooth RFCOMM, and a client for it.
 *
 *   btconsole serve [options] [-- command ...]   run the console server (as root)
 *   btconsole pairing --now                       ask the server to open pairing mode (pairing.c)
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
#include "console.h"
#include "enrol.h"
#include "forward.h"
#include "kmsg.h"
#include "link.h"
#include "session.h"
#include "util.h"
#include "devices.h"
#include "daemon.h"

static void usage(FILE *f)
{
	fprintf(f,
		"btconsole " VERSION ": a login console over Bluetooth RFCOMM\n"
		"\n"
		"usage: btconsole [-i ADAPTER] [--dmesg] NAME|ADDRESS [channel]   connect to a console\n"
		"       btconsole ping [-c N] [-i ADAPTER] NAME|ADDRESS [channel]   is the console there?\n"
		"       btconsole [-i ADAPTER] -L LOCAL:REMOTE[/udp] [-L ...] NAME|ADDRESS\n"
		"                                       forward ports to the box's localhost\n"
		"       btconsole -l, --list                   known hosts and paired devices\n"
		"       btconsole -V, --version\n"
		"       btconsole serve [options] [-- command ...]   run the server (btconsole serve --help)\n"
		"       btconsole status | reload            ask the running server (root)\n"
		"       btconsole drop NAME|ADDRESS          end that device's sessions on this server\n"
		"       btconsole pairing --now               open pairing mode (btconsole pairing --help)\n"
		"       btconsole devices [untrust|remove|enrol ...] paired devices (btconsole devices --help)\n"
		"       btconsole passkey set|clear|status     enrolment passkey for newly paired devices\n"
		"\n"
		"NAME is a name from ~/.btconsole/hosts (\"name address [channel]\" lines) or of a\n"
		"device paired with this machine; one found that way is added to the hosts file.\n"
		"It connects from the adapter paired with that device (-i: from this one).\n"
		"ADAPTER is hciN or the adapter's address. -k, --dmesg: start with the kernel log the\n"
		"server has buffered (a server run with --kmsg; others show only new messages, or none).\n"
		"-L LOCAL:REMOTE: listen on 127.0.0.1 port LOCAL and carry each connection (or each\n"
		"UDP sender) to port REMOTE on the box's localhost, as ssh -L does; /udp for UDP;\n"
		"PORT alone for the same port at both ends. The box's access list must give the port\n"
		"to this device (btconsole devices allow --forward). --forward-psm PSM: the box's, if\n"
		"it isn't 0x1001. A console session can run next to it: btconsole NAME in another\n"
		"terminal.\n"
		);
}


static void btconsole_dir(char *buf, size_t len)
{
	const char *home = getenv("HOME");
	char dir[256];

	if (!home || !*home)
		home = etc_user(getuid(), NULL, 0, NULL, dir, sizeof(dir)) == 0 ? dir : "/";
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
	printf("paired with this machine (connect by name, or a unique part of it):\n");
	if (dbus_print_paired() == 0)
		printf("  (none)\n");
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
	fprintf(stderr, "btconsole: don't know \"%s\": not an address, not in ~/.btconsole/hosts%s\n", who,
		", not a paired device");
	fprintf(stderr, "  (btconsole --list shows what is known)\n");
	return -1;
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
	else {
		n = dbus_paired_adapters(address, from, 4);
	}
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
				struct link_info li = LINK_UNKNOWN;
				long t2 = now_ms();

				link_local(sk, &li);
				close(sk);
				describe_pong(nl, desc, sizeof(desc));
				printf("  pong in %ld ms: %s\n", t2 - t1, desc);
				link_ping_line(nl, &li);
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

	static const struct option opts[] = {
		{ "count", required_argument, NULL, 'c' },
		{ "adapter", required_argument, NULL, 'i' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	while ((c = getopt_long(argc, argv, "+c:i:h", opts, NULL)) != -1) {
		switch (c) {
		case 'c':
			count = atoi(optarg);
			break;
		case 'i':
			adapter = optarg;
			break;
		default:
			fprintf(c == 'h' ? stdout : stderr,
				"usage: btconsole ping [-c COUNT] [-i ADAPTER] NAME|ADDRESS [channel]\n"
				"  connects, asks the console for a pong without starting a login, and says how long\n"
				"  it took and how the link is protected. Without an answer, an SDP query says whether\n"
				"  the box itself is there. Exit status 0 if any pong came back.\n"
				"  -c, --count N          N rounds, a second apart\n"
				"  -i, --adapter ADAPTER  from this adapter (hciN or its address)\n");
			return c == 'h' ? 0 : 2;
		}
	}
	if (optind >= argc || count < 1) {
		fprintf(stderr, "usage: btconsole ping [-c COUNT] [-i ADAPTER] NAME|ADDRESS [channel]\n");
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

/* btconsole -L ... NAME */
static int forwards(const char *who, const char *adapter, unsigned psm, const struct forward_spec *f, int n)
{
	char address[18], from[4][18];
	int channel = DEFAULT_CHANNEL, k;

	if (resolve(who, address, &channel) < 0)
		return 2;
	k = pick_sources(adapter, address, from);
	if (k < 0)
		return 2;
	return forward_client(address, who, strcmp(from[0], "00:00:00:00:00:00") ? from[0] : NULL, psm, f, n);
}

static int client(const char *who, int channel_arg, const char *adapter, int dmesg)
{
	struct sockaddr_rc addr;
	int sk = -1, channel = DEFAULT_CHANNEL, i, n = 0;
	char address[18], from[4][18];
	struct console_io io;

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

	link_local(sk, &console_link);
	if (dmesg)
		write_all(sk, KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	write_all(sk, "\r", 1);
	io = console_stream(&sk);
	return console_loop(&io, "before any output: is this device paired with the server? Its log says why");
}

int main(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) {
		puts("btconsole " VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "serve"))
		return serve_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "status") || !strcmp(argv[1], "reload") || !strcmp(argv[1], "drop"))
		return control_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "--list") || !strcmp(argv[1], "-l"))
		return list_hosts();
	if (!strcmp(argv[1], "ping"))
		return ping_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "passkey"))
		return passkey_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "pairing") || !strcmp(argv[1], "devices")) {
		return (argv[1][0] == 'p' ? pairing_main : devices_main)(argc - 1, argv + 1);
	}
	{
		static const struct option opts[] = {
			{ "adapter", required_argument, NULL, 'i' },
			{ "dmesg", no_argument, NULL, 'k' },
			{ "forward", required_argument, NULL, 'L' },
			{ "forward-psm", required_argument, NULL, 'P' },
			{ NULL, 0, NULL, 0 }
		};
		struct forward_spec f[16];
		const char *adapter = NULL;
		int dmesg = 0, c, nf = 0;
		long psm = DEFAULT_FORWARD_PSM;

		while ((c = getopt_long(argc, argv, "+i:kL:", opts, NULL)) != -1) {
			if (c == 'k') {
				dmesg = 1;
			} else if (c == 'L') {
				if (nf == 16 || forward_parse(optarg, &f[nf]) < 0) {
					fprintf(stderr, "btconsole: -L %s: LOCAL:REMOTE, LOCAL:REMOTE/udp or PORT (16 at most)\n", optarg);
					return 2;
				}
				nf++;
			} else if (c == 'P') {
				psm = strtol(optarg, NULL, 0);
				if (!forward_psm_valid(psm)) {
					fprintf(stderr, "btconsole: --forward-psm %s: odd, its upper byte even, 0x1001 or above\n", optarg);
					return 2;
				}
			} else if (c == 'i') {
				adapter = optarg;
			} else {
				usage(stderr);
				return 2;
			}
		}
		if (nf) {
			if (optind + 1 != argc || dmesg) {
				usage(stderr);
				return 2;
			}
			return forwards(argv[optind], adapter, psm, f, nf);
		}
		if (optind >= argc || optind + 2 < argc) {
			usage(stderr);
			return 2;
		}
		return client(argv[optind], optind + 1 < argc ? atoi(argv[optind + 1]) : -1, adapter, dmesg);
	}
}
