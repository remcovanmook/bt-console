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
#include "console.h"
#include "enrol.h"
#include "kmsg.h"
#include "link.h"
#include "session.h"
#include "util.h"
#include "devices.h"

#define DEFAULT_CHANNEL 22
#define DEFAULT_MAX_SESSIONS 4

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
#define MGMT_OP_READ_INFO	0x0004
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
 * Ask the adapter for its settings first; the answer (mgmt_event) turns connectable on only if
 * it's off. A change of the connectable setting makes the kernel redo the adapter's LE
 * advertising, so it isn't sent for nothing.
 */
static void mgmt_check(int fd, uint16_t index)
{
	struct mgmt_hdr hdr = { htole16(MGMT_OP_READ_INFO), htole16(index), 0 };

	if (write(fd, &hdr, sizeof(hdr)) < 0)
		logmsg("hci%u: read info: %s", index, strerror(errno));
}

/*
 * The kernel answers "busy" while another request to change connectable or discoverable is
 * pending for the adapter, e.g. bluetoothd's own after a power-on or a replug. When that one
 * changes the settings, MGMT_EV_NEW_SETTINGS says so and is acted on at once; for when it
 * doesn't, the adapter is asked again after a wait that doubles, from 2 s up to 30 s.
 */
#define MGMT_STATUS_BUSY	0x0a
#define RETRY_FIRST_MS		2000
#define RETRY_MAX_MS		30000
#define RETRY_SLOTS		8

static struct retry {
	int used;
	uint16_t index;
	int wait_ms;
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
	/* not giving up: an adapter that isn't connectable is a console nobody can reach */
	if (!r->used) {
		r->used = 1;
		r->index = index;
		r->wait_ms = RETRY_FIRST_MS;
		logmsg("hci%u: adapter busy: waiting for it", index);
	} else if ((r->wait_ms *= 2) > RETRY_MAX_MS) {
		r->wait_ms = RETRY_MAX_MS;
	}
	r->at = now_ms() + r->wait_ms;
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
			mgmt_check(fd, retries[i].index);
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
				mgmt_check(fd, idx);
			break;
		case MGMT_EV_NEW_SETTINGS:
			if (plen < 4 || !adapter_selected(sel, idx))
				break;
			settings = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
			if ((settings & MGMT_SETTING_POWERED) && !(settings & MGMT_SETTING_CONNECTABLE)) {
				logmsg("hci%u: no longer connectable, turning it back on", idx);
				mgmt_set_connectable(fd, idx);
			} else if (settings & MGMT_SETTING_CONNECTABLE) {
				retry_done(idx);	/* someone else's change made it so */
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
						mgmt_check(fd, ix);
						found++;
					}
				}
				if (!found && sel->name)
					logmsg("no adapter %s yet: waiting for it", sel->name);
				else if (!found)
					logmsg("no adapter yet: waiting for one");
				break;
			}
			if (op == MGMT_OP_READ_INFO) {
				/* address 6, version 1, manufacturer 2, supported settings 4, current 4 */
				if (p[2] == MGMT_STATUS_BUSY) {
					retry_later(idx);
					break;
				}
				if (p[2] || plen < 3 + 17)
					break;
				settings = p[16] | p[17] << 8 | p[18] << 16 | (uint32_t)p[19] << 24;
				if (!(settings & MGMT_SETTING_POWERED)) {
					retry_done(idx);	/* NEW_SETTINGS comes when it's powered */
				} else if (settings & MGMT_SETTING_CONNECTABLE) {
					retry_done(idx);
					logmsg("hci%u: connectable", idx);
				} else {
					mgmt_set_connectable(fd, idx);
				}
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
 * Register the record with bluetoothd over its local SDP socket (bluetoothd --compat), or with
 * minigatt. It stays published as long as the returned socket is open. -1 on failure, said once:
 * serve tries again every SDP_RETRY_MS, quietly, until it works (sdp_quiet).
 */
#define SDP_RETRY_MS	2000
static int sdp_quiet;

static int sdp_publish(uint8_t channel)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX, .sun_path = SDP_UNIX_PATH };
	uint8_t req[5 + 1 + sizeof(sdp_record)], rsp[64];
	size_t got = 0;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		if (!sdp_quiet++)
			logmsg("no local SDP server yet (bluetoothd with --compat, or minigatt): %s; "
			       "publishing the Serial Port record when there is one", strerror(errno));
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
		if (!sdp_quiet++)
			logmsg("SDP: registering the Serial Port record failed (%s)",
			       rsp[0] == SDP_ERROR_RSP ? "bluetoothd refused it" : "unexpected reply");
		close(fd);
		return -1;
	}
	logmsg("SDP: Serial Port record published for channel %u", channel);
	sdp_quiet = 0;
	return fd;
fail:
	if (!sdp_quiet++)
		logmsg("SDP: registering the Serial Port record failed: %s", errno ? strerror(errno) : "no reply");
	close(fd);
	return -1;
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

static void usage(FILE *f)
{
	fprintf(f,
		"btconsole " VERSION ": a login console over Bluetooth RFCOMM\n"
		"\n"
		"usage: btconsole [-i ADAPTER] [--dmesg] NAME|ADDRESS [channel]   connect to a console\n"
		"       btconsole ping [-c N] [-i ADAPTER] NAME|ADDRESS [channel]   is the console there?\n"
		"       btconsole -l, --list                   known hosts and paired devices\n"
		"       btconsole -V, --version\n"
		"       btconsole serve [options] [-- command ...]   run the server (below)\n"
		"       btconsole pairing [options]            pairing mode (btconsole pairing --help)\n"
		"       btconsole devices [untrust|remove|enrol ...] paired devices (btconsole devices --help)\n"
		"       btconsole passkey set|clear|status     enrolment passkey for newly paired devices\n"
		"\n"
		"NAME is a name from ~/.btconsole/hosts (\"name address [channel]\" lines) or of a\n"
		"device paired with this machine; one found that way is added to the hosts file.\n"
		"It connects from the adapter paired with that device (-i: from this one).\n"
		"ADAPTER is hciN or the adapter's address. -k, --dmesg: start with the kernel log the\n"
		"server has buffered (a server run with --kmsg; others show only new messages, or none).\n"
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
		"      --kmsg[=LEVEL]    put the kernel log (/dev/kmsg) on every console connection,\n"
		"                        at the login prompt and in sessions, as a serial console\n"
		"                        with console=ttyS0 would: LEVEL and more urgent (emerg,\n"
		"                        alert, crit, err, warn, notice, info, debug or 0-7;\n"
		"                        default info). Only new messages, unless the client asks\n"
		"                        for the buffered log (btconsole --dmesg). Any paired\n"
		"                        device sees it without logging in\n"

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
		{ "kmsg", optional_argument, NULL, 'K' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	int channel = DEFAULT_CHANNEL, max_sessions = DEFAULT_MAX_SESSIONS, sessions = 0, i;
	pid_t *kids;	/* the session processes, max_sessions slots, 0 = free */
	int insecure = 0, connectable = 1, sdp = 1, opt, sk, mfd = -1, sfd;
	struct adapter_sel sel = { 0 };	/* all adapters */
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
		case 'K':
			kmsg_level = optarg ? kmsg_parse_level(optarg) : KMSG_DEFAULT_LEVEL;
			if (kmsg_level < 0) {
				logmsg("--kmsg=%s: a level (emerg, alert, crit, err, warn, notice, info, debug, 0-7)", optarg);
				return 2;
			}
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
	long sdp_next = 0;	/* now_ms() of the next try, while the record isn't published */

	if (sdp && (sdp_fd = sdp_publish(channel)) < 0)
		sdp_next = now_ms() + SDP_RETRY_MS;

	logmsg("btconsole " VERSION ": listening on RFCOMM channel %d%s, sessions run %s", channel,
	       insecure ? " (insecure)" : "", command[0]);

	for (;;) {
		/* the SDP server's end: it hangs up when bluetoothd or minigatt stops, taking the record */
		struct pollfd p[4] = {
			{ .fd = sk, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = mfd, .events = POLLIN },
			{ .fd = sdp_fd, .events = POLLIN },
		};
		int timeout = mfd >= 0 ? retry_run(mfd) : -1;

		if (sdp_next) {
			long t = sdp_next - now_ms();

			t = t < 0 ? 0 : t;
			if (timeout < 0 || t < timeout)
				timeout = (int)t;
		}
		if (poll(p, 4, timeout) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}
		if (mfd >= 0)
			retry_run(mfd);
		if (sdp_fd >= 0 && p[3].revents) {
			uint8_t junk[64];

			if (read(sdp_fd, junk, sizeof(junk)) <= 0) {
				logmsg("SDP: the server went away, and the record with it: publishing again when it is back");
				close(sdp_fd);
				sdp_fd = -1;
				sdp_quiet = 1;
				sdp_next = now_ms() + SDP_RETRY_MS / 2;
			}
		}
		if (sdp_next && now_ms() >= sdp_next)
			sdp_next = (sdp_fd = sdp_publish(channel)) < 0 ? now_ms() + SDP_RETRY_MS : 0;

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
				{
					struct sockaddr_rc laddr;
					socklen_t llen = sizeof(laddr);
					char link[128];

					if (getsockname(nsk, (struct sockaddr *)&laddr, &llen) < 0)
						laddr.rc_bdaddr = bt_addr_any;
					link_describe(link, sizeof(link), storage, -1, &laddr.rc_bdaddr,
						      &raddr.rc_bdaddr, 0, -1);
					session(nsk, peer, link, command, sessions);
				}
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
		return serve(argc - 1, argv + 1);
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
			{ NULL, 0, NULL, 0 }
		};
		const char *adapter = NULL;
		int dmesg = 0, c;

		while ((c = getopt_long(argc, argv, "+i:k", opts, NULL)) != -1) {
			if (c == 'k') {
				dmesg = 1;
				continue;
			}
			if (c != 'i') {
				usage(stderr);
				return 2;
			}
			adapter = optarg;
		}
		if (optind >= argc || optind + 2 < argc) {
			usage(stderr);
			return 2;
		}
		return client(argv[optind], optind + 1 < argc ? atoi(argv[optind + 1]) : -1, adapter, dmesg);
	}
}
