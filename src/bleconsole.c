// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * bleconsole: btconsole's friend for Bluetooth Low Energy.
 *
 *   bleconsole NAME|ADDRESS            connect to a BLE serial adapter (an Airconsole, an HM-10,
 *                                      anything with a Nordic UART Service, ...) or to a
 *                                      bleconsole server; "~." quits
 *   bleconsole scan                    look for them
 *   bleconsole ping NAME|ADDRESS       is a bleconsole server there?
 *   bleconsole serve [-- command ...]  a login console as a Nordic UART Service (bleserve.c)
 *
 * The client talks ATT on an L2CAP socket itself (gatt.c); bluetoothd is only asked for scans and
 * names. The server registers its service with bluetoothd. docs/BLE.md has the rest.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ble.h"
#include "console.h"
#include "kmsg.h"
#include "link.h"
#include "minigatt.h"
#include "session.h"
#include "util.h"

#define SCAN_SECONDS	8

/* ---- ~/.bleconsole/hosts: "name address public|random [profile]" ---- */

struct host {
	char name[128], address[18], profile[40];
	int random;	/* -1: not known */
};

static void hosts_path(char *buf, size_t len, int dir_only)
{
	const char *home = getenv("HOME");
	struct passwd *pw;

	if (!home || !*home) {
		pw = getpwuid(getuid());
		home = pw ? pw->pw_dir : "/";
	}
	snprintf(buf, len, "%s/.bleconsole%s", home, dir_only ? "" : "/hosts");
}

static int is_address(const char *s)
{
	bdaddr_t ba;

	return str2ba(s, &ba) == 0;
}

static void clean_address(const char *s, char out[18])
{
	int i;

	for (i = 0; i < 17; i++)
		out[i] = s[i] == '-' ? ':' : toupper((unsigned char)s[i]);
	out[17] = 0;
}

/* The entry called NAME, or with NAME NULL each entry printed; the number matched. */
static int hosts_find(const char *name, struct host *out)
{
	char path[PATH_MAX], line[512], type[16], addr[32];
	struct host h;
	int n = 0, f;
	FILE *fp;

	hosts_path(path, sizeof(path), 0);
	fp = fopen(path, "re");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		char *hash = strchr(line, '#');

		if (hash)
			*hash = 0;
		type[0] = h.profile[0] = 0;
		f = sscanf(line, "%127s %31s %15s %39s", h.name, addr, type, h.profile);
		if (f < 2 || !is_address(addr))
			continue;
		clean_address(addr, h.address);
		h.random = !strcasecmp(type, "random") ? 1 : !strcasecmp(type, "public") ? 0 : -1;
		if (!name) {
			printf("  %-24s %s  %-6s %s\n", h.name, h.address, h.random == 1 ? "random" : "public", h.profile);
			n++;
		} else if (!strcasecmp(name, h.name)) {
			*out = h;
			fclose(fp);
			return 1;
		}
	}
	fclose(fp);
	return n;
}

static void hosts_add(const char *name, const char *address, int random, const char *profile, const char *comment)
{
	char dir[PATH_MAX], path[PATH_MAX], clean[128];
	struct stat st;
	int i, fresh;
	FILE *f;

	for (i = 0; name[i] && i < 127; i++)
		clean[i] = isspace((unsigned char)name[i]) ? '-' : name[i];
	clean[i] = 0;
	hosts_path(dir, sizeof(dir), 1);
	mkdir(dir, 0700);
	hosts_path(path, sizeof(path), 0);
	fresh = stat(path, &st) < 0;
	f = fopen(path, "ae");
	if (!f)
		return;
	if (fresh)
		fputs("# bleconsole hosts: name  address  public|random  [profile]\n"
		      "# \"bleconsole NAME\" connects to ADDRESS. A name found in a scan is added here.\n", f);
	fprintf(f, "%-16s %s %s %s    # %s\n", clean, address, random == 1 ? "random" : "public", profile, comment);
	fclose(f);
	fprintf(stderr, "[bleconsole] saved as \"%s\" in %s\n", clean, path);
}

/* ---- options the client commands share ---- */

struct target {
	const char *adapter;
	int random;		/* -r; -1: not said */
	int encrypt, no_cr, pace_ms, dmesg;
	struct gatt_want want;
	/* resolved: */
	struct host host;
	char name[128];
	int save;		/* found by a scan: save it once it worked */
};

static int resolve(struct target *t, const char *who)
{
	struct host *h = &t->host;

	memset(h, 0, sizeof(*h));
	h->random = -1;
	snprintf(t->name, sizeof(t->name), "%s", who);
	if (is_address(who)) {
		clean_address(who, h->address);
#ifdef HAVE_SDBUS
		if (t->random < 0) {
			struct ble_dev d;

			if (ble_known(h->address, &d) == 0)
				h->random = d.random;
		}
#endif
	} else if (!hosts_find(who, h)) {
#ifdef HAVE_SDBUS
		struct ble_dev d;
		int r;

		fprintf(stderr, "[bleconsole] looking for \"%s\"...\n", who);
		r = ble_find(t->adapter, who, SCAN_SECONDS, &d);
		if (r == -2)
			return -1;
		if (r == 0) {
			fprintf(stderr, "[bleconsole] %s: %s (%s)\n", who, d.name, d.address);
			snprintf(h->address, sizeof(h->address), "%s", d.address);
			h->random = d.random;
			snprintf(t->name, sizeof(t->name), "%s", d.name);
			t->save = 1;
		} else
#endif
		{
			fprintf(stderr, "bleconsole: don't know \"%s\": not an address, not in ~/.bleconsole/hosts%s\n", who,
#ifdef HAVE_SDBUS
				", not seen in a scan\n  (bleconsole scan shows what is in range)"
#else
				"\n  (built without D-Bus: no scan. Give the address, with -r if it's a random one)"
#endif
				);
			return -1;
		}
	}
	if (t->random >= 0)
		h->random = t->random;
	if (h->random < 0)
		h->random = 0;
	if (!t->want.profile && !t->want.service && h->profile[0] && ble_profile_named(h->profile))
		t->want.profile = h->profile;
	return 0;
}

/* Connect and find the serial service. 0, or -1 having said why. */
static int open_target(struct target *t, struct gatt *g, int quiet)
{
	bdaddr_t src;
	int fd, e;

	if (t->adapter && bt_adapter_address(t->adapter, &src) < 0) {
		fprintf(stderr, "bleconsole: no adapter %s\n", t->adapter);
		return -1;
	}
	fd = gatt_connect(t->adapter ? &src : NULL, t->host.address, t->host.random);
	if (fd < 0) {
		e = -fd;
		if (quiet)
			printf("no answer from %s (%s): %s\n", t->name, t->host.address, strerror(e));
		else
			fprintf(stderr, "bleconsole: connect to %s (%s address): %s\n", t->host.address,
				t->host.random ? "random" : "public", strerror(e));
		if (quiet)
			return -1;
		if (e == EHOSTDOWN || e == ETIMEDOUT || e == ECONNREFUSED || e == EHOSTUNREACH)
			fprintf(stderr, "  (out of range, switched off, connected to someone else, or its address is a %s one: %s)\n",
				t->host.random ? "public" : "random", t->host.random ? "leave out -r" : "try -r");
		else if (e == EBUSY)
			fprintf(stderr, "  (this machine's Bluetooth service already holds a connection to it: bluetoothctl disconnect %s)\n",
				t->host.address);
		else if (e == EAFNOSUPPORT || e == EPROTONOSUPPORT)
			fprintf(stderr, "  (no Bluetooth support in this kernel)\n");
		else if (e == ENETDOWN || e == ENODEV || e == EADDRNOTAVAIL)
			fprintf(stderr, "  (no Bluetooth adapter that is switched on)\n");
		return -1;
	}
	memset(g, 0, sizeof(*g));
	g->fd = fd;
	g->pace_ms = t->pace_ms;
	if (t->encrypt && gatt_encrypt(g) < 0)
		fprintf(stderr, "[bleconsole] --encrypt: %s\n", strerror(errno));
	if (gatt_setup(g, &t->want) < 0) {
		if (quiet)
			printf("%s (%s) answers, but: %s\n", t->name, t->host.address, g->err);
		else
			fprintf(stderr, "bleconsole: %s: %s\n", t->host.address, g->err);
		close(fd);
		return -1;
	}
	if (g->psm) {
		/* the console on an L2CAP channel: open it on the link the ATT channel holds, then let that go */
		int c = ble_channel_connect(t->adapter ? &src : NULL, t->host.address, t->host.random, g->psm);

		if (c >= 0) {
			close(fd);
			g->fd = c;
			g->stream = 1;
			g->qlen = 0;
		} else {
			if (!quiet)
				fprintf(stderr, "[bleconsole] its L2CAP channel (PSM 0x%02x) doesn't open: %s. Using the service\r\n",
					g->psm, c == -ENOSYS || c == -ECONNABORTED ? "refused; is this device paired with it?" :
					strerror(-c));
			t->want.no_channel = 1;
			g->psm = 0;
			if (gatt_setup(g, &t->want) < 0) {
				if (quiet)
					printf("%s (%s) answers, but: %s\n", t->name, t->host.address, g->err);
				else
					fprintf(stderr, "bleconsole: %s: %s\n", t->host.address, g->err);
				close(fd);
				return -1;
			}
		}
	}
	if (t->save) {
		hosts_add(t->name, t->host.address, t->host.random, g->profile, "found in a scan");
		t->save = 0;
	}
	return 0;
}

/* ---- commands ---- */

static void usage(FILE *f)
{
	fprintf(f,
		"bleconsole " VERSION ": a serial console over Bluetooth Low Energy\n"
		"\n"
		"usage: bleconsole [options] NAME|ADDRESS      connect (\"~.\" at the start of a line quits)\n"
		"       bleconsole scan [-a] [-t SECONDS] [-i ADAPTER]   BLE serial adapters in range (-a: every LE device)\n"
		"       bleconsole ping [-c N] NAME|ADDRESS    is a bleconsole server there?\n"
		"       bleconsole -l, --list                  the hosts file\n"
		"       bleconsole --profiles                  the adapters it knows\n"
		"       bleconsole -V, --version\n"
		"       bleconsole serve [options] [-- command ...]   run the server (bleconsole serve --help)\n"
		"\n"
		"NAME is a name from ~/.bleconsole/hosts (\"name address public|random [profile]\" lines)\n"
		"or of a device a scan finds; one found that way is added to the hosts file.\n"
		"\n"
		"options:\n"
		"  -i, --adapter ADAPTER  connect from this adapter (hciN or its address)\n"
		"  -r, --random           ADDRESS is a random address (default: what bluetoothd saw, else public)\n"
		"  -p, --profile NAME     the adapter's kind (default: found by its services)\n"
		"      --service UUID --write UUID --notify UUID\n"
		"                         an adapter it doesn't know: its service and characteristics\n"
		"  -b, --baud N           Airconsole: set the serial line to N baud, 8N1\n"
		"      --raw              Airconsole: plain bytes, no Telnet\n"
		"      --encrypt          ask for an encrypted link first (pairs if needed)\n"
		"      --pace MS          wait MS after each packet sent, for an adapter that drops pasted text\n"
		"      --no-cr            don't send a CR on connecting\n"
		"  -k, --dmesg            a bleconsole server run with --kmsg: start with the kernel log\n"
		"                         it has buffered, not only new messages\n"
		"      --no-channel       a bleconsole server: its GATT service, not its L2CAP channel\n");
}

static const struct option client_opts[] = {
	{ "adapter", required_argument, NULL, 'i' },
	{ "random", no_argument, NULL, 'r' },
	{ "profile", required_argument, NULL, 'p' },
	{ "service", required_argument, NULL, 'S' },
	{ "write", required_argument, NULL, 'W' },
	{ "notify", required_argument, NULL, 'N' },
	{ "baud", required_argument, NULL, 'b' },
	{ "raw", no_argument, NULL, 'R' },
	{ "encrypt", no_argument, NULL, 'E' },
	{ "pace", required_argument, NULL, 'P' },
	{ "no-cr", no_argument, NULL, 'C' },
	{ "dmesg", no_argument, NULL, 'k' },
	{ "no-channel", no_argument, NULL, 'L' },
	{ "count", required_argument, NULL, 'c' },
	{ "help", no_argument, NULL, 'h' },
	{ NULL, 0, NULL, 0 }
};

/* 0: go on, 1: help was printed, -1: bad options. */
static int parse_client(int argc, char **argv, struct target *t, int *count)
{
	uint8_t u[16];
	int c;

	memset(t, 0, sizeof(*t));
	t->random = -1;
	while ((c = getopt_long(argc, argv, "+i:rp:b:c:kh", client_opts, NULL)) != -1) {
		switch (c) {
		case 'i': t->adapter = optarg; break;
		case 'r': t->random = 1; break;
		case 'p':
			if (!ble_profile_named(optarg)) {
				fprintf(stderr, "bleconsole: no profile \"%s\" (bleconsole --profiles lists them)\n", optarg);
				return -1;
			}
			t->want.profile = optarg;
			break;
		case 'S': t->want.service = optarg; break;
		case 'W': t->want.write = optarg; break;
		case 'N': t->want.notify = optarg; break;
		case 'b': t->want.baud = atol(optarg); break;
		case 'R': t->want.raw = 1; break;
		case 'E': t->encrypt = 1; break;
		case 'P': t->pace_ms = atoi(optarg); break;
		case 'C': t->no_cr = 1; break;
		case 'k': t->dmesg = 1; break;
		case 'L': t->want.no_channel = 1; break;
		case 'c':
			if (!count)
				return -1;
			*count = atoi(optarg);
			break;
		case 'h':
			usage(stdout);
			return 1;
		default:
			return -1;
		}
	}
	if (t->want.service || t->want.write || t->want.notify) {
		if (!t->want.service || (!t->want.write && !t->want.notify)) {
			fprintf(stderr, "bleconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)\n");
			return -1;
		}
		if (!t->want.write)
			t->want.write = t->want.notify;
		if (!t->want.notify)
			t->want.notify = t->want.write;
		if (uuid_parse(t->want.service, u) < 0 || uuid_parse(t->want.write, u) < 0 || uuid_parse(t->want.notify, u) < 0) {
			fprintf(stderr, "bleconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)\n");
			return -1;
		}
	}
	if (t->pace_ms < 0 || t->pace_ms > 1000 || t->want.baud < 0)
		return -1;
	return 0;
}

static int client_main(int argc, char **argv)
{
	struct console_io io;
	struct target t;
	struct gatt g;
	int r;

	r = parse_client(argc, argv, &t, NULL);
	if (r)
		return r < 0 ? 2 : 0;
	if (optind + 1 != argc) {
		usage(stderr);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	if (resolve(&t, argv[optind]) < 0)
		return 2;
	if (open_target(&t, &g, 0) < 0)
		return 1;
	if (g.stream)
		fprintf(stderr, "[bleconsole] connected to %s (its L2CAP channel); ~. to quit\r\n", t.host.address);
	else
		fprintf(stderr, "[bleconsole] connected to %s (%s, %u bytes a packet); ~. to quit\r\n", t.host.address,
			g.profile, (unsigned)g.chunk);
	link_local(g.fd, &console_link);
	if (console_link.le < 0)
		console_link.le = 1;
	if (t.dmesg)
		gatt_send(&g, KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	if (!t.no_cr)
		gatt_send(&g, "\r", 1);
	io = gatt_console(&g);
	r = console_loop(&io, NULL);
	close(g.fd);
	return r;
}

#define PING_REPLY_MS	3000

static int ping_once(struct target *t, long *connect_ms)
{
	char line[512], desc[512], *pong;
	long t0 = now_ms(), t1, end;
	size_t len = 0;
	struct gatt g;

	if (open_target(t, &g, 1) < 0)
		return 0;
	t1 = now_ms();
	printf("connected to %s (%s, %s) in %ld ms\n", t->name, t->host.address, g.stream ? "L2CAP channel" : g.profile, t1 - t0);
	gatt_send(&g, PING_MARKER, sizeof(PING_MARKER) - 1);
	end = t1 + PING_REPLY_MS;
	line[0] = 0;
	while (len < sizeof(line) - 1) {
		struct pollfd p = { .fd = g.fd, .events = POLLIN };
		long left = end - now_ms();
		ssize_t n;

		if (!g.qlen && (left <= 0 || poll(&p, 1, left) <= 0))
			break;
		n = gatt_recv(&g, line + len, sizeof(line) - 1 - len);
		if (n < 0)
			break;
		len += n;
		line[len] = 0;
		if ((pong = strstr(line, "btconsole-pong")) && strchr(pong, '\n')) {
			struct link_info li = LINK_UNKNOWN;
			long t2 = now_ms();

			link_local(g.fd, &li);
			close(g.fd);
			describe_pong(pong, desc, sizeof(desc));
			printf("  pong in %ld ms: %s\n", t2 - t1, desc);
			link_ping_line(pong, &li);
			*connect_ms = t1 - t0;
			return 1;
		}
	}
	close(g.fd);
	printf("  no pong within %d s: not a bleconsole server (a serial adapter doesn't answer a ping)\n",
	       PING_REPLY_MS / 1000);
	return 0;
}

static int ping_main(int argc, char **argv)
{
	long ms, min = -1, max = 0, sum = 0;
	int count = 1, pongs = 0, i, r;
	struct target t;

	r = parse_client(argc, argv, &t, &count);
	if (r)
		return r < 0 ? 2 : 0;
	if (optind + 1 != argc || count < 1) {
		fprintf(stderr, "usage: bleconsole ping [-c COUNT] [options] NAME|ADDRESS\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (resolve(&t, argv[optind]) < 0)
		return 2;
	for (i = 0; i < count; i++) {
		if (i)
			sleep(1);
		if (ping_once(&t, &ms)) {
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

static int scan_main(int argc, char **argv)
{
#ifdef HAVE_SDBUS
	static struct ble_dev devs[128];
	const char *adapter = NULL;
	int seconds = SCAN_SECONDS, all = 0, c, n, i;

	static const struct option opts[] = {
		{ "all", no_argument, NULL, 'a' },
		{ "adapter", required_argument, NULL, 'i' },
		{ "time", required_argument, NULL, 't' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	while ((c = getopt_long(argc, argv, "+ai:t:h", opts, NULL)) != -1) {
		switch (c) {
		case 'a': all = 1; break;
		case 'i': adapter = optarg; break;
		case 't': seconds = atoi(optarg); break;
		default:
			fprintf(c == 'h' ? stdout : stderr,
				"usage: bleconsole scan [-a] [-t SECONDS] [-i ADAPTER]\n"
				"  lists the BLE devices in range that advertise a serial service it knows.\n"
				"  -a, --all              every LE device (many adapters don't advertise their service)\n"
				"  -t, --time SECONDS     how long to scan (default %d)\n"
				"  -i, --adapter ADAPTER  with this adapter (hciN or its address)\n", SCAN_SECONDS);
			return c == 'h' ? 0 : 2;
		}
	}
	if (seconds < 1 || seconds > 120)
		return 2;
	fprintf(stderr, "scanning for %d s...\n", seconds);
	n = ble_scan(adapter, seconds, all, devs, 128);
	if (n < 0)
		return 1;
	if (!n) {
		printf("nothing found%s\n", all ? "" : " that advertises a serial service (bleconsole scan -a shows every LE device)");
		return 1;
	}
	printf("%-28s %-17s  %-6s %5s  %s\n", "name", "address", "type", "rssi", "profile");
	for (i = 0; i < n; i++)
		printf("%-28s %s  %-6s %5d  %s\n", devs[i].name[0] ? devs[i].name : "-", devs[i].address,
		       devs[i].random == 1 ? "random" : "public", devs[i].rssi, devs[i].profile ? devs[i].profile->name : "-");
	return 0;
#else
	fprintf(stderr, "bleconsole: built without D-Bus support (DBUS=0): no scan. Find the address with bluetoothctl.\n");
	return 2;
#endif
}

int main(int argc, char **argv)
{
	char path[PATH_MAX];
	size_t i;

	prog = "bleconsole";
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) {
		puts("bleconsole " VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "--list") || !strcmp(argv[1], "-l")) {
		hosts_path(path, sizeof(path), 0);
		printf("%s:\n", path);
		if (!hosts_find(NULL, NULL))
			printf("  (none)\n");
		return 0;
	}
	if (!strcmp(argv[1], "--profiles")) {
		for (i = 0; i < ble_n_profiles; i++)
			printf("%-11s %s\n            service %s\n", ble_profiles[i].name, ble_profiles[i].what,
			       ble_profiles[i].service);
		return 0;
	}
	if (!strcmp(argv[1], "scan"))
		return scan_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "ping"))
		return ping_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "serve")) {
#ifdef HAVE_SDBUS
		return ble_serve(argc - 1, argv + 1);
#else
		if (argc > 2 && (!strcmp(argv[2], "-h") || !strcmp(argv[2], "--help"))) {
			printf("usage: bleconsole serve [options] [-- command ...]\n\n"
			       "Built without D-Bus: minigatt serves the console over BLE while this runs, with these\n"
			       "options: --adapter, --name, --psm, --idle-timeout, --first-input-timeout, --no-winsize\n"
			       "(as bleconsole serve's with bluetoothd).\n");
			return 0;
		}
		return mg_serve(argv + 2);
#endif
	}
	return client_main(argc, argv);
}
