// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole: a login console over Bluetooth, and a client for it.
 *
 *   btconsole serve [options] [-- command ...]   run the console server (as root)
 *   btconsole pairing --now                       ask the server to open pairing mode (pairing.c)
 *   btconsole on-demand --now                     put the console on the air for a while (ondemand.c)
 *   btconsole devices [untrust|remove|enrol WHO]  paired devices, by name (devices.c)
 *   btconsole passkey set|clear|status            enrolment passkey (enrol.c)
 *   btconsole NAME|ADDRESS [channel]              connect to a console ("~." quits)
 *   btconsole ping NAME, btconsole scan           is it there; what is in range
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
 * The client reaches a box over RFCOMM, over Bluetooth LE (an L2CAP channel, or the GATT service
 * btconsole serve and BLE serial adapters offer: gatt.c), whichever answers: race() below.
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
#include <strings.h>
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
#include "ble.h"
#include "clientauth.h"
#include "console.h"
#include "enrol.h"
#include "forward.h"
#include "givenkeys.h"
#include "keycmd.h"
#include "hosts.h"
#include "kmsg.h"
#include "link.h"
#include "ondemand.h"
#include "session.h"
#include "util.h"
#include "devices.h"
#include "daemon.h"

#define SCAN_SECONDS	8
#define HEAD_START_MS	500	/* before the second transport starts, with no history */
#define HEAD_MIN_MS		250	/* the least head start, after a fast connection */
#define HEAD_MAX_MS		750	/* the most, however slow the first was before */

static void usage(FILE *f)
{
	fprintf(f,
		"btconsole " VERSION ": a login console over Bluetooth\n"
		"\n"
		"usage: btconsole [options] NAME|ADDRESS [channel]   connect (\"~.\" at the start of a line quits)\n"
		"       btconsole ping [--all] [-c N] [options] NAME|ADDRESS [channel]   is the console there?\n"
		"       btconsole [options] -L LOCAL:REMOTE[/udp] [-R BOX:LOCAL] [...] [-N] NAME|ADDRESS\n"
		"                                       the console, and ports forwarded to the box's localhost\n"
		"                                       (-L), or from it to this machine's (-R)\n"
		"       btconsole scan [-a] [-t SECONDS] [-i ADAPTER]   what is in range, and paired\n"
		"       btconsole --list                     known hosts and paired devices\n"
		"       btconsole --profiles                   the BLE serial adapters it knows\n"
		"       btconsole -V, --version\n"
		"       btconsole serve [options] [-- command ...]   run the server (btconsole serve --help)\n"
		"       btconsole status | reload            ask the running server (root)\n"
		"       btconsole drop NAME|ADDRESS          end that device's sessions on this server\n"
		"       btconsole pairing --now               open pairing mode (btconsole pairing --help)\n"
		"       btconsole on-demand --now             put a console that is off the air on it, for a while\n"
		"       btconsole devices [untrust|remove|enrol ...] paired devices (btconsole devices --help)\n"
		"       btconsole passkey set|clear|status     enrolment passkey for newly paired devices\n"
		"\n"
		"NAME is a name from ~/.btconsole/hosts, of a device paired with this machine, or of one an\n"
		"LE scan finds; one found that way is added to the hosts file. The client connects over\n"
		"RFCOMM and Bluetooth LE at once and keeps whichever opens first (LE: the box's L2CAP\n"
		"channel; its GATT service only when nothing else answers); a BLE serial adapter (an\n"
		"Airconsole, an HM-10, anything with a Nordic UART Service) over LE alone.\n"
		"\n"
		"options:\n"
		"  -i, --adapter ADAPTER  connect from this adapter (hciN or its address; default: the one\n"
		"                         paired with the box)\n"
		"  -k, --dmesg            start with the kernel log the server has buffered (a server run\n"
		"                         with --kmsg; others show only new messages, or none)\n"
		"      --no-rfcomm        Bluetooth LE only\n"
		"      --no-ble           RFCOMM only\n"
		"      --no-channel       LE through the GATT service, not the box's L2CAP channel\n"
		"      --no-cr            don't send a CR on connecting\n"
		"  -v, --verbose          say what it connected to and how (-vv: which connection started\n"
		"                         when, which won and why the other lost; also BTCONSOLE_DEBUG=1)\n"
		"logging in (as ssh: the box checks the user's ~/.ssh/authorized_keys):\n"
		"  USER@NAME, -l, --login USER\n"
		"                         log in as USER (default: the hosts file's user=, else your own\n"
		"                         name, and the box's login prompt if no key works)\n"
		"  -I, --identity FILE    offer this key first (default: the hosts file's identity=), then\n"
		"                         ssh-agent's keys, then ~/.ssh/id_ed25519 and id_ecdsa. Ed25519\n"
		"                         and ECDSA P-256; an encrypted key file through the agent\n"
		"BLE serial adapters (these imply --no-rfcomm):\n"
		"  -r, --random           ADDRESS is a random address (default: what bluetoothd saw, else public)\n"
		"  -p, --profile NAME     the adapter's kind (default: found by its services)\n"
		"      --service UUID --write UUID --notify UUID\n"
		"                         an adapter it doesn't know: its service and characteristics\n"
		"  -b, --baud N           Airconsole: set the serial line to N baud, 8N1\n"
		"      --raw              Airconsole: plain bytes, no Telnet\n"
		"      --encrypt          ask for an encrypted link first (pairs if needed)\n"
		"      --pace MS          wait MS after each packet sent, for an adapter that drops pasted text\n"
		"port forwarding:\n"
		"  -L LOCAL:REMOTE        listen on 127.0.0.1 port LOCAL and carry each connection (or each\n"
		"                         UDP sender) to port REMOTE on the box's localhost, as ssh -L does,\n"
		"                         for as long as the console session lasts; /udp for UDP; PORT alone\n"
		"                         for the same port at both ends; LOCAL 0 for a free port, which it\n"
		"                         says before the session starts. The box's access list must give\n"
		"                         the port to this device (btconsole devices allow --forward).\n"
		"  -R BOX:LOCAL           have the box listen on its localhost port BOX (1024 and up) and\n"
		"                         carry each connection there to port LOCAL on this machine's\n"
		"                         localhost, as ssh -R does, e.g. a proxy for the box's package\n"
		"                         manager; TCP only; PORT alone for the same port at both ends.\n"
		"                         If BOX is in use on the box, btconsole stops and says so\n"
		"  -N, --no-console       forwards only, until interrupted (^C); each -L's local port on\n"
		"                         stdout once they're up\n"
		"      --forward-psm PSM  the box's, if it isn't 0x1001\n"
		);
}

/* ---- the hosts file (hosts.c) ---- */

static void home_dir(char *buf, size_t len, const char *sub)
{
	const char *home = getenv("HOME");
	char dir[256];

	if (!home || !*home)
		home = etc_user(getuid(), NULL, 0, NULL, dir, sizeof(dir)) == 0 ? dir : "/";
	snprintf(buf, len, "%s/%s", home, sub);
}

static void hosts_files(char path[PATH_MAX], char old[PATH_MAX])
{
	home_dir(path, PATH_MAX, ".btconsole/hosts");
	home_dir(old, PATH_MAX, ".bleconsole/hosts");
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

static int print_fn(const struct host *h, void *ud)
{
	char classic[40] = "", le[64] = "", line[256];
	size_t n;

	if (h->classic[0])
		snprintf(classic, sizeof(classic), "%s channel %d", h->classic, h->channel > 0 ? h->channel : DEFAULT_CHANNEL);
	if (h->le[0])
		snprintf(le, sizeof(le), "le %s%s", h->le, h->le_random == 1 ? " (random)" : "");
	snprintf(line, sizeof(line), "  %-20s %-28s %-30s%s%s", h->name, classic, le, h->profile[0] ? " profile " : "",
		 h->profile);
	for (n = strlen(line); n && line[n - 1] == ' '; n--)
		line[n - 1] = 0;
	puts(line);
	(*(int *)ud)++;
	return 0;
}

static int list_hosts(void)
{
	char path[PATH_MAX], old[PATH_MAX];
	int n = 0;

	hosts_files(path, old);
	printf("%s:\n", path);
	hosts_each(path, old, print_fn, &n);
	if (!n)
		printf("  (none)\n");
	printf("paired with this machine (connect by name, or a unique part of it):\n");
	if (dbus_print_paired() == 0)
		printf("  (none)\n");
	return 0;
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

/* ---- the client's options ---- */

enum { RFCOMM, L2CAP, GATT };
static const char *const transport[] = { "rfcomm", "l2cap", "gatt" };
#define ONLY(t)		(1 << (t))
#define ANY		(ONLY(RFCOMM) | ONLY(L2CAP) | ONLY(GATT))

struct target {
	/* options */
	const char *adapter;
	int channel_arg, random, encrypt, no_cr, pace_ms, dmesg;
	int no_rfcomm, no_ble;
	struct gatt_want want;
	const char *user;	/* -l, or USER@ in front of the name */
	const char *identity;	/* -I */
	/* resolved */
	const char *who;
	struct host h;		/* the hosts file's entry, and what connecting adds to it */
	int by_name;		/* WHO is a name: keep what was learned in the hosts file */
	int found;		/* found among the paired devices or in a scan: say it is saved */
	int channel;
	char le[18];		/* the LE address: h.le, or the classic address */
	int le_random;
	char from[4][18];	/* RFCOMM: the adapters to try, in turn */
	int nfrom;
	bdaddr_t le_src;	/* LE: from this adapter, if le_from */
	int le_from;
	char key[33];		/* this machine was given a key for the box: only that will do, and it never pairs */
};

static const struct option client_opts[] = {
	{ "adapter", required_argument, NULL, 'i' },
	{ "dmesg", no_argument, NULL, 'k' },
	{ "forward", required_argument, NULL, 'L' },
	{ "reverse", required_argument, NULL, 'R' },
	{ "forward-psm", required_argument, NULL, 'F' },
	{ "no-console", no_argument, NULL, 'N' },
	{ "no-rfcomm", no_argument, NULL, '4' },
	{ "no-ble", no_argument, NULL, '5' },
	{ "no-channel", no_argument, NULL, '6' },
	{ "no-cr", no_argument, NULL, 'C' },
	{ "verbose", no_argument, NULL, 'v' },
	{ "random", no_argument, NULL, 'r' },
	{ "profile", required_argument, NULL, 'p' },
	{ "service", required_argument, NULL, 'S' },
	{ "write", required_argument, NULL, 'W' },
	{ "notify", required_argument, NULL, 'n' },
	{ "baud", required_argument, NULL, 'b' },
	{ "raw", no_argument, NULL, 'X' },
	{ "encrypt", no_argument, NULL, 'E' },
	{ "pace", required_argument, NULL, 'P' },
	{ "count", required_argument, NULL, 'c' },
	{ "all", no_argument, NULL, 'A' },
	{ "login", required_argument, NULL, 'l' },
	{ "identity", required_argument, NULL, 'I' },
	{ "help", no_argument, NULL, 'h' },
	{ NULL, 0, NULL, 0 }
};

struct extra {		/* what only one command takes */
	struct forward_spec f[16], rf[16];
	int nf, nrf, no_console;
	long long psm;
	int count, all;
};

/* PING: the ping command's options. 0: go on, 1: help was printed, -1: bad options (said why). */
static int parse_client(int argc, char **argv, int ping, struct target *t, struct extra *x)
{
	uint8_t u[16];
	char *pos[3];
	int c, k, npos = 0, le_only = 0;
	long long v;
	char *end;

	memset(t, 0, sizeof(*t));
	memset(x, 0, sizeof(*x));
	t->random = -1;
	t->channel_arg = -1;
	client_verbose = getenv("BTCONSOLE_DEBUG") ? 2 : 0;
	x->psm = DEFAULT_FORWARD_PSM;
	x->count = 1;
	/* options before NAME, after it and after the channel alike: getopt stops at each word that isn't one
	 * (musl's doesn't reorder), which goes in POS; after "--" everything does */
	for (;;) {
		c = getopt_long(argc, argv, "+i:kL:R:Nvrp:b:c:l:I:h", client_opts, NULL);
		if (c == -1) {
			if (optind >= argc)
				break;
			if (!strcmp(argv[optind - 1], "--")) {
				while (optind < argc && npos < 3)
					pos[npos++] = argv[optind++];
				if (optind < argc)
					npos++;
				break;
			}
			if (npos < 3)
				pos[npos] = argv[optind];
			npos++;
			optind++;
			continue;
		}
		switch (c) {
		case 'i': t->adapter = optarg; break;
		case 'k': t->dmesg = 1; break;
		case '4': t->no_rfcomm = 1; break;
		case '5': t->no_ble = 1; break;
		case '6': t->want.no_channel = 1; break;
		case 'C': t->no_cr = 1; break;
		case 'v': client_verbose++; break;
		case 'l':
			if (!*optarg || strlen(optarg) > 32 || strchr(optarg, ' ')) {
				fprintf(stderr, "btconsole: -l %s: a user name\n", optarg);
				return -1;
			}
			t->user = optarg;
			break;
		case 'I': t->identity = optarg; break;
		case 'r': t->random = 1; le_only = 1; break;
		case 'p':
			if (!ble_profile_named(optarg)) {
				fprintf(stderr, "btconsole: no profile \"%s\" (btconsole --profiles lists them)\n", optarg);
				return -1;
			}
			t->want.profile = optarg;
			le_only = 1;
			break;
		case 'S': t->want.service = optarg; le_only = 1; break;
		case 'W': t->want.write = optarg; le_only = 1; break;
		case 'n': t->want.notify = optarg; le_only = 1; break;
		case 'b':
			v = strtol(optarg, &end, 10);
			if (end == optarg || *end || v < 1) {
				fprintf(stderr, "btconsole: --baud %s: a number, such as 115200\n", optarg);
				return -1;
			}
			t->want.baud = v;
			le_only = 1;
			break;
		case 'X': t->want.raw = 1; le_only = 1; break;
		case 'E': t->encrypt = 1; le_only = 1; break;
		case 'P':
			v = strtol(optarg, &end, 10);
			if (end == optarg || *end || v < 0 || v > 1000) {
				fprintf(stderr, "btconsole: --pace %s: milliseconds, 0-1000\n", optarg);
				return -1;
			}
			t->pace_ms = v;
			le_only = 1;
			break;
		case 'L':
			if (ping) {
				fprintf(stderr, "btconsole: ping doesn't take -L, -R or -N\n");
				return -1;
			}
			if (x->nf == 16 || forward_parse(optarg, &x->f[x->nf]) < 0) {
				fprintf(stderr, "btconsole: -L %s: LOCAL:REMOTE, LOCAL:REMOTE/udp or PORT (16 at most)\n", optarg);
				return -1;
			}
			x->nf++;
			break;
		case 'R':
			if (ping) {
				fprintf(stderr, "btconsole: ping doesn't take -L, -R or -N\n");
				return -1;
			}
			if (x->nrf == 16 || forward_parse_reverse(optarg, &x->rf[x->nrf]) < 0) {
				fprintf(stderr, "btconsole: -R %s: BOX:LOCAL or PORT, TCP, BOX 1024 and up (16 at most)\n", optarg);
				return -1;
			}
			x->nrf++;
			break;
		case 'N':
			if (ping) {
				fprintf(stderr, "btconsole: ping doesn't take -L, -R or -N\n");
				return -1;
			}
			x->no_console = 1;
			break;
		case 'F':
			x->psm = strtol(optarg, NULL, 0);
			if (ping || !forward_psm_valid(x->psm)) {
				fprintf(stderr, "btconsole: --forward-psm %s: odd, its upper byte even, 0x1001 or above\n", optarg);
				return -1;
			}
			break;
		case 'c':
			v = strtol(optarg, &end, 10);
			if (!ping || end == optarg || *end || v < 1 || v > 100000) {
				fprintf(stderr, ping ? "btconsole: --count %s: a number, 1 or more\n"
					: "btconsole: --count is for btconsole ping\n", optarg);
				return -1;
			}
			x->count = v;
			break;
		case 'A':
			if (!ping) {
				fprintf(stderr, "btconsole: --all is for btconsole ping\n");
				return -1;
			}
			x->all = 1;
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
			fprintf(stderr, "btconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)\n");
			return -1;
		}
		if (!t->want.write)
			t->want.write = t->want.notify;
		if (!t->want.notify)
			t->want.notify = t->want.write;
		if (uuid_parse(t->want.service, u) < 0 || uuid_parse(t->want.write, u) < 0 || uuid_parse(t->want.notify, u) < 0) {
			fprintf(stderr, "btconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)\n");
			return -1;
		}
	}
	if (le_only)
		t->no_rfcomm = 1;
	if (t->no_rfcomm && t->no_ble) {
		fprintf(stderr, "btconsole: --no-rfcomm and --no-ble (or an option for BLE serial adapters) leave nothing\n");
		return -1;
	}
	/* NAME [CHANNEL]: put them last, where the callers look (argv[optind] on) */
	if (npos > 2) {
		fprintf(stderr, "btconsole: too many arguments\n");
		usage(stderr);
		return -1;
	}
	for (k = 0; k < npos; k++)
		argv[argc - npos + k] = pos[k];
	optind = argc - npos;
	if (npos == 2) {
		v = strtol(pos[1], &end, 10);
		if (end == pos[1] || *end || v < 1 || v > 30) {
			fprintf(stderr, "btconsole: channel %s: 1-30\n", pos[1]);
			return -1;
		}
		t->channel_arg = v;
	}
	return 0;
}

/* ---- finding the box ---- */

/*
 * Was this machine given a key for the box (btconsole devices key)? Then nothing else will do: over LE only,
 * the transport the key is for, from the adapter it is for, and with no pairing if the key is missing at either
 * end. -1: it can't be used, and why was said.
 */
static int given_key(struct target *t)
{
	char adapter[18] = "", paired[4][18];
	const char *addr = t->h.classic[0] ? t->h.classic : t->le;
	int i, n, is_static = 0, listed;

	listed = addr[0] && gk_boxes_find(GK_BOXES, addr, t->key, &is_static, adapter);
	if (!listed && t->h.key[0])
		snprintf(t->key, sizeof(t->key), "%s", t->h.key);
	if (!t->key[0])
		return 0;
	if (t->no_ble) {
		fprintf(stderr, "btconsole: %s has a given key (%s), which is for Bluetooth LE: not with --no-ble\n", t->who, t->key);
		return -1;
	}
	if (!listed) {
		fprintf(stderr, "btconsole: %s has a given key (%s), by its line in the hosts file, but it isn't installed on this "
			"machine: sudo btconsole devices key install. (To pair with it instead, take key= out of that line.)\n", t->who, t->key);
		return -1;
	}
	snprintf(t->le, sizeof(t->le), "%.17s", addr);
	t->le_random = is_static;
	if (t->adapter && (adapter_address(t->adapter, t->from[0]) < 0 || strcasecmp(t->from[0], adapter))) {
		fprintf(stderr, "btconsole: the key %s for %s is for this machine's adapter %s, not for %s\n", t->key, t->who,
			adapter, t->adapter);
		return -1;
	}
	/* a missing key would have the kernel ask for a pairing. The daemon's keys are its own to keep, and only
	 * root can read them: then the kernel is asked, and at this level it takes no pairing without a passkey */
	n = no_bluetoothd() ? -1 : dbus_paired_adapters(t->le, paired, 4);
	for (i = 0; i < n && strcasecmp(paired[i], adapter); i++)
		;
	if (n >= 0 && i == n) {
		fprintf(stderr, "btconsole: the key %s for %s isn't in place any more: bluetoothd has forgotten it. To put it back:\n"
			"  sudo btconsole devices key install --restart-bluetoothd\n", t->key, t->who);
		return -1;
	}
	t->no_rfcomm = 1;
	snprintf(t->from[0], sizeof(t->from[0]), "%s", adapter);
	t->nfrom = 1;
	t->le_from = 1;
	str2ba(adapter, &t->le_src);
	gatt_security = BT_SECURITY_HIGH;
	forward_security(BT_SECURITY_HIGH);
	return 0;
}

/* WHO: an address, a name from the hosts file, a paired device's name, or one an LE scan finds. */
static int resolve(struct target *t, const char *who)
{
	char path[PATH_MAX], old[PATH_MAX], address[18], name[128];
	struct ble_dev d = { .from = "" };
	int i, r;

	hosts_files(path, old);
	if (strchr(who, '@') && !is_address(who)) {
		static char user[64];
		const char *at = strrchr(who, '@');

		if (at == who || at - who > 32 || !at[1]) {
			fprintf(stderr, "btconsole: %s: USER@NAME\n", who);
			return -1;
		}
		snprintf(user, sizeof(user), "%.*s", (int)(at - who), who);
		t->user = user;
		who = at + 1;
	}
	host_init(&t->h, who);
	t->who = who;
	if (is_address(who)) {
		for (i = 0; i < 17; i++)
			address[i] = who[i] == '-' ? ':' : toupper((unsigned char)who[i]);
		address[17] = 0;
		snprintf(t->h.le, sizeof(t->h.le), "%s", address);
		t->h.le_random = t->random >= 0 ? t->random : ble_known(address, &d) == 0 ? d.random : -1;
		if (t->h.le_random != 1)
			snprintf(t->h.classic, sizeof(t->h.classic), "%s", address);
	} else if (hosts_lookup(path, old, who, &t->h)) {
		t->by_name = 1;
	} else if ((r = dbus_find_paired(who, address, name, sizeof(name))) == 0) {
		if (client_verbose)
			fprintf(stderr, "[btconsole] %s: %s (%s)\r\n", who, name, address);
		t->by_name = t->found = 1;
		if (ble_known(address, &d) == 0 && d.random == 1) {
			snprintf(t->h.le, sizeof(t->h.le), "%s", address);
			t->h.le_random = 1;
		} else {
			snprintf(t->h.classic, sizeof(t->h.classic), "%s", address);
		}
	} else if (r == -2) {
		return -1;
	} else if (!t->no_ble) {
		if (client_verbose)
			fprintf(stderr, "[btconsole] looking for \"%s\"...\r\n", who);
		r = ble_find(t->adapter, who, SCAN_SECONDS, &d);
		if (r == -2)
			return -1;
		if (r == 0) {
			if (client_verbose)
				fprintf(stderr, "[btconsole] %s: %s (%s)\r\n", who, d.name, d.address);
			snprintf(t->h.le, sizeof(t->h.le), "%s", d.address);
			t->h.le_random = d.random;
			t->by_name = t->found = 1;
		}
	}
	if (!t->h.classic[0] && !t->h.le[0]) {
		fprintf(stderr, "btconsole: don't know \"%s\": not an address, not in ~/.btconsole/hosts, not a paired device%s\n"
			"  (btconsole --list shows what is known, btconsole scan what is in range)\n", who,
			t->no_ble ? "" : ", not seen in a scan");
		return -1;
	}

	/* On Linux the box's LE address is its classic one, public. */
	if (t->h.le[0] && is_address(t->h.le)) {
		snprintf(t->le, sizeof(t->le), "%.17s", t->h.le);
		t->le_random = t->h.le_random == 1;
	} else if (t->h.classic[0]) {
		snprintf(t->le, sizeof(t->le), "%s", t->h.classic);
	}
	if (t->random >= 0)
		t->le_random = t->random;
	t->channel = t->channel_arg > 0 ? t->channel_arg : t->h.channel > 0 ? t->h.channel : DEFAULT_CHANNEL;
	if (t->channel < 1 || t->channel > 30) {
		fprintf(stderr, "btconsole: channel must be 1-30\n");
		return -1;
	}
	if (!t->want.profile && !t->want.service && t->h.profile[0] && ble_profile_named(t->h.profile))
		t->want.profile = t->h.profile;

	if (given_key(t) < 0)
		return -1;
	if (t->key[0])
		return 0;

	/* Where from: -i, else the adapter(s) paired with the box, else what the kernel picks. */
	if (t->adapter) {
		if (adapter_address(t->adapter, t->from[0]) < 0) {
			fprintf(stderr, "btconsole: no adapter %s\n", t->adapter);
			return -1;
		}
		t->nfrom = 1;
	} else if (t->h.classic[0] || t->le[0]) {
		t->nfrom = dbus_paired_adapters(t->h.classic[0] ? t->h.classic : t->le, t->from, 4);
	}
	if (!t->nfrom && d.from[0])	/* the adapter that heard it: another may be out of its reach */
		snprintf(t->from[t->nfrom++], 18, "%s", d.from);
	if (!t->nfrom)
		snprintf(t->from[t->nfrom++], 18, "00:00:00:00:00:00");
	t->le_from = strcmp(t->from[0], "00:00:00:00:00:00") != 0;
	if (t->le_from)
		str2ba(t->from[0], &t->le_src);
	return 0;
}

/* ---- connecting: RFCOMM and LE at once ---- */

struct conn {
	int how;		/* RFCOMM, L2CAP, GATT */
	struct gatt g;		/* the winner: g.stream for RFCOMM and the L2CAP channel */
	long long ms;		/* how long its connect took */
	int from;		/* RFCOMM: index into target.from */
	/* why the attempts failed, where nothing won */
	int rf_tried, rf_err, le_tried, le_err;
	char le_why[240];
};

struct rf {
	int on, fd, src, busy, done, err;
	long long start, retry_at;
};

struct le {
	int on, phase, fd, err, lost, again;
	long long start, deadline;
	struct gatt g;		/* the ATT channel, from phase CHANNEL on */
	char why[240];
};
enum { LE_IDLE, LE_ATT, LE_CHANNEL, LE_SERVICE, LE_FAILED };

static long long t0;

static void __attribute__((format(printf, 2, 3))) trace(const struct target *t, const char *fmt, ...)
{
	va_list ap;

	if (client_verbose < 2)
		return;
	fprintf(stderr, "[btconsole] +%lld ms ", now_ms() - t0);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\r\n");
}

static void rf_start(const struct target *t, struct rf *r)
{
	struct sockaddr_rc addr;
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	bdaddr_t src;

	r->start = now_ms();
	r->fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_RFCOMM);
	if (r->fd < 0)
		goto fail;
	setsockopt(r->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	str2ba(t->from[r->src], &src);
	addr.rc_bdaddr = src;
	if (bacmp(&src, &bt_addr_any) && bind(r->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		goto fail;
	addr.rc_channel = t->channel;
	str2ba(t->h.classic, &addr.rc_bdaddr);
	if (connect(r->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 && errno != EINPROGRESS)
		goto fail;
	trace(t, "rfcomm: connecting to %s channel %d from %s", t->h.classic, t->channel, t->from[r->src]);
	return;
fail:
	r->err = errno;
	if (r->fd >= 0)
		close(r->fd);
	r->fd = -1;
}

/* The RFCOMM connect ended with E (0: it's open). 1 if it won. */
static int rf_done(const struct target *t, struct rf *r, int e)
{
	if (!e)
		return 1;
	if (r->fd >= 0)
		close(r->fd);
	r->fd = -1;
	r->err = e;
	/* EBUSY: the previous connection to this device is still closing; retry for a few seconds */
	if (e == EBUSY && r->busy++ < 5) {
		trace(t, "rfcomm: %s, again in a second", strerror(e));
		r->retry_at = now_ms() + 1000;
		return 0;
	}
	if ((e == EHOSTDOWN || e == ETIMEDOUT) && r->src + 1 < t->nfrom) {
		if (client_verbose)
			fprintf(stderr, "[btconsole] %s: not reachable from %s, trying %s\r\n", t->h.classic,
				t->from[r->src], t->from[r->src + 1]);
		r->src++;
		rf_start(t, r);
		if (r->fd >= 0)
			return 0;
		e = r->err;
	}
	trace(t, "rfcomm: %s", strerror(e));
	r->done = 1;
	return 0;
}

static void le_fail(const struct target *t, struct le *l, int e, const char *why)
{
	if (l->fd >= 0)
		close(l->fd);
	if (l->phase >= LE_CHANNEL && l->g.fd >= 0)
		close(l->g.fd);
	l->fd = l->g.fd = -1;
	l->err = e;
	snprintf(l->why, sizeof(l->why), "%s", why ? why : strerror(e));
	l->phase = LE_FAILED;
	trace(t, "le: %s", l->why);
}

static void le_start(const struct target *t, struct le *l)
{
	l->start = now_ms();
	l->deadline = l->start + GATT_CONNECT_TIMEOUT * 1000;
	l->fd = ble_connect_start(t->le_from ? &t->le_src : NULL, t->le, t->le_random, 0);
	l->phase = LE_ATT;
	if (l->fd < 0) {
		le_fail(t, l, -l->fd, NULL);
		return;
	}
	trace(t, "le: connecting to %s (%s)%s%s", t->le, t->le_random ? "random" : "public",
	      t->le_from ? " from " : "", t->le_from ? t->from[0] : "");
}

/* The link is there but WHY: close it, and connect anew. -1, for le_done(): nothing won yet. */
static int le_again(const struct target *t, struct le *l, const char *why)
{
	trace(t, "le: %s: connecting again", why);
	close(l->g.fd);
	l->g.fd = -1;
	usleep(300000);
	le_start(t, l);
	return -1;
}

/* Subscribe to the service the ATT channel found: 1 if that worked. */
static int le_subscribe(const struct target *t, struct le *l)
{
	struct gatt_want w = t->want;

	w.no_channel = 1;
	l->g.psm = 0;
	if (gatt_setup(&l->g, &w) < 0) {
		le_fail(t, l, EPROTO, l->g.err);
		return 0;
	}
	trace(t, "gatt: subscribed to its %s service", l->g.profile);
	return 1;
}

/*
 * The LE connect in progress is done (E: its error). Returns the transport that won, or -1.
 * PROBE: RFCOMM may still win, so leave the GATT service alone.
 */
static int le_done(const struct target *t, struct le *l, int e, int probe, int modes)
{
	struct gatt_want w = t->want;
	char why[300];
	int fd = l->fd;

	if (e) {
		le_fail(t, l, e, NULL);
		return -1;
	}
	if (l->phase == LE_CHANNEL) {
		close(l->g.fd);
		l->g.fd = fd;
		l->g.stream = 1;
		l->g.qlen = 0;
		l->fd = -1;
		return L2CAP;
	}
	/* the ATT channel: find the service, and the L2CAP channel it names */
	l->fd = -1;
	memset(&l->g, 0, sizeof(l->g));
	l->g.fd = fd;
	l->g.pace_ms = t->pace_ms;
	l->phase = LE_CHANNEL;
	trace(t, "le: connected, reading its services");
	/*
	 * An ATT channel opens on a link nobody has asked to encrypt. A box asks itself, and so the
	 * link gets encrypted on the way; a device in a box's place wouldn't ask. So for a box this
	 * client knows (box=btconsole), and with --encrypt, it is asked for here, and not having it
	 * is the end of this way in: no session in the clear where an encrypted one was meant.
	 */
	/* a box may only now be making this client's key (given.c): once it has answered something, it has */
	if (t->key[0] && gatt_hello(&l->g) < 0) {
		if (l->lost++ < 2)
			return le_again(t, l, l->g.err);
		le_fail(t, l, EPROTO, l->g.err);
		return -1;
	}
	if (t->key[0] && gatt_encrypt(&l->g) < 0) {
		int e = errno;

		if (!l->again++)
			return le_again(t, l, strerror(e));
		snprintf(why, sizeof(why), "the box doesn't have the key %s that this machine was given for it, or it isn't "
			 "the box: not connected, and not paired either", t->key);
		le_fail(t, l, EPROTO, why);
		return -1;
	}
	if (!t->key[0] && (t->encrypt || t->h.box) && gatt_encrypt(&l->g) < 0) {
		char e[280];

		snprintf(e, sizeof(e), "the link can't be encrypted (%s)%s", strerror(errno),
			 t->encrypt ? "" : ": is this still paired with the box? (a serial adapter, not a btconsole box: "
					   "take box=btconsole out of its line in the hosts file)");
		le_fail(t, l, EPROTO, e);
		return -1;
	}
	if (!(modes & ONLY(L2CAP)))
		w.no_channel = 1;
	w.probe = probe || !(modes & ONLY(GATT));
	if (gatt_setup(&l->g, &w) < 0) {
		le_fail(t, l, EPROTO, l->g.err);
		return -1;
	}
	if (l->g.psm) {
		l->fd = ble_connect_start(t->le_from ? &t->le_src : NULL, t->le, t->le_random, l->g.psm);
		if (l->fd >= 0) {
			trace(t, "l2cap: opening its channel (PSM 0x%02x)", l->g.psm);
			l->deadline = now_ms() + GATT_CONNECT_TIMEOUT * 1000;
			return -1;
		}
		snprintf(l->why, sizeof(l->why), "its L2CAP channel (PSM 0x%02x) doesn't open: %s", l->g.psm,
			 strerror(-l->fd));
		l->fd = -1;
		if (!w.probe) {
			/* the service after all, and so subscribed to: gatt_setup() stopped at the PSM */
			w.no_channel = 1;
			l->g.psm = 0;
			if (gatt_setup(&l->g, &w) < 0) {
				le_fail(t, l, EPROTO, l->g.err);
				return -1;
			}
		}
	}
	if (w.probe) {
		l->phase = LE_SERVICE;	/* there, if nothing else answers */
		if (!(modes & ONLY(GATT))) {
			snprintf(why, sizeof(why), "%s", l->why[0] ? l->why : "no L2CAP channel");
			le_fail(t, l, EPROTO, why);
		}
		return -1;
	}
	return GATT;
}

static int pending(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLOUT };

	return poll(&p, 1, 0) == 0;
}

/*
 * Connect to the box over the transports in MODES that it has: RFCOMM and the L2CAP channel
 * race, the expected winner first and the other after a head start; the GATT service only once
 * both failed. The loser is closed before anything is sent. 0 and *c, or -1 (c says why).
 */
static int race(const struct target *t, struct conn *c, int modes)
{
	struct rf r;
	struct le l;
	int first, won = -1, alive_rf;
	long long second_at, now, head;

	cipher_watch_all();	/* before there is a link: its cipher is said once (link.h) */
	memset(c, 0, sizeof(*c));
	memset(&r, 0, sizeof(r));
	memset(&l, 0, sizeof(l));
	r.fd = l.fd = l.g.fd = -1;
	r.on = (modes & ONLY(RFCOMM)) && !t->no_rfcomm && t->h.classic[0];
	l.on = (modes & (ONLY(L2CAP) | ONLY(GATT))) && !t->no_ble && t->le[0];
	t0 = now_ms();
	if (!r.on && !l.on)
		return -1;

	/*
	 * The L2CAP channel first, the quicker one, where it has won before or, with no history, where
	 * the box is known over LE; RFCOMM first only where it alone has won. Not the last winner:
	 * the one started first nearly always wins, so that would keep whichever happened to.
	 */
	if (r.on && l.on)
		first = t->h.l2cap_ms > 0 || (!t->h.last[0] && t->h.le[0]) ? L2CAP : RFCOMM;
	else
		first = r.on ? RFCOMM : L2CAP;
	/*
	 * The head start: half as long again as the first's smoothed time to connect, between
	 * HEAD_MIN_MS and HEAD_MAX_MS. It only keeps the second off the radio while a quick first
	 * finishes; a slow first is no reason to wait longer for the other.
	 */
	head = first == RFCOMM ? t->h.rfcomm_ms : t->h.l2cap_ms;
	head = head > 0 ? head * 3 / 2 : HEAD_START_MS;
	head = head < HEAD_MIN_MS ? HEAD_MIN_MS : head > HEAD_MAX_MS ? HEAD_MAX_MS : head;
	second_at = t0 + head;
	if (r.on && l.on)
		trace(t, "%s first, the other after %lld ms", first == RFCOMM ? "rfcomm" : "le", second_at - t0);
	if (first == RFCOMM)
		rf_start(t, &r);
	else
		le_start(t, &l);

	for (;;) {
		struct pollfd p[2];
		int n = 0, timeout = -1, rf_at = -1, le_at = -1;

		now = now_ms();
		if (r.fd < 0 && !r.done && r.on && r.start && !r.retry_at)
			rf_done(t, &r, r.err);	/* couldn't even start */
		if (r.on && !r.start && (now >= second_at || l.phase == LE_FAILED || l.phase == LE_SERVICE))
			rf_start(t, &r);
		if (l.on && l.phase == LE_IDLE && (now >= second_at || r.done))
			le_start(t, &l);
		if (r.retry_at && now >= r.retry_at) {
			r.retry_at = 0;
			rf_start(t, &r);
		}
		if ((l.phase == LE_ATT || l.phase == LE_CHANNEL) && l.fd >= 0 && now >= l.deadline)
			le_fail(t, &l, ETIMEDOUT, NULL);
		alive_rf = r.on && !r.done;
		if (l.phase == LE_SERVICE && !alive_rf) {
			if (le_subscribe(t, &l))
				won = GATT;
		}
		if (won >= 0)
			break;
		if (!alive_rf && (!l.on || l.phase == LE_FAILED))
			break;

		if (r.fd >= 0) {
			p[n] = (struct pollfd){ .fd = r.fd, .events = POLLOUT };
			rf_at = n++;
		}
		if (l.fd >= 0) {
			p[n] = (struct pollfd){ .fd = l.fd, .events = POLLOUT };
			le_at = n++;
		}
#define SOONER(when) do { long long w_ = (when) - now; if (w_ < 0) w_ = 0; \
		if (timeout < 0 || w_ < timeout) timeout = w_; } while (0)
		if ((r.on && !r.start) || (l.on && l.phase == LE_IDLE))
			SOONER(second_at);
		if (r.retry_at)
			SOONER(r.retry_at);
		if (l.fd >= 0)
			SOONER(l.deadline);
#undef SOONER
		if (!n && timeout < 0)
			break;	/* never: nothing to wait for */
		if (poll(p, n, timeout) < 0 && errno != EINTR)
			break;
		if (rf_at >= 0 && p[rf_at].revents && !pending(r.fd) && rf_done(t, &r, -ble_connect_finish(r.fd))) {
			won = RFCOMM;
			break;
		}
		if (le_at >= 0 && p[le_at].revents && !pending(l.fd)) {
			won = le_done(t, &l, -ble_connect_finish(l.fd), r.on && !r.done, modes);
			if (won >= 0)
				break;
		}
	}

	/* close the loser completely before the session starts */
	if (won != RFCOMM && r.fd >= 0)
		close(r.fd);
	if (won == RFCOMM && l.phase != LE_IDLE && l.phase != LE_FAILED) {
		if (l.fd >= 0)
			close(l.fd);
		if (l.phase >= LE_CHANNEL && l.g.fd >= 0)
			close(l.g.fd);
		trace(t, "le: closed, rfcomm won");
	}
	if (won != RFCOMM && r.start && !r.done)
		trace(t, "rfcomm: closed, %s won", transport[won]);
	now = now_ms();
	c->how = won;
	c->from = r.src;
	c->rf_tried = r.start != 0;
	c->rf_err = r.err;
	c->le_tried = l.phase != LE_IDLE;
	c->le_err = l.err;
	snprintf(c->le_why, sizeof(c->le_why), "%s", l.why);
	if (won == RFCOMM) {
		c->g.fd = r.fd;
		c->g.stream = 1;
		c->ms = now - r.start;
	} else if (won >= 0) {
		c->g = l.g;
		c->ms = now - l.start;
	}
	if (won >= 0)
		trace(t, "%s won after %lld ms", transport[won], c->ms);
	return won >= 0 ? 0 : -1;
}

/* What the hosts file should know after a connection over C. */
static void remember(struct target *t, const struct conn *c)
{
	char path[PATH_MAX], old[PATH_MAX];
	struct host *h = &t->h;
	long *ms = c->how == RFCOMM ? &h->rfcomm_ms : c->how == L2CAP ? &h->l2cap_ms : NULL;

	if (!t->by_name)
		return;
	if (c->how != RFCOMM && !h->le[0]) {
		snprintf(h->le, sizeof(h->le), "%s", t->le);
		h->le_random = t->le_random;
	}
	/*
	 * A btconsole box found over LE, at a public address: that is its classic address too, so the
	 * next connection races RFCOMM as well. Its L2CAP channel or its service say it is one; a
	 * serial adapter has neither.
	 */
	if (!h->classic[0] && !t->le_random && is_address(t->le) &&
	    (c->how == L2CAP || (c->how == GATT && !strcmp(c->g.profile, BLE_SERVE_PROFILE))))
		snprintf(h->classic, sizeof(h->classic), "%.17s", t->le);
	if (c->how == L2CAP)
		h->box = 1;	/* only btconsole serve has the channel */
	if (c->how == GATT && !h->profile[0] && strcmp(c->g.profile, BLE_SERVE_PROFILE) &&
	    ble_profile_named(c->g.profile))
		snprintf(h->profile, sizeof(h->profile), "%s", c->g.profile);
	snprintf(h->key, sizeof(h->key), "%s", t->key);
	snprintf(h->last, sizeof(h->last), "%s", transport[c->how]);
	if (ms)
		*ms = *ms > 0 ? (3 * *ms + c->ms) / 4 : c->ms;
	hosts_files(path, old);
	if (hosts_save(path, h) < 0)
		fprintf(stderr, "btconsole: %s: %s\r\n", path, strerror(errno));
	else if (t->found && client_verbose)
		fprintf(stderr, "[btconsole] saved as \"%s\" in %s\r\n", h->name, path);
	t->found = 0;
}

/* Why nothing answered, as the connect command says it. */
static void explain(const struct target *t, const struct conn *c)
{
	int e = c->rf_err;

	if (c->rf_tried) {
		fprintf(stderr, "btconsole: rfcomm to %s channel %d: %s\n", t->h.classic, t->channel, strerror(e));
		if (e == EHOSTDOWN)
			fprintf(stderr, "  (out of range, or the device isn't connectable)\n");
		else if (e == ECONNREFUSED)
			fprintf(stderr, "  (nothing listens on that channel)\n");
		else if (e == EACCES || e == ECONNRESET)
			fprintf(stderr, "  (pair the devices first)\n");
		else if (e == EADDRNOTAVAIL)
			fprintf(stderr, "  (adapter %s is down)\n", t->from[c->from]);
	}
	if (!c->le_tried)
		return;
	e = c->le_err;
	fprintf(stderr, "btconsole: le to %s (%s address): %s\n", t->le, t->le_random ? "random" : "public", c->le_why);
	if (t->key[0] && (e == EHOSTDOWN || e == ETIMEDOUT || e == EHOSTUNREACH))	/* its address is known for certain */
		fprintf(stderr, "  (out of range, switched off, or connected to someone else)\n");
	else if (e == EHOSTDOWN || e == ETIMEDOUT || e == ECONNREFUSED || e == EHOSTUNREACH)
		fprintf(stderr, "  (out of range, switched off, connected to someone else, or its address is a %s one: %s)\n",
			t->le_random ? "public" : "random", t->le_random ? "leave out -r" : "try -r");
	else if (e == EBUSY)
		fprintf(stderr, "  (this machine's Bluetooth service already holds a connection to it: bluetoothctl disconnect %s)\n",
			t->le);
	else if (e == EAFNOSUPPORT || e == EPROTONOSUPPORT)
		fprintf(stderr, "  (no Bluetooth support in this kernel)\n");
	else if (e == ENETDOWN || e == ENODEV || e == EADDRNOTAVAIL)
		fprintf(stderr, "  (no Bluetooth adapter that is switched on)\n");
}

static int candidates(const struct target *t)
{
	if (t->no_ble && !t->h.classic[0]) {
		fprintf(stderr, "btconsole: %s: no classic address known, and --no-ble\n", t->who);
		return -1;
	}
	if (t->no_rfcomm && !t->le[0]) {
		fprintf(stderr, "btconsole: %s: no LE address known, and --no-rfcomm\n", t->who);
		return -1;
	}
	return 0;
}

/* ---- logging in with a key (clientauth.h) ---- */

/* The user to log in as; *EXPLICIT: named (-l, USER@, the hosts file's user=), not just the local name. */
static const char *login_user(const struct target *t, int *explicit)
{
	*explicit = 1;
	if (t->user)
		return t->user;
	if (t->h.user[0])
		return t->h.user;
	*explicit = 0;
	return NULL;
}

/* -I, or the hosts file's identity= for the user (~/ for the home directory). */
static const char *login_identity(const struct target *t)
{
	static char path[PATH_MAX];
	const char *ids[HOST_IDENTITIES], *id;
	int explicit, i;

	if (t->identity)
		return t->identity;
	for (i = 0; i < t->h.nidentity; i++)
		ids[i] = t->h.identity[i];
	id = ca_identity(ids, t->h.nidentity, login_user(t, &explicit));
	if (id && !strncmp(id, "~/", 2)) {
		home_dir(path, sizeof(path), id + 2);
		return path;
	}
	return id;
}

/* The forwards log in too (forward.h). */
static void forwards_login(const struct target *t)
{
	int explicit;
	const char *user = login_user(t, &explicit);

	forward_login(user, explicit, login_identity(t), t->h.classic, t->le);
}

/*
 * The console's first bytes: the key login's first message (clientauth.h), for a box that is
 * btconsole serve: over its L2CAP channel, one that sent a link report before (the hosts file's
 * box=), or when a user was named. Not for anything else on RFCOMM or GATT: a serial adapter
 * would put it on its serial line.
 */
static void console_login(struct target *t, struct conn *c, int forwards)
{
	static struct client_auth ca;
	char msg[1100], osc[1200];
	int explicit, n;
	const char *user = login_user(t, &explicit);

	if (c->how != L2CAP && !t->h.box && !explicit)
		return;
	if (c->how == GATT && strcmp(c->g.profile, BLE_SERVE_PROFILE))
		return;		/* a serial adapter's profile */
	/*
	 * Through the service the kernel wasn't asked for an encrypted link when it connected, as it
	 * was for the two streams: no user name, key or signature over one that isn't, where whoever
	 * answers at the box's address could pass them on to the box.
	 */
	if (c->how == GATT && !gatt_encrypted(&c->g) && gatt_encrypt(&c->g) < 0) {
		fprintf(stderr, "[btconsole] no key login: the link isn't encrypted (%s)\r\n", strerror(errno));
		return;
	}
	ca_init(&ca, user, explicit, t->h.classic, t->le, "console", login_identity(t));
	ca_first(&ca, msg, sizeof(msg));
	n = snprintf(osc, sizeof(osc), AUTH_OSC "%s%s\a", msg, forwards ? " forward=1" : "");
	if (n > 0 && (size_t)n < sizeof(osc)) {
		gatt_send(&c->g, osc, (size_t)n);
		console_auth = &ca;
	}
}

static void describe(const struct target *t, const struct conn *c, char *out, size_t len)
{
	if (c->how == RFCOMM)
		snprintf(out, len, "%s channel %d, rfcomm", t->h.classic, t->channel);
	else if (c->how == L2CAP)
		snprintf(out, len, "%s, its L2CAP channel", t->le);
	else
		snprintf(out, len, "%s, its %s service, %u bytes a packet", t->le, c->g.profile, (unsigned)c->g.chunk);
}

/*
 * The forwards' control channel, over LE or classic. Classic goes from adapter t->from[FROM], the
 * one the console's RFCOMM connected from (the race can fall back to another); LE from the first.
 */
static int forwards_connect(struct target *t, struct extra *x, int le, int from, int console)
{
	const char *src = t->le_from ? t->from[0] : NULL;

	if (!le && strcmp(t->from[from], "00:00:00:00:00:00"))
		src = t->from[from];
	if (le)
		return forward_connect(t->le, t->le_random ? 2 : 1, t->who, src, DEFAULT_FORWARD_LE_PSM, console);
	if (!t->h.classic[0]) {
		fprintf(stderr, "btconsole: %s: no classic address known; forwarding needs one%s\r\n", t->who,
			console && !x->nrf ? ": the console goes on without it" : "");
		if (x->nrf)	/* -R can't be had: btconsole fails, console or not */
			exit(1);
		return 2;
	}
	return forward_connect(t->h.classic, 0, t->who, src, x->psm, console);
}

static int client(struct target *t, struct extra *x)
{
	struct console_io io;
	struct conn c;
	char desc[200];
	int r, fwd = 0;

	if (candidates(t) < 0)
		return 2;
	if (x->nf && (r = forward_listen(x->f, x->nf)))	/* the ports first: a taken one stops it here */
		return r;
	forward_reverse(x->rf, x->nrf);
	if (race(t, &c, ANY) < 0) {
		explain(t, &c);
		return 1;
	}
	remember(t, &c);
	if (c.how == RFCOMM && (t->nfrom > 1 || t->adapter) && client_verbose)
		fprintf(stderr, "[btconsole] from adapter %s\r\n", t->from[c.from]);
	describe(t, &c, desc, sizeof(desc));
	if (client_verbose)
		fprintf(stderr, "[btconsole] connected to %s; ~. to quit\r\n", desc);
	if (x->nf || x->nrf) {
		forwards_login(t);
		fwd = forwards_connect(t, x, c.how != RFCOMM, c.how == RFCOMM ? c.from : 0, 1) == 0;	/* over the console's link */
	}

	link_local(c.g.fd, &console_link);
	if (c.how != RFCOMM && console_link.le < 0)
		console_link.le = 1;
	/* first the login, then the kernel log's marker, then the wake-up CR: the box takes them in that order */
	console_login(t, &c, fwd);
	if (t->dmesg)
		gatt_send(&c.g, KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	if (console_auth)
		gatt_send(&c.g, AUTH_KILL, 1);	/* sshkey.h: for a box before 0.7 */
	if (!t->no_cr)
		gatt_send(&c.g, "\r", 1);
	/* the forwards log in before the console takes the terminal: a password is asked here */
	io = gatt_console(&c.g);
	if (fwd && forward_login_wait(FORWARD_LOGIN_WAIT_MS, &io) == 0) {
		forward_announce(0);
		console_via(&io, forward_token());	/* their login is this console's too */
	}
	r = console_loop(&io, c.how == RFCOMM ?
			 "before any output: is this device paired with the server? Its log says why" : NULL);
	close(c.g.fd);
	if (console_saw_box && !t->h.box && t->by_name) {
		char path[PATH_MAX], old[PATH_MAX];

		t->h.box = 1;	/* btconsole serve: the next connection logs in with a key */
		hosts_files(path, old);
		if (hosts_save(path, &t->h) < 0 && client_verbose)
			fprintf(stderr, "btconsole: %s: %s\n", path, strerror(errno));
	}
	return r;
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

/* Nothing answered: say why, on stdout. */
static void ping_failed(const struct target *t, const struct conn *c)
{
	int e = c->rf_err, records = -1;
	bdaddr_t src, dst;
	long long t1 = now_ms();

	if (c->le_tried)
		printf("no answer from %s (%s) over LE: %s\n", t->who, t->le, c->le_why);
	if (!c->rf_tried)
		return;
	str2ba(t->from[c->from], &src);
	str2ba(t->h.classic, &dst);
	if (sdp_ping(&src, &dst, &records) == 0) {
		printf("%s (%s): the box answers (SDP in %lld ms", t->who, t->h.classic, now_ms() - t1);
		if (records >= 0)
			printf(", %d Serial Port record%s", records, records == 1 ? "" : "s");
		printf("), but channel %d doesn't: %s", t->channel, strerror(e));
		if (e == ECONNREFUSED)
			printf(" (btconsole isn't running, or listens on another channel)");
		else if (e == EACCES || e == ECONNRESET)
			printf(" (not paired with this machine?)");
		printf("\n");
	} else {
		printf("no answer from %s (%s) over rfcomm: %s", t->who, t->h.classic, strerror(e));
		if (e == EHOSTDOWN || e == ETIMEDOUT)
			printf(" (out of range, switched off, or not connectable)");
		printf("\n");
	}
}

/* One round over MODES. 1: pong, 0: no pong. */
static int ping_once(struct target *t, int modes, long long *connect_ms)
{
	char line[512], desc[512], *pong;
	size_t len = 0;
	struct conn c;
	long long t1, end;

	if (race(t, &c, modes) < 0) {
		ping_failed(t, &c);
		return 0;
	}
	if (modes == ANY)
		remember(t, &c);
	t1 = now_ms();
	describe(t, &c, desc, sizeof(desc));
	printf("connected to %s (%s) in %lld ms\n", t->who, desc, c.ms);
	gatt_send(&c.g, PING_MARKER, sizeof(PING_MARKER) - 1);
	end = t1 + PING_REPLY_MS;
	line[0] = 0;
	while (len < sizeof(line) - 1) {
		struct pollfd p = { .fd = c.g.fd, .events = POLLIN };
		long long left = end - now_ms();
		ssize_t n;
		char *why;

		if (!c.g.qlen && (left <= 0 || poll(&p, 1, left) <= 0))
			break;
		n = gatt_recv(&c.g, line + len, sizeof(line) - 1 - len);
		if (n < 0) {	/* closed: the box said why, or didn't */
			close(c.g.fd);
			if ((why = strstr(line, "btconsole: refused: "))) {
				why[strcspn(why, "\r\n")] = 0;
				text_clean(why);	/* from whatever answered, paired or not */
				printf("  %s\n", why);
			} else {
				printf("  the box closed the connection without a pong\n");
			}
			return 0;
		}
		len += n;
		line[len] = 0;
		if ((pong = strstr(line, "btconsole-pong")) && strchr(pong, '\n')) {
			struct link_info li = LINK_UNKNOWN;

			link_local(c.g.fd, &li);
			if (c.how != RFCOMM && li.le < 0)
				li.le = 1;
			close(c.g.fd);
			describe_pong(pong, desc, sizeof(desc));
			printf("  pong in %lld ms: %s\n", now_ms() - t1, desc);
			link_ping_line(pong, &li);
			*connect_ms = c.ms;
			return 1;
		}
		if (strstr(line, "too many sessions")) {
			close(c.g.fd);
			printf("  btconsole answers, but all its sessions are in use\n");
			return 0;
		}
	}
	close(c.g.fd);
	printf("  no pong within %d s: an older btconsole, another service on that channel, or a serial adapter\n",
	       PING_REPLY_MS / 1000);
	return 0;
}

static int ping_main(int argc, char **argv)
{
	struct target t;
	struct extra x;
	long long ms, min = -1, max = 0, sum = 0;
	int modes[3], nmodes = 0, rounds = 0, pongs = 0, i, k, r;

	r = parse_client(argc, argv, 1, &t, &x);
	if (r)
		return r < 0 ? 2 : 0;
	if (optind >= argc || optind + 2 < argc) {
		fprintf(stderr, "usage: btconsole ping [--all] [-c COUNT] [options] NAME|ADDRESS [channel]\n"
			"  connects, asks the console for a pong without starting a login, and says how long\n"
			"  it took and how the link is protected. Without an answer over RFCOMM, an SDP query\n"
			"  says whether the box itself is there. Exit status 0 if any pong came back.\n"
			"  -c, --count N   N rounds, a second apart\n"
			"  --all           over each transport the box has in turn: rfcomm, l2cap, gatt\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (resolve(&t, argv[optind]) < 0 || candidates(&t) < 0)
		return 2;
	if (!x.all) {
		modes[nmodes++] = ANY;
	} else {
		if (t.h.classic[0] && !t.no_rfcomm)
			modes[nmodes++] = ONLY(RFCOMM);
		if (t.le[0] && !t.no_ble) {
			if (!t.want.no_channel)
				modes[nmodes++] = ONLY(L2CAP);
			modes[nmodes++] = ONLY(GATT);
		}
	}
	for (i = 0; i < x.count; i++) {
		for (k = 0; k < nmodes; k++) {
			if (rounds++)
				sleep(1);
			if (ping_once(&t, modes[k], &ms)) {
				pongs++;
				sum += ms;
				if (min < 0 || ms < min)
					min = ms;
				if (ms > max)
					max = ms;
			}
		}
	}
	if (rounds > 1) {
		printf("%d pings, %d pongs", rounds, pongs);
		if (pongs)
			printf(", connect min/avg/max %lld/%lld/%lld ms", min, sum / pongs, max);
		printf("\n");
	}
	return pongs ? 0 : 1;
}

/* ---- btconsole scan ---- */

static int scan_main(int argc, char **argv)
{
	static struct ble_dev devs[128];
	char addrs[64][18], names[64][128];
	const char *adapter = NULL;
	int seconds = SCAN_SECONDS, all = 0, c, n, np = 0, i, j, shown = 0, failed;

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
				"usage: btconsole scan [-a] [-t SECONDS] [-i ADAPTER]\n"
				"  lists the devices paired with this machine, and the LE devices in range that\n"
				"  advertise a serial service it knows (btconsole serve's among them).\n"
				"  -a, --all              every LE device (many adapters don't advertise their service)\n"
				"  -t, --time SECONDS     how long to scan (default %d)\n"
				"  -i, --adapter ADAPTER  with this adapter (hciN or its address)\n", SCAN_SECONDS);
			return c == 'h' ? 0 : 2;
		}
	}
	if (seconds < 1 || seconds > 120) {
		fprintf(stderr, "btconsole: scan --time: seconds, 1-120\n");
		return 2;
	}
	fprintf(stderr, "scanning for %d s...\n", seconds);
	n = ble_scan(adapter, seconds, all, devs, 128);
	failed = n < 0;		/* and has said why */
	if (failed)
		n = 0;
	if (bonded_devices)
		np = bonded_devices(addrs, names, 64);
	if (failed && !np)
		return 1;
	printf("%-28s %-17s  %-13s %5s  %s\n", "name", "address", "transports", "rssi", "profile");
	/* paired devices, with what the scan saw of them, then the rest of what it saw */
	for (i = 0; i < np; i++) {
		struct ble_dev *d = NULL, known;
		int random = ble_known(addrs[i], &known) == 0 && known.random == 1;
		char rssi[8] = "-";

		for (j = 0; j < i && strcasecmp(addrs[j], addrs[i]); j++)
			;
		if (j < i)
			continue;	/* paired with two adapters */
		for (j = 0; j < n && strcasecmp(devs[j].address, addrs[i]); j++)
			;
		if (j < n) {
			d = &devs[j];
			snprintf(rssi, sizeof(rssi), "%d", d->rssi);
			random |= d->random == 1;
		}
		printf("%-28s %s  %-13s %5s  %s\n", names[i], addrs[i], random ? "le" : d ? "classic, le" : "classic",
		       rssi, d && d->profile ? d->profile->name : "-");
		shown++;
	}
	for (i = 0; i < n; i++) {
		for (j = 0; j < np && strcasecmp(devs[i].address, addrs[j]); j++)
			;
		if (j < np)
			continue;
		printf("%-28s %s  %-13s %5d  %s\n", devs[i].name[0] ? devs[i].name : "-", devs[i].address,
		       devs[i].random == 1 ? "le (random)" : "le", devs[i].rssi, devs[i].profile ? devs[i].profile->name : "-");
		shown++;
	}
	if (!shown) {	/* the scan ran, and heard nothing */
		printf("nothing paired, and nothing found%s\n",
		       all ? "" : " that advertises a serial service (btconsole scan -a shows every LE device)");
		return 1;
	}
	return 0;
}

/* btconsole -N -L ... NAME: over LE where its L2CAP channel won last time, or with --no-rfcomm, or with no
 * classic address; else classic */
static int forwards(struct target *t, const char *who, struct extra *x)
{
	int r, le;

	if (resolve(t, who) < 0)
		return 2;
	le = !t->no_ble && t->le[0] && (t->no_rfcomm || !strcmp(t->h.last, "l2cap") || !t->h.classic[0]);
	/* and if that doesn't work, the other: whichever works will do */
	if (le && !t->no_rfcomm && t->h.classic[0])
		forward_fallback(t->h.classic, 0, strcmp(t->from[0], "00:00:00:00:00:00") ? t->from[0] : NULL, x->psm);
	else if (!le && !t->no_ble && t->le[0])
		forward_fallback(t->le, t->le_random ? 2 : 1, t->le_from ? t->from[0] : NULL, DEFAULT_FORWARD_LE_PSM);
	forward_reverse(x->rf, x->nrf);
	forwards_login(t);
	if ((r = forward_listen(x->f, x->nf)) || (r = forwards_connect(t, x, le, 0, 0)))
		return r;
	return forward_run();
}

/* btconsole -v ping box: ping and scan after options too. They move to argv[1]; their options stay. */
static void subcommand_first(int argc, char **argv)
{
	static const char *const takes_value[] = {
		"-i", "--adapter", "-L", "--forward", "-R", "--reverse", "--forward-psm", "-p", "--profile",
		"-l", "--login", "-I", "--identity",
		"--service", "--write", "--notify", "-b", "--baud", "--pace", "-c", "--count", "-t", "--time",
	};
	char *sub;
	int j = 1, k;
	size_t i;

	while (j < argc && argv[j][0] == '-' && strcmp(argv[j], "--")) {
		for (i = 0; i < sizeof(takes_value) / sizeof(takes_value[0]); i++)
			if (!strcmp(argv[j], takes_value[i]))
				break;
		j += i < sizeof(takes_value) / sizeof(takes_value[0]) ? 2 : 1;
	}
	if (j <= 1 || j >= argc || (strcmp(argv[j], "ping") && strcmp(argv[j], "scan")))
		return;
	sub = argv[j];
	for (k = j; k > 1; k--)
		argv[k] = argv[k - 1];
	argv[1] = sub;
}

int main(int argc, char **argv)
{
	struct target t;
	struct extra x;
	size_t i;
	int r;

	if (argc > 2 && argv[1][0] == '-')
		subcommand_first(argc, argv);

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
	if (!strcmp(argv[1], "--list") || (!strcmp(argv[1], "-l") && argc == 2))
		return list_hosts();	/* "-l" alone, as before; "-l USER" is the login */
	if (!strcmp(argv[1], "--profiles")) {
		for (i = 0; i < ble_n_profiles; i++)
			printf("%-11s %s\n            service %s\n", ble_profiles[i].name, ble_profiles[i].what,
			       ble_profiles[i].service);
		return 0;
	}
	if (!strcmp(argv[1], "ping"))
		return ping_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "scan"))
		return scan_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "passkey"))
		return passkey_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "on-demand"))
		return ondemand_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "pairing") || !strcmp(argv[1], "devices"))
		return (argv[1][0] == 'p' ? pairing_main : devices_main)(argc - 1, argv + 1);

	r = parse_client(argc, argv, 0, &t, &x);
	if (r)
		return r < 0 ? (usage(stderr), 2) : 0;
	if (x.no_console) {
		if ((!x.nf && !x.nrf) || optind + 1 != argc || t.dmesg) {
			if (!x.nf && !x.nrf)
				fprintf(stderr, "btconsole: -N is for forwards only: it needs -L or -R\n");
			usage(stderr);
			return 2;
		}
		return forwards(&t, argv[optind], &x);
	}
	if (optind >= argc || optind + 2 < argc) {
		usage(stderr);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	if (resolve(&t, argv[optind]) < 0)
		return 2;
	return client(&t, &x);
}
