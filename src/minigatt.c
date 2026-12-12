/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * minigatt: what btconsole and bleconsole need of bluetoothd, and nothing else, for a box that is
 * only a console and has no bluetoothd (nor D-Bus). It owns the adapter: never with bluetoothd.
 *
 *   minigatt [--adapter hciN|ADDRESS] [--storage DIR]		(see usage())
 *   minigatt pair [SECONDS] | remove ADDRESS			(its control socket, minigatt.h)
 *
 * - the kernel's management socket: settings, advertising, saying yes to pairings, and the keys,
 *   kept where bluetoothd keeps them (DIR, default /var/lib/bluetooth), so either can take over
 * - bluetoothd's SDP server, where btconsole serve registers its Serial Port record (/run/sdp)
 * - a GATT server on LE and over classic: GAP, GATT, Device Information, and while bleconsole
 *   serve asks for it (over the control socket), the Nordic UART Service, a session for each
 *   connection that subscribes
 *
 * The kernel does HCI, L2CAP, RFCOMM and the pairing itself.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/if_alg.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <stddef.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bt.h"
#include "enrol.h"
#include "kmsg.h"
#include "link.h"
#include "minigatt.h"
#include "session.h"
#include "util.h"

#ifndef SOL_ALG
#define SOL_ALG			279
#endif
#define BDADDR_BREDR		0x00
#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02
#define MAX_CONNS		8
#define MAX_KEYS		32
#define ATT_MTU_MAX		517	/* bluetoothd's: BT_ATT_MAX_LE_MTU */

static int mgmt = -1, att_fd = -1, att_br_fd = -1, sdp_fd = -1, sdp_unix = -1;
#define MAX_SDP_CLIENTS	8
static struct { int fd, local; uint16_t mtu; } sdp_clients[MAX_SDP_CLIENTS];	/* on PSM 1 and /run/sdp */
#define MAX_HOLDS	16	/* listeners for what is held and refused (hold_listen) */
#define MAX_HELD	16
static struct { int fd; unsigned channel; } holds[MAX_HOLDS];
static struct { int fd; long until; } held[MAX_HELD];
static int n_holds;
static unsigned hci_index;
static bdaddr_t adapter;
static char adapter_str[18];
static const char *dev_name, *adv_name, *storage = "/var/lib/bluetooth";	/* adv_name: --name */
static unsigned psm = 0xc3, dev_class;	/* --psm: bleconsole serve's L2CAP channel, 0 for none */
static int ll_privacy, chan_fd = -1;
static int nus_at, serve_client = -1;	/* where the UART service starts in the table (0: off); who asked for it */

/*
 * ---- keys: bluetoothd's own files ----
 *
 * <storage>/<adapter>/<device>/info, a GLib key file, mode 0600 in 0700 directories, so that
 * bluetoothd finds the bonds made here and the other way round. What bluetoothd writes (BlueZ
 * src/adapter.c: store_link_key, store_ltk_group, store_longtermkey, store_irk) and reads back
 * (get_key_info, get_ltk, get_irk_info):
 *   [LinkKey] Key (32 hex digits, upper case), Type, PINLength
 *   [LongTermKey]: the key for when the device is the peripheral ("central" in the kernel's event)
 *   [PeripheralLongTermKey] and a copy as [SlaveLongTermKey], for older versions: when we are
 *     Key, Authenticated, EncSize, EDiv, Rand (decimal)
 *   [IdentityResolvingKey] Key
 *   [General] AddressType=public|static: the type of the LE address the keys are for
 * Everything else in the file (the device's name, its services, trust) is left as it is.
 */

struct link_key { uint8_t addr[7], type, val[16], pin_len; } __attribute__((packed));		/* 25 */
struct ltk { uint8_t addr[7], type, central, enc_size; uint16_t ediv; uint64_t rand; uint8_t val[16]; } __attribute__((packed));	/* 36 */
struct irk { uint8_t addr[7], val[16]; } __attribute__((packed));	/* 23 */

static struct link_key lks[MAX_KEYS];
static struct ltk ltks[MAX_KEYS];
static struct irk irks[MAX_KEYS];
static int n_lk, n_ltk, n_irk;

static int unhex(const char *s, uint8_t *out, int n)
{
	int i;
	unsigned v;

	for (i = 0; i < n; i++) {
		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		out[i] = v;
	}
	return 0;
}

static const char *addr_str(const uint8_t *a, char *out)
{
	sprintf(out, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
	return out;
}

static void set_addr(uint8_t a[7], const char *str, int type)
{
	bdaddr_t b;

	str2ba(str, &b);
	memcpy(a, &b, 6);
	a[6] = type;
}

static void info_path(const char *peer, char *out, size_t len, const char *file)
{
	snprintf(out, len, "%s/%s/%s%s%s", storage, adapter_str, peer, file ? "/" : "", file ? file : "");
}

/* One value of a device's info file. */
static int info_get(const char *peer, const char *group, const char *key, char *out, size_t len)
{
	char path[512];

	info_path(peer, path, sizeof(path), "info");
	return keyfile_get(path, group, key, out, len);
}

/*
 * Set one value, keeping the rest of the file: the key's line is replaced, or added at the end of
 * its group, or the group is added at the end of the file. Written to a new file and renamed.
 */
static void info_set(const char *peer, const char *group, const char *key, const char *value)
{
	char path[512], tmp[520], line[1024], sect[64] = "";
	size_t kl = strlen(key);
	int done = 0, blank = 0, any = 0;
	FILE *in, *out;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", storage, adapter_str);
	mkdir(storage, 0700);
	mkdir(path, 0700);
	info_path(peer, path, sizeof(path), NULL);
	mkdir(path, 0700);
	info_path(peer, path, sizeof(path), "info");
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	/* 0600 from the start: the keys mustn't be readable for a moment (as an fd kept open) */
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) {
		logmsg("%s: %s", tmp, strerror(errno));
		if (fd >= 0)
			close(fd);
		return;
	}
	fchmod(fd, 0600);	/* a .new left over from before, with other permissions */
	in = fopen(path, "re");
	while (in && fgets(line, sizeof(line), in)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0]) {		/* blank lines end a group: held back, to add to the group before them */
			blank++;
			continue;
		}
		if (line[0] == '[') {
			if (!done && !strcmp(sect, group)) {
				fprintf(out, "%s=%s\n", key, value);
				done = 1;
			}
			sscanf(line, "[%63[^]]", sect);
		} else if (!done && !strcmp(sect, group) && !strncmp(line, key, kl) && line[kl] == '=') {
			snprintf(line, sizeof(line), "%s=%s", key, value);
			done = 1;
		}
		for (; blank; blank--)
			fputc('\n', out);
		fprintf(out, "%s\n", line);
		any = 1;
	}
	if (in)
		fclose(in);
	if (!done && !strcmp(sect, group))
		fprintf(out, "%s=%s\n", key, value);
	else if (!done)
		fprintf(out, "%s[%s]\n%s=%s\n", any ? "\n" : "", group, key, value);
	if (fclose(out) || rename(tmp, path) < 0)
		logmsg("%s: %s", path, strerror(errno));
}

static void info_set_num(const char *peer, const char *group, const char *key, unsigned long long v)
{
	char s[24];

	snprintf(s, sizeof(s), "%llu", v);
	info_set(peer, group, key, s);
}

static void info_set_key(const char *peer, const char *group, const uint8_t *val)
{
	char s[33];
	int i;

	for (i = 0; i < 16; i++)
		sprintf(s + 2 * i, "%02X", val[i]);
	info_set(peer, group, "Key", s);
}

/* Are there keys for this device, for this kind of address (0: classic, else LE)? */
static int has_keys(const char *peer, int type)
{
	char v[40];

	if (!type)
		return info_get(peer, "LinkKey", "Key", v, sizeof(v)) == 0;
	return info_get(peer, "LongTermKey", "Key", v, sizeof(v)) == 0 ||
	       info_get(peer, "PeripheralLongTermKey", "Key", v, sizeof(v)) == 0 ||
	       info_get(peer, "SlaveLongTermKey", "Key", v, sizeof(v)) == 0;
}

/* The LE address type the kernel has for a device, for bluetoothd: it loads the keys under that type. */
static void info_set_type(const char *peer, int type)
{
	if (type == BDADDR_LE_PUBLIC || type == BDADDR_LE_RANDOM)
		info_set(peer, "General", "AddressType", type == BDADDR_LE_RANDOM ? "static" : "public");
}

static int load_ltk(const char *peer, const char *group, int type, int central)
{
	char key[40], v[32];
	struct ltk *k = &ltks[n_ltk];

	if (n_ltk == MAX_KEYS || info_get(peer, group, "Key", key, sizeof(key)) < 0 || strlen(key) < 32 ||
	    unhex(key, k->val, 16) < 0)
		return 0;
	set_addr(k->addr, peer, type);
	k->central = central;
	k->type = info_get(peer, group, "Authenticated", v, sizeof(v)) < 0 ? 0 : atoi(v);
	k->enc_size = info_get(peer, group, "EncSize", v, sizeof(v)) < 0 ? 16 : atoi(v);
	k->ediv = htole16(info_get(peer, group, "EDiv", v, sizeof(v)) < 0 ? 0 : atoi(v));
	k->rand = htole64(info_get(peer, group, "Rand", v, sizeof(v)) < 0 ? 0 : strtoull(v, NULL, 10));
	n_ltk++;
	return 1;
}

/* One device's keys, as bluetoothd's load_devices() takes them from its file. */
static void load_device(const char *peer)
{
	char key[40], v[32];
	int type = BDADDR_LE_PUBLIC;

	if (info_get(peer, "General", "AddressType", v, sizeof(v)) == 0 && !strcmp(v, "static"))
		type = BDADDR_LE_RANDOM;
	if (n_lk < MAX_KEYS && info_get(peer, "LinkKey", "Key", key, sizeof(key)) == 0 && strlen(key) >= 32 &&
	    unhex(key, lks[n_lk].val, 16) == 0) {
		set_addr(lks[n_lk].addr, peer, BDADDR_BREDR);
		lks[n_lk].type = info_get(peer, "LinkKey", "Type", v, sizeof(v)) < 0 ? 0 : atoi(v);
		lks[n_lk].pin_len = info_get(peer, "LinkKey", "PINLength", v, sizeof(v)) < 0 ? 0 : atoi(v);
		n_lk++;
	}
	load_ltk(peer, "LongTermKey", type, 1);
	if (!load_ltk(peer, "PeripheralLongTermKey", type, 0))
		load_ltk(peer, "SlaveLongTermKey", type, 0);
	if (n_irk < MAX_KEYS && info_get(peer, "IdentityResolvingKey", "Key", key, sizeof(key)) == 0 &&
	    strlen(key) >= 32 && unhex(key, irks[n_irk].val, 16) == 0)
		set_addr(irks[n_irk++].addr, peer, type);
}

static void load_keys(void)
{
	char dir[512];
	struct dirent *e;
	DIR *d;

	n_lk = n_ltk = n_irk = 0;
	snprintf(dir, sizeof(dir), "%s/%s", storage, adapter_str);
	d = opendir(dir);
	if (!d)
		return;		/* no device has paired with this adapter yet */
	while ((e = readdir(d)))
		if (strlen(e->d_name) == 17 && e->d_name[2] == ':')
			load_device(e->d_name);
	closedir(d);
}

/*
 * What the kernel called the devices that connected lately, for the Name in a bonded device's
 * file: written when it differs, as bluetoothd's btd_device_device_set_name() does. An LE link
 * brings no name (bluetoothd reads it over GATT, profiles/gap); a classic one does.
 */
static struct { char peer[18], name[64]; } names[8];
static int next_name;

static void store_name(const char *peer)
{
	char v[64];
	int i, had = info_get(peer, "General", "Name", v, sizeof(v)) == 0;

	for (i = next_name + 7; i > next_name - 1; i--)	/* the latest first */
		if (!strcmp(names[i % 8].peer, peer) && names[i % 8].name[0]) {
			if (!had || strcmp(v, names[i % 8].name))
				info_set(peer, "General", "Name", names[i % 8].name);
			return;
		}
}

/* ---- the management socket ---- */

struct mgmt_hdr { uint16_t opcode, index, len; } __attribute__((packed));

static void mgmt_send(uint16_t op, const void *data, size_t len)
{
	uint8_t buf[1024];
	struct mgmt_hdr h = { htole16(op), htole16(hci_index), htole16(len) };

	memcpy(buf, &h, 6);
	if (len)
		memcpy(buf + 6, data, len);
	if (write(mgmt, buf, 6 + len) < 0)
		logmsg("mgmt 0x%04x: %s", op, strerror(errno));
}

static long pair_until;
static int pair_client = -1;
static void pairing_done(const char *who);
static void ctl_say(int fd, const char *fmt, const char *arg);

static int adapter_added;	/* Index Added for ours: set it up (again) */

/*
 * The links that are up, address and type: some kernels (Rockchip's 6.1, with an RTL8822CS)
 * send Device Connected again for a link already up, dozens of times; log it once.
 */
static struct { uint8_t addr[7]; int up; } links[16];

/* Note a link up (up 1) or down (0); whether that is news. */
static int link_change(const uint8_t *addr, int up)
{
	int i, free = -1;

	for (i = 0; i < 16; i++) {
		if (links[i].up && !memcmp(links[i].addr, addr, 7)) {
			links[i].up = up;
			return !up;
		}
		if (!links[i].up && free < 0)
			free = i;
	}
	if (up && free >= 0) {
		memcpy(links[free].addr, addr, 7);
		links[free].up = 1;
	}
	return up;
}

/* The shortest payload of an event mgmt_event reads, by what it reads. */
static size_t mgmt_event_min(unsigned ev)
{
	switch (ev) {
	case 0x0009: return 26;		/* hint, address (7), type, key (16), PIN length */
	case 0x000a: return 1 + sizeof(struct ltk);
	case 0x000b: return 13;		/* address (7), flags (4), EIR length (2) */
	case 0x000c: return 7;		/* address (7), reason */
	case 0x000e: return 7;		/* address (7), secure */
	case 0x000f: return 12;		/* address (7), hint, value (4) */
	case 0x0010: return 7;
	case 0x0011: return 8;		/* address (7), status */
	case 0x0018: return 30;		/* hint, private address (6), identity address (7), key (16) */
	default: return 0;
	}
}

static void mgmt_event(const uint8_t *buf, ssize_t n)
{
	unsigned ev = buf[0] | buf[1] << 8, index = buf[2] | buf[3] << 8;
	size_t plen = buf[4] | buf[5] << 8;
	const uint8_t *p = buf + 6;
	char who[18];

	if (index != hci_index)
		return;
	/* the kernel sends whole events; this is so a short one can't read what an earlier one left */
	if (n < 6 || 6 + plen > (size_t)n || plen < mgmt_event_min(ev))
		return;
	switch (ev) {
	case 0x0004:	/* Index Added: after its driver's setup (firmware) is done, or bound again */
		adapter_added = 1;
		break;
	case 0x0005:	/* Index Removed */
		logmsg("hci%u: gone: waiting for it to come back", hci_index);
		break;
	case 0x000f: {	/* User Confirmation Request: address (7), "just works" hint, value */
		/*
		 * As bluetoothd's device_confirm_passkey(): a device that has keys already doesn't pair
		 * again through "just works" (JustWorksRepairing = never); any other is the agent's to
		 * decide, which is pairing mode's yes while it is open. Outside it there is no agent and
		 * bluetoothd refuses (user_confirm_request_callback).
		 */
		int again = p[7] && has_keys(addr_str(p, who), p[6]);

		logmsg("pairing: %s asks to pair: %s", who, again ? "refused: paired here already; \"minigatt remove\" it first" :
		       pair_until ? "accepted (pairing mode)" : "refused: pairing mode is closed");
		mgmt_send(again || !pair_until ? 0x001d : 0x001c, p, 7);
		if (again)	/* so btconsole pairing can say what to do */
			ctl_say(pair_client, "refused %s\n", who);
		break;
	}
	case 0x000e:	/* PIN Code Request, User Passkey Request: a box with no keyboard can't */
	case 0x0010:
		logmsg("pairing: %s asks for a %s: refused", addr_str(p, who), ev == 0x000e ? "PIN" : "passkey");
		mgmt_send(ev == 0x000e ? 0x0017 : 0x001f, p, 7);
		break;
	case 0x0009:	/* New Link Key: store hint, address, type, key, PIN length */
		addr_str(p + 1, who);
		logmsg("pairing: link key for %s (type %u)%s", who, p[8], p[0] ? ": stored" : "");
		if (p[0]) {
			info_set_key(who, "LinkKey", p + 9);
			info_set_num(who, "LinkKey", "Type", p[8]);
			info_set_num(who, "LinkKey", "PINLength", p[25]);
			store_name(who);
			pairing_done(who);
		}
		break;
	case 0x000a: {	/* New Long Term Key: store hint, then a struct ltk */
		const struct ltk *k = (const struct ltk *)(p + 1);
		const char *groups[] = { k->central ? "LongTermKey" : "PeripheralLongTermKey",
					 k->central ? NULL : "SlaveLongTermKey" };
		/* a key for a private address is of no use later (bluetoothd: new_long_term_key_callback) */
		int keep = p[0] && !(k->addr[6] == BDADDR_LE_RANDOM && (k->addr[5] & 0xc0) != 0xc0), i;

		addr_str(k->addr, who);
		logmsg("pairing: long-term key for %s (type %u, %s)%s", who, k->type, k->central ? "central" : "peripheral",
		       keep ? ": stored" : "");
		for (i = 0; keep && i < 2 && groups[i]; i++) {
			info_set_key(who, groups[i], k->val);
			info_set_num(who, groups[i], "Authenticated", k->type);
			info_set_num(who, groups[i], "EncSize", k->enc_size);
			info_set_num(who, groups[i], "EDiv", le16toh(k->ediv));
			info_set_num(who, groups[i], "Rand", le64toh(k->rand));
		}
		if (keep) {
			info_set_type(who, k->addr[6]);
			store_name(who);
			pairing_done(who);
		}
		break;
	}
	case 0x0018:	/* New IRK: store hint, the private address it used, then identity address and key */
		addr_str(p + 7, who);
		logmsg("pairing: identity key for %s%s", who, p[0] ? ": stored" : "");
		if (p[0]) {
			info_set_key(who, "IdentityResolvingKey", p + 14);
			info_set_type(who, p[13]);
		}
		break;
	case 0x0011:
		addr_str(p, who);
		logmsg("pairing: %s failed (status 0x%02x)", who, p[7]);
		break;
	case 0x000b: {	/* Device Connected: address, flags (4), EIR length (2), EIR */
		int end = 13 + (p[11] | p[12] << 8), i;

		addr_str(p, who);
		if (link_change(p, 1))
			logmsg("%s: link up (%s)", who, p[6] ? "LE" : "classic");
		for (i = 13; i + 1 < end && (size_t)end <= plen && p[i]; i += p[i] + 1)
			if (p[i + 1] == 0x09 && i + p[i] < end) {	/* its complete name */
				snprintf(names[next_name].peer, 18, "%s", who);
				snprintf(names[next_name].name, sizeof(names[0].name), "%.*s", p[i] - 1, (const char *)p + i + 2);
				next_name = (next_name + 1) % 8;
			}
		if (has_keys(who, 0) || has_keys(who, 1))
			store_name(who);
		break;
	}
	case 0x000c:
		addr_str(p, who);
		link_change(p, 0);
		logmsg("%s: link down", who);
		break;
	}
}

static uint8_t mgmt_rsp[512];	/* the last command's return parameters */

/* Send a command and wait for its answer; what else arrives meanwhile is handled. The status, or -1. */
static int mgmt_cmd(uint16_t op, const void *data, size_t len, const char *what)
{
	uint8_t buf[1024];
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	ssize_t n;

	mgmt_send(op, data, len);
	while (poll(&p, 1, 3000) > 0) {
		n = read(mgmt, buf, sizeof(buf));
		if (n < 9)
			continue;
		if ((buf[0] | buf[1] << 8) <= 2 && (buf[6] | buf[7] << 8) == op) {
			if (buf[8] && what)	/* NULL: a failure is expected */
				logmsg("%s: status 0x%02x", what, buf[8]);
			memset(mgmt_rsp, 0, sizeof(mgmt_rsp));
			memcpy(mgmt_rsp, buf + 9, n - 9 > (ssize_t)sizeof(mgmt_rsp) ? sizeof(mgmt_rsp) : (size_t)(n - 9));
			return buf[8];
		}
		mgmt_event(buf, n);
	}
	logmsg("%s: no answer", what ? what : "mgmt");
	return -1;
}

static void advertise(int discoverable);

static void mgmt_open(void)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };

	mgmt = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (mgmt < 0 || bind(mgmt, (struct sockaddr *)&a, sizeof(a)) < 0) {
		logmsg("management socket: %s", strerror(errno));
		exit(1);
	}
}

static int sc_supported;

/*
 * Wait until the kernel offers the adapter: systemd starts minigatt when the device appears,
 * while its driver may still be loading firmware, and until that is done every command gets
 * Invalid Index. bluetoothd waits for Index Added the same way. Then its address, as the kernel
 * has it (the device's own may still read 00:00:00:00:00:00 at that point).
 */
static void adapter_wait(void)
{
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	uint8_t buf[1024];
	int st, said = 0;
	ssize_t n;

	/* Read Info: address (6), version, manufacturer (2), supported and current settings (4 each), class (3) */
	while ((st = mgmt_cmd(0x0004, NULL, 0, NULL)) != 0) {
		if (!said++)
			logmsg("hci%u: not ready (status 0x%02x): waiting for it", hci_index, st < 0 ? 0xff : st);
		adapter_added = 0;
		while (!adapter_added && poll(&p, 1, 2000) > 0 && (n = read(mgmt, buf, sizeof(buf))) >= 6)
			mgmt_event(buf, n);
	}
	adapter_added = 0;
	memcpy(&adapter, mgmt_rsp, 6);
	sc_supported = mgmt_rsp[10] >> 3 & 1;		/* supported setting 11 */
	ll_privacy = mgmt_rsp[15] >> 6 & 1;		/* current setting 22, as populate_gap_service() asks */
	dev_class = mgmt_rsp[17] | mgmt_rsp[18] << 8 | mgmt_rsp[19] << 16;
	if (said)
		logmsg("hci%u: ready", hci_index);
}

/*
 * Keys, settings, the advertisement, then power: in bluetoothd's order, so an adapter that comes
 * up powered off has them all before it goes on. It is never powered off here: some controllers
 * (an RTL8822CS on UART) lose the firmware patch their driver loaded when they are, and run
 * their ROM code after.
 */
static void adapter_setup(void)
{
	uint8_t on = 1, off = 0, io = 3, buf[1024], name[260];

	buf[0] = 0;	/* no debug keys */
	buf[1] = n_lk; buf[2] = 0;
	memcpy(buf + 3, lks, n_lk * sizeof(lks[0]));
	mgmt_cmd(0x0012, buf, 3 + n_lk * sizeof(lks[0]), "load link keys");
	buf[0] = n_ltk; buf[1] = 0;
	memcpy(buf + 2, ltks, n_ltk * sizeof(ltks[0]));
	mgmt_cmd(0x0013, buf, 2 + n_ltk * sizeof(ltks[0]), "load long-term keys");
	buf[0] = n_irk; buf[1] = 0;
	memcpy(buf + 2, irks, n_irk * sizeof(irks[0]));
	mgmt_cmd(0x0030, buf, 2 + n_irk * sizeof(irks[0]), "load identity keys");
	logmsg("keys loaded: %d link keys, %d long-term keys, %d identity keys", n_lk, n_ltk, n_irk);

	mgmt_cmd(0x000b, &on, 1, "simple pairing");
	mgmt_cmd(0x000d, &on, 1, "low energy");
	if (sc_supported)	/* bluetoothd's SecureConnections = on */
		mgmt_cmd(0x002d, &on, 1, "secure connections");
	mgmt_cmd(0x0007, &on, 1, "connectable");
	/* not pairable but in pairing mode: bluetoothd's Pairable=false, which leaves bondable off */
	mgmt_cmd(0x0009, &off, 1, "bondable off");
	mgmt_cmd(0x0006, (uint8_t[3]){ 0 }, 3, "discoverable off");
	mgmt_cmd(0x0018, &io, 1, "io capability");
	memset(name, 0, sizeof(name));
	snprintf((char *)name, 249, "%s", dev_name);	/* no short name, as bluetoothd's set_name() */
	mgmt_cmd(0x000f, name, sizeof(name), "name");

	buf[0] = 0;
	mgmt_cmd(0x003f, buf, 1, NULL);	/* whatever bluetoothd left, if anything */
	advertise(pair_until != 0);
	mgmt_cmd(0x0005, &on, 1, "power on");
}

/*
 * The advertisement bluetoothd makes of bleconsole serve's (Type peripheral, the service's UUID,
 * Includes local-name): the UUID alone, and flags connectable, discoverable while the adapter is,
 * and local name (0x40), with which the kernel puts the adapter's name in the scan response,
 * shortened if it doesn't fit (advertising.c: get_adv_flags(), generate_scan_rsp()).
 */
static void advertise(int discoverable)
{
	uint8_t buf[11 + 18 + 31] = { 1, 0x01 | (discoverable ? 0x02 : 0) | 0x40, 0, 0, 0, 0, 0, 0, 0, 18, 0,
				      17, 0x07, 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5,
				      0x01, 0x00, 0x40, 0x6e };	/* instance 1, flags, ..., advert length 18: the UUID */
	size_t len = 11 + 18, nl;

	if (!nus_at)	/* nothing to advertise: bluetoothd advertises only what is registered */
		return;
	/*
	 * --name, bleconsole serve's LocalName: then bluetoothd puts it in the scan response itself,
	 * shortened if it doesn't fit, and drops the local-name flag (generate_scan_rsp(), serialize_name())
	 */
	if (adv_name) {
		nl = strlen(adv_name) > 29 ? 29 : strlen(adv_name);
		buf[1] &= ~0x40;
		buf[10] = nl + 2;
		buf[len++] = nl + 1;
		buf[len++] = nl < strlen(adv_name) ? 0x08 : 0x09;
		memcpy(buf + len, adv_name, nl);
		len += nl;
	}
	if (mgmt_cmd(0x003e, buf, len, "advertising") == 0)
		logmsg("hci%u: advertising as %s%s", hci_index, adv_name ? adv_name : dev_name,
		       discoverable ? ", discoverable" : "");
}

/*
 * ---- pairing mode ----
 *
 * btconsole pairing's policy, without D-Bus: pairable (bondable) and discoverable for a while,
 * the first device that pairs is accepted and closes it, a device with keys already is refused.
 * Opened from the control socket, /run/minigatt.sock (root only): "pair SECONDS" keeps that
 * connection and says "paired ADDRESS" or "closed"; "remove ADDRESS" unpairs a device.
 */
#define CONTROL_PATH	MINIGATT_CONTROL	/* the protocol is in minigatt.h */
/* pair_until: now_ms() at which pairing mode closes; 0: closed */

static int ctl_fd = -1;
static void serve_start(int fd, char *req);

static void ctl_say(int fd, const char *fmt, const char *arg)
{
	char line[128];
	int n = snprintf(line, sizeof(line), fmt, arg);

	if (fd >= 0 && write(fd, line, n) < 0) { }
}

static void pairing_close(const char *why, const char *who)
{
	uint8_t off = 0;

	if (!pair_until)
		return;
	pair_until = 0;
	mgmt_cmd(0x0009, &off, 1, "bondable off");
	mgmt_cmd(0x0006, (uint8_t[3]){ 0 }, 3, "discoverable off");
	advertise(0);
	logmsg("pairing mode closed (%s%s%s)", why, who ? " " : "", who ? who : "");
	if (who)
		ctl_say(pair_client, "paired %s\n", who);
	else
		ctl_say(pair_client, "closed %s\n", why);
	if (pair_client >= 0)
		close(pair_client);
	pair_client = -1;
}

static void pairing_done(const char *who)
{
	pairing_close("paired with", who);
}

static void pairing_open(int fd, unsigned secs)
{
	uint8_t on = 1, d[3] = { 1, secs & 0xff, secs >> 8 };

	if (pair_until) {
		ctl_say(fd, "busy %s\n", "pairing mode is open already");
		close(fd);
		return;
	}
	pair_client = fd;
	pair_until = now_ms() + secs * 1000L;
	mgmt_cmd(0x0009, &on, 1, "bondable");
	mgmt_cmd(0x0006, d, 3, "discoverable");	/* the kernel ends it itself after secs */
	advertise(1);
	logmsg("pairing mode open for %u s: pair from the other device now", secs);
	ctl_say(fd, "open %s\n", "");
}

/* Take a group out of a key file, as device_remove_stored() does for the cache. */
static void drop_groups(const char *path)
{
	char tmp[820], line[1024];
	int skip = 0;
	FILE *in = fopen(path, "re"), *out;

	if (!in)
		return;
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	out = fopen(tmp, "we");
	if (!out) {
		fclose(in);
		return;
	}
	fchmod(fileno(out), 0600);
	while (fgets(line, sizeof(line), in)) {
		if (line[0] == '[')
			skip = !strncmp(line, "[ServiceRecords]", 16) || !strncmp(line, "[Attributes]", 12) ||
			       !strncmp(line, "[Endpoints]", 11);
		if (!skip)
			fputs(line, out);
	}
	fclose(in);
	if (fclose(out) == 0)
		rename(tmp, path);
}

/* "minigatt remove": as bluetoothd's RemoveDevice, and btconsole devices remove's enrolment. */
static void remove_device(int fd, const char *peer)
{
	char path[512], file[800], v[8];
	uint8_t cp[8];
	struct dirent *e;
	bdaddr_t ba;
	DIR *d;
	int type;

	info_path(peer, path, sizeof(path), NULL);
	if (str2ba(peer, &ba) < 0 || !(d = opendir(path))) {
		ctl_say(fd, "unknown %s\n", peer);
		return;
	}
	/* the kernel forgets the keys of both kinds, and drops the device's links */
	for (type = 0; type < 2; type++) {
		memcpy(cp, &ba, 6);
		cp[6] = type ? BDADDR_LE_PUBLIC : BDADDR_BREDR;
		if (type && info_get(peer, "General", "AddressType", v, sizeof(v)) == 0 && !strcmp(v, "static"))
			cp[6] = BDADDR_LE_RANDOM;
		cp[7] = 1;
		mgmt_cmd(0x001b, cp, 8, "unpair");
	}
	while ((e = readdir(d)))
		if (e->d_name[0] != '.') {
			snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
			unlink(file);
		}
	closedir(d);
	rmdir(path);
	snprintf(file, sizeof(file), "%s/%s/cache/%s", storage, adapter_str, peer);
	drop_groups(file);
	enrol_remove(peer);
	logmsg("%s: removed", peer);
	ctl_say(fd, "removed %s\n", peer);
}

static void ctl_accept(void)
{
	static char line[2048];
	char peer[18];
	unsigned secs;
	int fd = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
	struct pollfd p = { .fd = fd, .events = POLLIN };
	size_t got = 0;
	ssize_t n;

	if (fd < 0)
		return;
	/* a line; "serve" takes lines up to an empty one */
	while (got < sizeof(line) - 1 && poll(&p, 1, 1000) > 0 && (n = read(fd, line + got, sizeof(line) - 1 - got)) > 0) {
		line[got += n] = 0;
		if (strncmp(line, "serve\n", 6) ? strchr(line, '\n') != NULL : strstr(line, "\n\n") != NULL)
			break;
	}
	line[got] = 0;
	if (!strncmp(line, "serve\n", 6) && strstr(line, "\n\n")) {
		serve_start(fd, line + 6);
		return;		/* the connection stays, or serve_start closed it */
	}
	if (sscanf(line, "pair %u", &secs) == 1 && secs >= 10 && secs <= 3600) {
		pairing_open(fd, secs);
		return;		/* the connection stays: it hears how pairing mode ends */
	}
	if (sscanf(line, "remove %17s", peer) == 1)
		remove_device(fd, peer);
	else if (got)
		ctl_say(fd, "error %s\n", "pair SECONDS (10 to 3600) | remove ADDRESS | serve");
	close(fd);
}

static void ctl_listen(void)
{
	struct sockaddr_un un = { .sun_family = AF_UNIX, .sun_path = CONTROL_PATH };
	mode_t old = umask(077);

	ctl_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	unlink(un.sun_path);
	if (ctl_fd < 0 || bind(ctl_fd, (struct sockaddr *)&un, sizeof(un)) < 0 || listen(ctl_fd, 4) < 0) {
		logmsg("%s: %s", un.sun_path, strerror(errno));
		if (ctl_fd >= 0)
			close(ctl_fd);
		ctl_fd = -1;
	}
	umask(old);
}

/* minigatt pair [SECONDS] | minigatt remove ADDRESS: ask the running minigatt, print what it says. */
static int control(int argc, char **argv)
{
	char line[64], buf[128];
	int fd;

	const char *arg = argc > 2 ? argv[2] : NULL;

	if (arg && (!strcmp(arg, "-h") || !strcmp(arg, "--help"))) {
		printf(!strcmp(argv[1], "pair") ? "usage: minigatt pair [-w SECONDS]   open pairing mode (default 120 s)\n"
						: "usage: minigatt remove ADDRESS   unpair a device\n");
		return 0;
	}
	if (arg && argc > 3 && (!strcmp(arg, "-w") || !strcmp(arg, "--window")))
		arg = argv[3];		/* as btconsole pairing's; a bare number works too */
	if (!strcmp(argv[1], "pair"))
		snprintf(line, sizeof(line), "pair %s\n", arg ? arg : "120");
	else if (arg)
		snprintf(line, sizeof(line), "remove %s\n", arg);
	else {
		fprintf(stderr, "usage: minigatt remove ADDRESS\n");
		return 2;
	}
	if ((fd = mg_request(line)) < 0) {
		fprintf(stderr, "minigatt: %s: %s\n", CONTROL_PATH, strerror(errno));
		return 1;
	}
	while (mg_read_line(fd, buf, sizeof(buf)) > 0) {
		printf("%s\n", buf);
		fflush(stdout);
	}
	return 0;
}

/*
 * ---- GATT ----
 *
 * The table is bluetoothd's, handle for handle, so that what a paired client remembers of this
 * address stays true whichever of the two answers (BlueZ src/gatt-database.c, and the adapter's
 * "attributes" file on a box that ran bluetoothd):
 *   Generic Access, 5 handles, or 7 where the kernel reports LL Privacy: Device Name, Appearance,
 *     and then Central Address Resolution too (populate_gap_service)
 *   Generic Attribute, 10 handles: Service Changed and its CCC, Client Supported Features, Database
 *     Hash; the last two handles stay empty, they are for EATT (populate_gatt_service)
 *   Device Information, 3 handles: PnP ID (populate_devinfo_service)
 *   while bleconsole serve asks for it, the Nordic UART Service as bleconsole serve registers it:
 *     where /var/lib/btconsole/ble-handle says bluetoothd put it, else at the first free handle; the
 *     L2CAP channel's PSM (unless --psm 0), TX with its CCC, RX
 * With LL Privacy that is 0x0001-0x0007, 0x0008-0x0011, 0x0012-0x0014.
 */
enum { A_SVC, A_CHRC, A_NAME, A_APPEARANCE, A_CAR, A_SC, A_SC_CCC, A_CLI_FEAT, A_HASH, A_PNP, A_PSM, A_TX, A_TX_CCC, A_RX };

struct attr {
	uint16_t h, end;		/* end: a service's last handle */
	uint8_t kind, props;		/* props: a characteristic declaration's */
	uint8_t tlen, type[16];		/* 2 or 16 bytes, as on the air */
	uint8_t ulen, uuid[16];		/* a service's UUID */
};

#ifndef HANDLE_FILE
#define HANDLE_FILE	"/var/lib/btconsole/ble-handle"
#endif

static const uint8_t nus_base[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x00, 0x00, 0x40, 0x6e };
/* abdd3056-28fa-441d-a470-55a75a52553a: the UUID Apple defined for "the PSM of my L2CAP channel" */
static const uint8_t psm_uuid[16] = { 0x3a, 0x55, 0x52, 0x5a, 0xa7, 0x55, 0x70, 0xa4, 0x1d, 0x44, 0xfa, 0x28, 0x56, 0x30, 0xdd, 0xab };

static struct attr tab[40];
static int n_attr;
static uint16_t next_h, h_sc, h_tx;
static uint8_t db_hash[16];

struct conn {
	int fd, sess;		/* the ATT channel; the session's stream, or -1 */
	pid_t pid;
	uint16_t mtu;
	uint16_t sc_ccc, sc_stored;	/* its Service Changed CCC, and what its info file has */
	uint8_t subscribed, cli_feat, bredr;	/* bredr: on PSM 31 over classic, not on LE */
	char peer[18];
};

/* bluetoothd keeps a Service Changed subscription for each bearer (device.c: store_services) */
#define CCC_KEY(c)	((c)->bredr ? "CCC_BR/EDR" : "CCC_LE")

static struct conn conns[MAX_CONNS];
static char **command;
#define MAX_CHAN	8
static pid_t chans[MAX_CHAN];
static int n_chan;		/* sessions on the L2CAP channel */

static struct attr *add(int kind, const uint8_t *type, int tlen)
{
	struct attr *a = &tab[n_attr++];

	a->h = next_h++;
	a->kind = kind;
	a->tlen = tlen;
	memcpy(a->type, type, tlen);
	return a;
}

static struct attr *add16(int kind, unsigned type)
{
	uint8_t t[2] = { type & 0xff, type >> 8 };

	return add(kind, t, 2);
}

static uint16_t last_end;

/*
 * A primary service that takes HANDLES handles, used or not, as gatt_db_add_service() reserves
 * them; at AT, or after the last one.
 */
static struct attr *service(const uint8_t *uuid, int ulen, int handles, unsigned at)
{
	struct attr *a;

	next_h = at > last_end ? at : last_end + 1u;
	a = add16(A_SVC, 0x2800);
	a->end = last_end = a->h + handles - 1;
	a->ulen = ulen;
	memcpy(a->uuid, uuid, ulen);
	return a;
}

static void chrc(int kind, const uint8_t *type, int tlen, int props)
{
	uint16_t end = tab[n_attr - 1].end;
	struct attr *a = add16(A_CHRC, 0x2803);

	a->props = props;
	a->end = end;
	add(kind, type, tlen)->end = end;
}

static void chrc16(int kind, unsigned type, int props)
{
	uint8_t t[2] = { type & 0xff, type >> 8 };

	chrc(kind, t, 2, props);
}

static void descriptor(int kind, unsigned type)
{
	uint16_t end = tab[n_attr - 1].end;

	add16(kind, type)->end = end;
}

static void nus_uuid(uint8_t *out, int which)
{
	memcpy(out, nus_base, 16);
	out[12] = which;
}

static int find(uint16_t h)
{
	int i;

	for (i = 0; i < n_attr; i++)
		if (tab[i].h == h)
			return i;
	return -1;
}

static int encrypted(const struct conn *c)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(sec);

	return getsockopt(c->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) == 0 && sec.level >= BT_SECURITY_MEDIUM;
}

/*
 * An attribute's value into out (at least 32 bytes, 248 for the name); its length, or minus the ATT
 * error for a read. As bluetoothd's check_permissions(): not permitted comes before not encrypted.
 */
static int attr_value(const struct conn *c, int i, uint8_t *out)
{
	const struct attr *a = &tab[i];

	switch (a->kind) {
	case A_SVC:
		memcpy(out, a->uuid, a->ulen);
		return a->ulen;
	case A_CHRC:
		out[0] = a->props;
		out[1] = a[1].h & 0xff;
		out[2] = a[1].h >> 8;
		memcpy(out + 3, a[1].type, a[1].tlen);
		return 3 + a[1].tlen;
	case A_NAME:
		memcpy(out, dev_name, strlen(dev_name));
		return strlen(dev_name);
	case A_APPEARANCE:	/* from the class of device, as gap_appearance_read_cb() makes it */
		out[0] = dev_class & 0xff;
		out[1] = (dev_class >> 8) & 0x1f;
		return 2;
	case A_CAR:		/* no address resolution for this device in the controller */
		out[0] = 0;
		return 1;
	case A_SC_CCC:
		out[0] = c ? c->sc_ccc & 0xff : 0;
		out[1] = 0;
		return 2;
	case A_CLI_FEAT:
		out[0] = c ? c->cli_feat : 0;
		return 1;
	case A_HASH:
		memcpy(out, db_hash, 16);
		return 16;
	case A_PNP:		/* source 2 (USB), 1d6b:0246, version 5.85: bluetoothd's default Device ID */
		memcpy(out, "\x02\x6b\x1d\x46\x02\x55\x05", 7);
		return 7;
	case A_PSM:		/* bleconsole serve's flags are read and encrypt-read */
		if (c && !encrypted(c))
			return -0x0f;
		out[0] = psm & 0xff;
		out[1] = psm >> 8;
		return 2;
	case A_TX_CCC:
		out[0] = c ? c->subscribed : 0;
		out[1] = 0;
		return 2;
	}
	return -0x02;		/* Service Changed, TX, RX: read not permitted */
}

/*
 * The Database Hash: AES-CMAC with a key of zeroes over every declaration (handle, type, value),
 * from the kernel's crypto as bluetoothd takes it; without that there is no hash characteristic
 * (gatt_db_hash_support). The specification adds the CCC descriptors (handle and type), but
 * bluetoothd's gen_hash_m() skips attributes without a stored value, which its CCCs are: so do we.
 */
static int hash_table(int check_only)
{
	struct sockaddr_alg sa = { .salg_family = AF_ALG, .salg_type = "hash", .salg_name = "cmac(aes)" };
	uint8_t key[16] = { 0 }, m[40 * 24], *p = m;
	int alg = socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0), fd = -1, ok = 0, i;

	for (i = 0; i < n_attr && !check_only; i++) {
		const struct attr *a = &tab[i];

		if (a->kind != A_SVC && a->kind != A_CHRC)
			continue;
		*p++ = a->h & 0xff;
		*p++ = a->h >> 8;
		*p++ = a->type[0];
		*p++ = a->type[1];
		p += attr_value(NULL, i, p);
	}
	if (alg >= 0 && bind(alg, (struct sockaddr *)&sa, sizeof(sa)) == 0 &&
	    setsockopt(alg, SOL_ALG, ALG_SET_KEY, key, sizeof(key)) == 0 && (fd = accept4(alg, NULL, NULL, SOCK_CLOEXEC)) >= 0)
		ok = check_only || (send(fd, m, p - m, 0) == p - m && read(fd, db_hash, 16) == 16);
	if (fd >= 0)
		close(fd);
	if (alg >= 0)
		close(alg);
	return ok;
}

static void build_table(void)
{
	static const uint8_t gap[2] = { 0x00, 0x18 }, gatt[2] = { 0x01, 0x18 }, dis[2] = { 0x0a, 0x18 };

	next_h = 1;
	service(gap, 2, ll_privacy ? 7 : 5, 1);
	chrc16(A_NAME, 0x2a00, 0x02);
	chrc16(A_APPEARANCE, 0x2a01, 0x02);
	if (ll_privacy)
		chrc16(A_CAR, 0x2aa6, 0x02);
	service(gatt, 2, 10, 0);
	chrc16(A_SC, 0x2a05, 0x20);
	h_sc = tab[n_attr - 1].h;
	descriptor(A_SC_CCC, 0x2902);
	chrc16(A_CLI_FEAT, 0x2b29, 0x0a);
	if (hash_table(1))
		chrc16(A_HASH, 0x2b2a, 0x02);
	else
		logmsg("no cmac(aes) from the kernel: no Database Hash");
	service(dis, 2, 3, 0);
	chrc16(A_PNP, 0x2a50, 0x02);
	hash_table(0);
}

/* bleconsole serve's service, added to the table */
static void nus_table(void)
{
	uint8_t u[16];
	unsigned h = 0;
	FILE *f;

	nus_at = n_attr;
	/* where bluetoothd put bleconsole serve's service on this box: it counts up at every registration */
	f = fopen(HANDLE_FILE, "re");
	if (f) {
		if (fscanf(f, "%u", &h) != 1 || h > 0xff00)
			h = 0;
		fclose(f);
	}
	nus_uuid(u, 1);
	service(u, 16, psm ? 8 : 6, h);
	if (psm)
		chrc(A_PSM, psm_uuid, 16, 0x02);
	nus_uuid(u, 3);
	chrc(A_TX, u, 16, 0x10);
	h_tx = tab[n_attr - 1].h;
	descriptor(A_TX_CCC, 0x2902);
	nus_uuid(u, 2);
	chrc(A_RX, u, 16, 0x0c);
	hash_table(0);
}

static void att_error(struct conn *c, uint8_t op, uint16_t h, uint8_t code)
{
	uint8_t e[5] = { 0x01, op, h & 0xff, h >> 8, code };

	if (write(c->fd, e, 5) < 0) { }
}

/* Is there a key for this device from an LE pairing? An encrypted link alone doesn't say so. */
#define bonded(peer)	has_keys(peer, 1)

/* A process for one session on fd, over the L2CAP socket link_fd; the caller closes its copy. */
static pid_t run_session(int fd, int link_fd, const char *peer, int others)
{
	char link[128];
	bdaddr_t pa;
	sigset_t block;
	pid_t pid = fork();
	int i;

	if (pid != 0)
		return pid;
	str2ba(peer, &pa);
	link_describe(link, sizeof(link), storage, hci_index, &adapter, &pa, -1, link_fd);
	sigemptyset(&block);
	sigaddset(&block, SIGCHLD);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGHUP);
	sigaddset(&block, SIGINT);
	sigprocmask(SIG_BLOCK, &block, NULL);
	for (i = 3; i < 1024; i++)	/* this process is the session only: none of the daemon's sockets */
		if (i != fd)
			close(i);
	session(fd, peer, link, command, others);
}

static int open_sessions(void)
{
	int n = n_chan, i;

	for (i = 0; i < MAX_CONNS; i++)
		n += conns[i].sess >= 0;
	return n;
}

static void start_session(struct conn *c)
{
	int sp[2];

	if (c->sess >= 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0)
		return;
	c->pid = run_session(sp[0], c->fd, c->peer, open_sessions());
	close(sp[0]);
	c->sess = sp[1];
	logmsg("%s: session started (packets of %u)", c->peer, c->mtu - 3);
}

static void drop(struct conn *c, const char *why)
{
	logmsg("%s: %s", c->peer, why);
	/* a bonded device's Service Changed subscription outlives the connection (att_disconnected()) */
	if (c->sc_ccc && c->sc_ccc != c->sc_stored && bonded(c->peer))
		info_set_num(c->peer, "ServiceChanged", CCC_KEY(c), c->sc_ccc);
	if (c->pid > 0)
		kill(c->pid, SIGTERM);
	if (c->sess >= 0)
		close(c->sess);
	close(c->fd);
	c->fd = c->sess = -1;
	c->pid = 0;
}

/*
 * bluetoothd, when it starts, owes every bonded device that subscribed to Service Changed an
 * indication for the whole table, and sends it when the device next connects
 * (btd_gatt_database_restore_svc_chng_ccc). That is what makes a client look again after the
 * daemon changed, and so also after bluetoothd and this took over from each other.
 */
static struct { char peer[18]; uint8_t bredr; } told[2 * MAX_KEYS];
static int n_told;

static void att_connected(struct conn *c)
{
	char v[16];
	int i;

	if (info_get(c->peer, "ServiceChanged", CCC_KEY(c), v, sizeof(v)) == 0)
		c->sc_ccc = c->sc_stored = atoi(v);
	for (i = 0; i < n_told; i++)
		if (!strcmp(told[i].peer, c->peer) && told[i].bredr == c->bredr)
			return;
	if (c->sc_ccc & 2) {
		uint8_t ind[7] = { 0x1d, h_sc & 0xff, h_sc >> 8, 0x01, 0x00, 0xff, 0xff };

		if (write(c->fd, ind, 7) < 0) { }
	}
	if (n_told < 2 * MAX_KEYS) {
		snprintf(told[n_told].peer, 18, "%s", c->peer);
		told[n_told++].bredr = c->bredr;
	}
}

static void att_pdu(struct conn *c, const uint8_t *p, ssize_t n)
{
	uint8_t rsp[ATT_MTU_MAX], v[256];
	uint16_t start = n >= 3 ? p[1] | p[2] << 8 : 0, end = n >= 5 ? p[3] | p[4] << 8 : 0;
	int i, len = 0, size = 0, vl, at = find(start), off;	/* at: for a read or write, the attribute */
	const struct attr *a;

	switch (p[0]) {
	case 0x1d:	/* an indication of the client's own (its Service Changed): confirm it */
		rsp[0] = 0x1e;
		if (write(c->fd, rsp, 1) < 0) { }
		return;
	case 0x02:	/* MTU: bluetoothd's is 517 */
		c->mtu = start < 23 ? 23 : start > ATT_MTU_MAX ? ATT_MTU_MAX : start;
		rsp[0] = 0x03; rsp[1] = ATT_MTU_MAX & 0xff; rsp[2] = ATT_MTU_MAX >> 8;
		len = 3;
		break;
	case 0x10:	/* Read By Group Type: the primary services */
		if (n != 7 || p[5] != 0x00 || p[6] != 0x28) {
			att_error(c, p[0], start, 0x10);
			return;
		}
		rsp[0] = 0x11;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end || a->kind != A_SVC)
				continue;
			if ((size && size != a->ulen) || len + 4 + a->ulen > c->mtu)
				break;
			size = a->ulen;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			rsp[len + 2] = a->end & 0xff; rsp[len + 3] = a->end >> 8;
			memcpy(rsp + len + 4, a->uuid, a->ulen);
			len += 4 + a->ulen;
		}
		rsp[1] = 4 + size;
		break;
	case 0x08:	/* Read By Type: characteristics, or a value by its type (the name) */
		rsp[0] = 0x09;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end || a->tlen != n - 5 || memcmp(a->type, p + 5, a->tlen))
				continue;
			vl = attr_value(c, i, v);
			if (vl < 0 && !size) {		/* the first one can't be read: that is the answer */
				att_error(c, p[0], a->h, -vl);
				return;
			}
			if (vl > c->mtu - 4)
				vl = c->mtu - 4;
			if (vl < 0 || (size && size != vl) || len + 2 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			memcpy(rsp + len + 2, v, vl);
			len += 2 + vl;
		}
		rsp[1] = 2 + size;
		break;
	case 0x04:	/* Find Information: handles and their types */
		rsp[0] = 0x05;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end)
				continue;
			if ((size && size != a->tlen) || len + 2 + a->tlen > c->mtu)
				break;
			size = a->tlen;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			memcpy(rsp + len + 2, a->type, a->tlen);
			len += 2 + a->tlen;
		}
		rsp[1] = size == 2 ? 1 : 2;
		break;
	case 0x0a:	/* Read */
	case 0x0c:	/* Read Blob: from an offset */
		off = p[0] == 0x0c && n >= 5 ? end : 0;
		vl = at < 0 ? -0x01 : attr_value(c, at, v);
		if (vl >= 0 && off > vl)
			vl = -0x07;
		if (vl < 0) {
			att_error(c, p[0], start, -vl);
			return;
		}
		vl = vl - off > c->mtu - 1 ? c->mtu - 1 : vl - off;
		rsp[0] = p[0] + 1;
		memcpy(rsp + 1, v + off, vl);
		len = 1 + vl;
		size = 1;
		break;
	case 0x12:	/* Write Request */
	case 0x52:	/* Write Command */
		a = at < 0 ? NULL : &tab[at];
		vl = !a ? 0x01 : 0;
		if (a && a->kind != A_SC_CCC && a->kind != A_CLI_FEAT && a->kind != A_TX_CCC && a->kind != A_RX)
			vl = 0x03;
		/* bleconsole serve's flags: encrypt-notify, encrypt-write */
		else if (a && (a->kind == A_TX_CCC || a->kind == A_RX) && !encrypted(c))
			vl = 0x0f;	/* insufficient encryption: the client pairs, or encrypts */
		else if (a && a->kind != A_RX && n < 4)
			vl = 0x0d;
		/* a client never takes back a feature it has claimed (cli_feat_write_cb) */
		else if (a && a->kind == A_CLI_FEAT && (c->cli_feat & ~p[3] & 0x07))
			vl = 0x13;
		if (vl) {
			if (p[0] == 0x12)
				att_error(c, p[0], start, vl);
			return;
		}
		if (a->kind == A_SC_CCC) {
			c->sc_ccc = p[3];
		} else if (a->kind == A_CLI_FEAT) {
			c->cli_feat |= p[3] & 0x07;
		} else if (a->kind == A_TX_CCC) {
			c->subscribed = p[3] & 1;
			if (c->subscribed && !bonded(c->peer)) {
				logmsg("%s: refused: not paired with this adapter (no stored key)", c->peer);
				drop(c, "disconnected");
				return;
			}
			if (c->subscribed)
				start_session(c);
		} else if (c->sess >= 0 && n > 3 && write(c->sess, p + 3, n - 3) < 0) {
		}
		if (p[0] == 0x52)
			return;
		rsp[0] = 0x13;
		len = 1;
		size = 1;
		break;
	case 0x1e:	/* a confirmation */
		return;
	default:
		if (!(p[0] & 0x40))
			att_error(c, p[0], start, 0x06);
		return;
	}
	if (!size && p[0] != 0x02) {
		att_error(c, p[0], start, 0x0a);	/* nothing of the kind in that range */
		return;
	}
	if (write(c->fd, rsp, len) < 0)
		drop(c, "ATT channel closed");
}

/*
 * ---- SDP ----
 *
 * bluetoothd's SDP server (BlueZ src/sdpd-*.c), cut down to what a console box has:
 *   0x00000000  the server itself: class 0x1000, version 1.0, database state (register_server_service)
 *   0x00000001  the public browse group (register_public_browse_group)
 *   0x00010000  Device ID: PnP 1.03, 1d6b:0246 version 5.85, source USB (register_device_id, main.c)
 *   then one record per GATT service, ATT over L2CAP PSM 31 with its handles (gatt-database.c
 *   record_new, database_add_record), then what is registered on the local socket, /run/sdp
 *   (bluetoothd --compat): btconsole serve's Serial Port record, which lives as long as its connection.
 * A search matches a record that holds every UUID of the pattern anywhere in it (sdp_match_uuid);
 * attributes go out in id order, cut to what the request and the channel's MTU allow, with
 * bluetoothd's 8-byte continuation state (sdp_cont_state_t: timestamp, bytes sent).
 * No audio, HID or network records: minigatt offers none of those.
 */
#define SOL_L2CAP		6
#define L2CAP_OPTIONS		1
#define MAX_RECS		16

struct l2cap_options { uint16_t omtu, imtu, flush_to; uint8_t mode, fcs, max_tx; uint16_t txwin_size; };

struct rec {
	uint32_t handle;
	int owner;		/* the /run/sdp connection that registered it, or -1 */
	uint16_t len;
	uint8_t data[600];	/* (attribute id, value) pairs in id order, without the outer sequence */
};

static struct rec recs[MAX_RECS];
static int n_recs;
static uint32_t next_rec = 0x10000, db_state;

/* Writing data elements */
static uint8_t *de_u16(uint8_t *p, unsigned v) { *p++ = 0x09; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_u32(uint8_t *p, uint32_t v) { *p++ = 0x0a; *p++ = v >> 24; *p++ = v >> 16; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_uuid16(uint8_t *p, unsigned v) { *p++ = 0x19; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_bool(uint8_t *p, int v) { *p++ = 0x28; *p++ = !!v; return p; }
static uint8_t *de_text(uint8_t *p, const char *t) { size_t n = strlen(t); *p++ = 0x25; *p++ = n; memcpy(p, t, n); return p + n; }
static uint8_t *de_seq(uint8_t *p) { *p = 0x35; return p + 2; }		/* its length is set by de_end */
static uint8_t *de_end(uint8_t *seq, uint8_t *p) { seq[-1] = p - seq; return p; }
#define ATTR(p, id)	de_u16(p, id)

/* The length of the data element at p, header included, or 0 if it doesn't fit in n bytes. */
static size_t de_size(const uint8_t *p, size_t n)
{
	unsigned type, sz;
	size_t h = 1, len;

	if (!n)
		return 0;	/* before p[0]: there may be no byte there */
	type = p[0] >> 3;
	sz = p[0] & 7;
	if (type == 0)
		len = 0;
	else if (sz < 5)
		len = (type == 1 || type == 2 || type == 3 || type == 5) ? 1u << sz : 0;
	else if (sz == 5 && n >= 2)
		len = p[1], h = 2;
	else if (sz == 6 && n >= 3)
		len = p[1] << 8 | p[2], h = 3;
	else if (sz == 7 && n >= 5)
		len = (size_t)p[1] << 24 | p[2] << 16 | p[3] << 8 | p[4], h = 5;
	else
		return 0;
	if (type == 0 && sz)
		return 0;
	return h + len <= n ? h + len : 0;
}

static size_t de_hdr(const uint8_t *p)
{
	unsigned sz = p[0] & 7;

	return sz == 5 ? 2 : sz == 6 ? 3 : sz == 7 ? 5 : 1;
}

/* A UUID data element as 128 bits (the Bluetooth base for 16 and 32), into u; 0 if it isn't one. */
static int de_uuid(const uint8_t *p, size_t n, uint8_t u[16])
{
	static const uint8_t base[16] = { 0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb };

	memcpy(u, base, 16);
	if (p[0] == 0x19 && n >= 3)
		memcpy(u + 2, p + 1, 2);
	else if (p[0] == 0x1a && n >= 5)
		memcpy(u, p + 1, 4);
	else if (p[0] == 0x1c && n >= 17)
		memcpy(u, p + 1, 16);
	else
		return 0;
	return 1;
}

/* Does the element at p (of n bytes) hold UUID u anywhere? */
static int de_has_uuid(const uint8_t *p, size_t n, const uint8_t u[16])
{
	uint8_t v[16];
	size_t len, h;

	while (n && (len = de_size(p, n))) {
		if (de_uuid(p, len, v) && !memcmp(u, v, 16))
			return 1;
		if ((p[0] >> 3) == 6 || (p[0] >> 3) == 7) {	/* sequence, alternative */
			h = de_hdr(p);
			if (de_has_uuid(p + h, len - h, u))
				return 1;
		}
		p += len;
		n -= len;
	}
	return 0;
}

static void add_rec(uint32_t handle, int owner, const uint8_t *data, size_t len)
{
	struct rec *r;

	if (n_recs == MAX_RECS || len + 8 > sizeof(r->data))
		return;
	r = &recs[n_recs++];
	r->handle = handle;
	r->owner = owner;
	/* attribute 0, its handle, first: the record handle the server gave it */
	de_u32(ATTR(r->data, 0x0000), handle);
	memcpy(r->data + 8, data, len);
	r->len = 8 + len;
	db_state = time(NULL);
}

/* The records of an owner (a /run/sdp connection, or -2: bleconsole serve's), or the one with handle h. */
static int drop_recs(int owner, uint32_t h)
{
	int k, n = 0;

	for (k = 0; k < n_recs; )
		if (recs[k].owner == owner && (!h || recs[k].handle == h)) {
			if (owner >= 0)
				logmsg("SDP: record 0x%05x removed", recs[k].handle);
			recs[k] = recs[--n_recs];
			db_state = time(NULL);
			n++;
		} else {
			k++;
		}
	return n;
}

static uint32_t gatt_record(uint16_t start, uint16_t end, const uint8_t *uuid, int ulen, const char *name, int owner)
{
	uint8_t d[200], *p = d, *s, *t;

	s = de_seq(ATTR(p, 0x0001));
	if (ulen == 2) {
		p = de_uuid16(s, uuid[0] | uuid[1] << 8);
	} else {
		int i;

		p = s;
		*p++ = 0x1c;
		for (i = 15; i >= 0; i--)	/* SDP is big-endian, ATT little-endian */
			*p++ = uuid[i];
	}
	p = de_end(s, p);
	s = de_seq(ATTR(p, 0x0004));
	t = de_seq(s);
	p = de_end(t, de_u16(de_uuid16(t, 0x0100), 0x001f));	/* L2CAP, PSM 31 */
	t = de_seq(p);
	p = de_end(t, de_u16(de_u16(de_uuid16(t, 0x0007), start), end));	/* ATT, its handles */
	p = de_end(s, p);
	s = de_seq(ATTR(p, 0x0005));
	p = de_end(s, de_uuid16(s, 0x1002));
	if (ulen == 2 && uuid[0] == 0x00 && uuid[1] == 0x18) {	/* only on GAP */
		p = de_text(ATTR(p, 0x000a), "http://www.bluez.org/");
		p = de_text(ATTR(p, 0x000b), "http://www.bluez.org/");
		p = de_text(ATTR(p, 0x000c), "http://www.bluez.org/");
	}
	if (name) {	/* bluetoothd names the services it knows (bt_uuid16_to_str) */
		p = de_text(ATTR(p, 0x0100), name);
		p = de_text(ATTR(p, 0x0102), "BlueZ");
	}
	add_rec(next_rec, owner, d, p - d);
	return next_rec++;
}

static void sdp_records(void)
{
	uint8_t d[200], *p, *s;
	int i;

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1000));
	s = de_seq(ATTR(p, 0x0200));
	p = de_end(s, de_u16(s, 0x0100));
	add_rec(0, -1, d, p - d);	/* 0x0201, the database state, is added when it is asked for */

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1001));
	p = de_uuid16(ATTR(p, 0x0200), 0x1002);
	add_rec(1, -1, d, p - d);

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1200));
	s = de_seq(ATTR(p, 0x0005));
	p = de_end(s, de_uuid16(s, 0x1002));
	s = de_seq(ATTR(p, 0x0009));
	{
		uint8_t *t = de_seq(s);

		p = de_end(s, de_end(t, de_u16(de_uuid16(t, 0x1200), 0x0103)));
	}
	p = de_u16(ATTR(p, 0x0200), 0x0103);
	p = de_u16(ATTR(p, 0x0201), 0x1d6b);
	p = de_u16(ATTR(p, 0x0202), 0x0246);
	p = de_u16(ATTR(p, 0x0203), 0x0555);
	p = de_bool(ATTR(p, 0x0204), 1);
	p = de_u16(ATTR(p, 0x0205), 0x0002);
	add_rec(next_rec++, -1, d, p - d);

	for (i = 0; i < (nus_at ? nus_at : n_attr); i++) {
		const struct attr *a = &tab[i];
		const char *name = NULL;

		if (a->kind != A_SVC)
			continue;
		if (a->ulen == 2)
			name = a->uuid[0] == 0x00 ? "Generic Access Profile" : a->uuid[0] == 0x01 ? "Generic Attribute Profile" :
			       "Device Information";
		gatt_record(a->h, a->end, a->uuid, a->ulen, name, -1);
	}
}

/* The record's attributes the list asks for (ids and id ranges), as (id, value) pairs into out. */
static int select_attrs(const struct rec *r, const uint8_t *list, size_t ln, uint8_t *out, size_t max)
{
	uint8_t state[8];
	size_t n = 0, i, len, vlen;
	const uint8_t *p;

	for (p = r->data; p < r->data + r->len; p += 3 + vlen) {
		unsigned id = p[1] << 8 | p[2];
		int want = 0;

		vlen = de_size(p + 3, r->data + r->len - p - 3);
		for (i = 0; i < ln && (len = de_size(list + i, ln - i)); i += len) {
			if (list[i] == 0x09 && len == 3)
				want |= id == (unsigned)(list[i + 1] << 8 | list[i + 2]);
			else if (list[i] == 0x0a && len == 5)
				want |= id >= (unsigned)(list[i + 1] << 8 | list[i + 2]) && id <= (unsigned)(list[i + 3] << 8 | list[i + 4]);
			else
				return -1;
		}
		if (want && n + 3 + vlen <= max) {
			memcpy(out + n, p, 3 + vlen);
			n += 3 + vlen;
		}
		/* the server's database state goes right after its version list (0x0200) */
		if (want && r->handle == 0 && id == 0x0200 && n + 8 <= max) {
			for (i = 0; i < ln && (len = de_size(list + i, ln - i)); i += len)
				if ((list[i] == 0x09 && (list[i + 1] << 8 | list[i + 2]) == 0x0201) ||
				    (list[i] == 0x0a && (list[i + 1] << 8 | list[i + 2]) <= 0x0201 && (list[i + 3] << 8 | list[i + 4]) >= 0x0201))
					break;
			if (i < ln) {
				de_u32(ATTR(state, 0x0201), db_state);
				memcpy(out + n, state, 8);
				n += 8;
			}
		}
	}
	return n;
}

/* A search pattern, a sequence of UUIDs: does the record have them all? -1: not a pattern. */
static int matches(const struct rec *r, const uint8_t *pat, size_t n)
{
	uint8_t u[16];
	size_t i, len;

	for (i = 0; i < n && (len = de_size(pat + i, n - i)); i += len) {
		if (!de_uuid(pat + i, len, u))
			return -1;
		if (!de_has_uuid(r->data, r->len, u))
			return 0;
	}
	return 1;
}

static size_t sdp_error(uint8_t *rsp, unsigned code)
{
	rsp[0] = 0x01;
	rsp[5] = code >> 8;
	rsp[6] = code;
	return 2;
}

/*
 * A sequence around the m bytes at at + 3: with a one-byte length where it fits, as bluetoothd's
 * sdp_gen_pdu() writes them, else two. Its whole size.
 */
static size_t seq_wrap(uint8_t *at, size_t m)
{
	if (m < 256) {
		memmove(at + 2, at + 3, m);
		at[0] = 0x35;
		at[1] = m;
		return 2 + m;
	}
	at[0] = 0x36;
	at[1] = m >> 8;
	at[2] = m;
	return 3 + m;
}

/* bluetoothd's continuation state after o: 8 bytes, the timestamp and how far we got; its end. */
static uint8_t *cont_state(uint8_t *o, uint32_t ts, unsigned sent)
{
	memset(o, 0, 9);
	o[0] = 8;
	o[1] = ts; o[2] = ts >> 8; o[3] = ts >> 16; o[4] = ts >> 24;
	o[5] = sent & 0xff;
	o[6] = sent >> 8;
	return o + 9;
}

/* One request; the response's parameters into rsp + 5, their length returned. */
static size_t sdp_request(int fd, uint16_t mtu, const uint8_t *req, size_t n, uint8_t *rsp)
{
	static uint8_t whole[4096];
	size_t plen = n >= 5 ? (size_t)(req[3] << 8 | req[4]) : 0, i, pl = 0, al = 0, len, total = 0, off = 0, max;
	const uint8_t *p = req + 5, *end = req + 5 + plen, *pat = NULL, *attrs = NULL;
	uint32_t handle = 0;
	unsigned maxv = 0;
	int k, m;

	if (n < 5 || 5 + plen != n)
		return sdp_error(rsp, 0x0004);	/* invalid PDU size */
	switch (req[0]) {
	case 0x75: {	/* register, on the local socket: flags, [address], the record */
		const uint8_t *r;

		if (plen < 1 || plen < 1 + ((p[0] & 0x02) ? 6u : 0u))
			return sdp_error(rsp, 0x0004);
		r = p + 1 + ((p[0] & 0x02) ? 6 : 0);
		if (!(len = de_size(r, end - r)) || (r[0] != 0x35 && r[0] != 0x36))
			return sdp_error(rsp, 0x0003);
		/* the record's own handle (attribute 0), if it has one, is replaced by ours */
		for (i = de_hdr(r); i + 3 < len && r[i] == 0x09; i += 3 + de_size(r + i + 3, len - i - 3))
			if (!(r[i + 1] | r[i + 2]))
				break;
		if (i + 3 < len && r[i] == 0x09 && !(r[i + 1] | r[i + 2])) {
			memmove(whole, r + de_hdr(r), i - de_hdr(r));
			k = i + 3 + de_size(r + i + 3, len - i - 3);
			memcpy(whole + i - de_hdr(r), r + k, len - k);
			add_rec(next_rec, fd, whole, len - de_hdr(r) - (k - i));
		} else {
			add_rec(next_rec, fd, r + de_hdr(r), len - de_hdr(r));
		}
		rsp[0] = 0x76;
		rsp[5] = next_rec >> 24; rsp[6] = next_rec >> 16; rsp[7] = next_rec >> 8; rsp[8] = next_rec;
		logmsg("SDP: record 0x%05x registered", next_rec);
		next_rec++;
		return 4;
	}
	case 0x79:	/* remove, on the local socket */
		handle = plen >= 4 ? (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3] : 0;
		rsp[0] = 0x80;
		rsp[5] = 0;
		rsp[6] = handle && drop_recs(fd, handle) ? 0 : 0x02;
		return 2;
	case 0x02:	/* ServiceSearch: pattern, maximum count, continuation */
	case 0x06:	/* ServiceSearchAttribute: pattern, maximum bytes, attribute list, continuation */
		pat = p;
		if (!(pl = de_size(p, end - p)) || p[0] != 0x35 || end - p < (ptrdiff_t)pl + 2)
			return sdp_error(rsp, 0x0003);
		maxv = p[pl] << 8 | p[pl + 1];
		p += pl + 2;
		break;
	case 0x04:	/* ServiceAttribute: handle, maximum bytes, attribute list, continuation */
		if (plen < 7)
			return sdp_error(rsp, 0x0003);
		handle = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
		maxv = p[4] << 8 | p[5];
		p += 6;
		break;
	default:
		return sdp_error(rsp, 0x0003);
	}
	if (req[0] != 0x02) {
		attrs = p;
		if (p >= end || !(al = de_size(p, end - p)) || p[0] != 0x35)
			return sdp_error(rsp, 0x0003);
		p += al;
		if (maxv < 7)
			return sdp_error(rsp, 0x0003);
	}
	/* the continuation state: what we sent, as bytes (attributes) or records (a search) */
	if (p >= end || p + 1 + p[0] != end || (p[0] && p[0] != 8))
		return sdp_error(rsp, p >= end ? 0x0003 : 0x0005);
	if (p[0])
		off = p[5] | p[6] << 8;

	if (req[0] == 0x02) {
		uint8_t *o = rsp + 9;
		unsigned found = 0, sent = 0, room = (mtu - 5 - 4 - 9) / 4;

		for (k = 0; k < n_recs; k++) {
			if ((m = matches(&recs[k], pat + 2, pl - 2)) < 0)
				return sdp_error(rsp, 0x0003);
			if (!m || found == maxv)
				continue;
			if (found++ >= off && sent < room) {
				o[0] = recs[k].handle >> 24; o[1] = recs[k].handle >> 16; o[2] = recs[k].handle >> 8; o[3] = recs[k].handle;
				o += 4;
				sent++;
			}
		}
		rsp[0] = 0x03;
		rsp[5] = found >> 8; rsp[6] = found;
		rsp[7] = sent >> 8; rsp[8] = sent;
		if (off + sent < found)
			o = cont_state(o, 0, off + sent);
		else
			*o++ = 0;
		return o - (rsp + 5);
	}
	/* all of the answer, then the part of it that goes in this response */
	if (req[0] == 0x04) {
		for (k = 0; k < n_recs && recs[k].handle != handle; k++)
			;
		if (k == n_recs)
			return sdp_error(rsp, 0x0002);	/* invalid record handle */
		if ((m = select_attrs(&recs[k], attrs + de_hdr(attrs), al - de_hdr(attrs), whole + 3, sizeof(whole) - 3)) < 0)
			return sdp_error(rsp, 0x0003);
		total = seq_wrap(whole, m);
	} else {
		total = 3;
		for (k = 0; k < n_recs; k++) {
			if ((m = matches(&recs[k], pat + 2, pl - 2)) < 0)
				return sdp_error(rsp, 0x0003);
			if (!m || total + 3 > sizeof(whole))
				continue;
			m = select_attrs(&recs[k], attrs + de_hdr(attrs), al - de_hdr(attrs), whole + total + 3,
					 sizeof(whole) - total - 3);
			if (m < 0)
				return sdp_error(rsp, 0x0003);
			if (!m)
				continue;	/* bluetoothd leaves out a record with none of the attributes */
			total += seq_wrap(whole + total, m);
		}
		total = seq_wrap(whole, total - 3);
	}
	if (off > total)
		return sdp_error(rsp, 0x0005);
	max = mtu - 5 - 4 - 9 - 2;	/* as service_attr_req(): header, handle, continuation, count */
	if (max > maxv)
		max = maxv;
	len = total - off > max ? max : total - off;
	rsp[0] = req[0] + 1;
	rsp[5] = len >> 8; rsp[6] = len;
	memcpy(rsp + 7, whole + off, len);
	i = 7 + len;
	if (off + len < total)
		return cont_state(rsp + i, db_state, off + len) - (rsp + 5);
	rsp[i++] = 0;
	return i - 5;
}

/* A request on a connection; 0, or -1 when it closed. */
static int sdp_client(int c)
{
	uint8_t req[1024], rsp[1100];
	ssize_t n = read(sdp_clients[c].fd, req, sizeof(req));
	size_t len;

	if (n <= 0) {
		drop_recs(sdp_clients[c].fd, 0);	/* a local client's records go with it (sdp_svcdb_collect_all) */
		close(sdp_clients[c].fd);
		sdp_clients[c].fd = -1;
		return -1;
	}
	memset(rsp, 0, 16);
	if (!sdp_clients[c].local && n >= 1 && (req[0] == 0x75 || req[0] == 0x79))
		len = sdp_error(rsp, 0x0003);		/* registering is for the local socket only */
	else
		len = sdp_request(sdp_clients[c].fd, sdp_clients[c].mtu, req, n, rsp);
	rsp[1] = n >= 3 ? req[1] : 0;
	rsp[2] = n >= 3 ? req[2] : 0;
	rsp[3] = len >> 8;
	rsp[4] = len;
	if (write(sdp_clients[c].fd, rsp, 5 + len) < 0) { }
	return 0;
}

static void sdp_accept(int lfd, int local)
{
	struct l2cap_options o = { .omtu = 672 };
	socklen_t ol = sizeof(o);
	int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC), c;

	if (fd < 0)
		return;
	for (c = 0; c < MAX_SDP_CLIENTS && sdp_clients[c].fd >= 0; c++)
		;
	if (c == MAX_SDP_CLIENTS) {
		close(fd);
		return;
	}
	if (local || getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) < 0 || o.omtu < 48)
		o.omtu = local ? 1024 : 672;
	if (o.omtu > 1024)
		o.omtu = 1024;
	sdp_clients[c].fd = fd;
	sdp_clients[c].local = local;
	sdp_clients[c].mtu = o.omtu;
}

static int sdp_listen(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(1), .l2_bdaddr = adapter };
	struct sockaddr_un un = { .sun_family = AF_UNIX, .sun_path = "/run/sdp" };
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP), c;

	for (c = 0; c < MAX_SDP_CLIENTS; c++)
		sdp_clients[c].fd = -1;
	/* the local socket, as bluetoothd --compat has it: for btconsole serve's record */
	sdp_unix = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	unlink(un.sun_path);
	if (sdp_unix < 0 || bind(sdp_unix, (struct sockaddr *)&un, sizeof(un)) < 0 || listen(sdp_unix, 4) < 0) {
		logmsg("SDP: %s: %s", un.sun_path, strerror(errno));
		if (sdp_unix >= 0)
			close(sdp_unix);
		sdp_unix = -1;
	} else {
		chmod(un.sun_path, 0660);
	}
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
		logmsg("SDP: %s", strerror(errno));
		return -1;
	}
	return fd;
}

/*
 * ---- what isn't offered ----
 *
 * bluetoothd, asked for a profile it has but won't authorise for this device (no agent, not
 * trusted), leaves the request pending and then refuses it (src/profile.c ext_auth(),
 * profiles/audio/{avctp,a2dp}.c auth_cb()). In the capture: RFCOMM channel 7 got no answer for 207
 * ms, then DM; PSM 23 and 25 got "pending, authorisation pending", then "refused, security block".
 * Meanwhile channel 22 opened. A Mac that remembers the box's audio services asks for them first,
 * and drops the whole link if one is refused at once (the kernel's answer when nobody listens),
 * or before it has asked for what it came for: it asks about 250 ms apart and opens channel 22
 * last, while the others are still pending. bluetoothd's refusals came when it got round to its
 * queued authorisations, all at once and after channel 22 was open, not after a fixed time. A
 * second outlasts the Mac's round (tested: 200 ms doesn't, and the Mac gives up).
 * Deferred setup gives bluetoothd's answers: the kernel says "pending" itself, and closing the
 * socket before accepting it sends DM. Held: the channels of BlueZ's own profile table
 * (src/profile.c *_DEFAULT_CHANNEL); one that something else has bound already is left to it.
 */
#define BT_DEFER_SETUP		7
#define HOLD_MS			1000

static const uint8_t held_channels[] = { 1, 3, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17 };
/*
 * Not held: AVCTP (23) and AVDTP (25). bluetoothd answers them "pending", then "security block",
 * but a Mac held there for a second never opened channel 22, while one turned away at once ("PSM
 * not supported", as on a box whose bluetoothd has no audio) went straight on to it.
 */

static void hold_listen(void)
{
	int defer = 1, fd;
	size_t i;

	for (i = 0; i < MAX_HELD; i++)
		held[i].fd = -1;
	for (i = 0; i < sizeof(held_channels) && n_holds < MAX_HOLDS; i++) {
		struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_bdaddr = adapter, .rc_channel = held_channels[i] };

		fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
		if (fd < 0)
			continue;
		if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
		    setsockopt(fd, SOL_BLUETOOTH, BT_DEFER_SETUP, &defer, sizeof(defer)) < 0 || listen(fd, 4) < 0) {
			close(fd);
			continue;
		}
		holds[n_holds].fd = fd;
		holds[n_holds++].channel = held_channels[i];
	}
}

static void hold_accept(int i)
{
	int fd = accept4(holds[i].fd, NULL, NULL, SOCK_CLOEXEC), k;

	if (fd < 0)
		return;
	for (k = 0; k < MAX_HELD && held[k].fd >= 0; k++)
		;
	if (k == MAX_HELD) {
		close(fd);
		return;
	}
	logmsg("RFCOMM channel %u: held, refused in %d ms, as bluetoothd does", holds[i].channel, HOLD_MS);
	held[k].fd = fd;
	held[k].until = now_ms() + HOLD_MS;
}

/* Close what has been held long enough: the kernel refuses it. */
static void hold_expire(void)
{
	long now = now_ms();
	int k;

	for (k = 0; k < MAX_HELD; k++)
		if (held[k].fd >= 0 && now >= held[k].until) {
			close(held[k].fd);
			held[k].fd = -1;
		}
}

static int hold_timeout(void)
{
	long now = now_ms(), t = -1;
	int k;

	for (k = 0; k < MAX_HELD; k++)
		if (held[k].fd >= 0 && (t < 0 || held[k].until - now < t))
			t = held[k].until > now ? held[k].until - now : 0;
	return t;
}

/* bleconsole serve's L2CAP channel, which its own clients open instead of subscribing. */
static int chan_listen(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(psm), .l2_bdaddr = adapter,
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_L2CAP);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 || listen(fd, 4) < 0) {
		logmsg("L2CAP channel on PSM 0x%02x: %s: the GATT service only", psm, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

static void chan_accept(void)
{
	struct sockaddr_l2 peer;
	socklen_t len = sizeof(peer);
	int c = accept4(chan_fd, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC), i;
	char who[18];

	if (c < 0)
		return;
	ba2str(&peer.l2_bdaddr, who);
	if (!bonded(who)) {
		logmsg("%s: refused: not paired with this adapter (no stored key)", who);
	} else if (n_chan == MAX_CHAN) {
		logmsg("%s: refused: %d sessions open already", who, n_chan);
	} else {
		for (i = 0; chans[i]; i++)
			;
		chans[i] = run_session(c, c, who, open_sessions());
		n_chan += chans[i] > 0;
		logmsg("%s: connected on the L2CAP channel", who);
	}
	close(c);
}

/*
 * The ATT channel on LE, or ATT over classic on PSM 31, as bluetoothd's btd_gatt_database_new()
 * listens: security medium, MTU 517. Over classic the L2CAP MTU is the ATT MTU, with no exchange
 * (shared/att.c). Classic is no reason not to start: -1 then, and the kernel refuses PSM 31.
 */
static int att_listen(int bredr)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = adapter };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	struct l2cap_options o;
	socklen_t ol = sizeof(o);
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);

	if (bredr) {
		a.l2_psm = htole16(31);
		a.l2_bdaddr_type = BDADDR_BREDR;
	} else {
		a.l2_cid = htole16(4);
		a.l2_bdaddr_type = BDADDR_LE_PUBLIC;
	}
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    (bredr && (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
		       getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) < 0 ||
		       (o.imtu = o.omtu = ATT_MTU_MAX, setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, sizeof(o))) < 0)) ||
	    listen(fd, 4) < 0) {
		logmsg("ATT %s: %s", bredr ? "over classic (PSM 31)" : "channel", strerror(errno));
		if (bredr) {
			if (fd >= 0)
				close(fd);
			return -1;
		}
		exit(1);
	}
	return fd;
}

/* A device opened ATT on one of them: a connection, with the MTU over classic from L2CAP. */
static void att_accept(int lfd, int bredr)
{
	struct sockaddr_l2 peer;
	struct l2cap_options o;
	socklen_t len = sizeof(peer), ol = sizeof(o);
	int c = accept4(lfd, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC), i;

	for (i = 0; i < MAX_CONNS && conns[i].fd >= 0; i++)
		;
	if (c < 0)
		return;
	if (i == MAX_CONNS) {
		close(c);
		return;
	}
	conns[i] = (struct conn){ .fd = c, .sess = -1, .mtu = 23, .bredr = bredr };
	if (bredr && getsockopt(c, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) == 0)
		conns[i].mtu = o.omtu < 23 ? 23 : o.omtu > ATT_MTU_MAX ? ATT_MTU_MAX : o.omtu;
	ba2str(&peer.l2_bdaddr, conns[i].peer);
	logmsg("%s: ATT channel open%s", conns[i].peer, bredr ? " (classic)" : "");
	att_connected(&conns[i]);
}

/*
 * ---- the console over BLE, while bleconsole serve asks ----
 *
 * As under bluetoothd, where bleconsole serve registers its service and advertisement and they go
 * when it does: "serve" on the control socket, then bleconsole serve's arguments a line each and an
 * empty line. The service, its SDP record, the L2CAP channel and the advertisement last as long as
 * that connection; connected clients that subscribed to Service Changed hear of both.
 */
static void sc_indicate(uint16_t start, uint16_t end)
{
	uint8_t ind[7] = { 0x1d, h_sc & 0xff, h_sc >> 8, start & 0xff, start >> 8, end & 0xff, end >> 8 };
	int i;

	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].fd >= 0 && conns[i].sc_ccc & 2 && write(conns[i].fd, ind, 7) < 0) { }
}

static int same_adapter(const char *want)
{
	bdaddr_t b;

	return !strncmp(want, "hci", 3) ? (unsigned)atoi(want + 3) == hci_index : str2ba(want, &b) == 0 && !memcmp(&b, &adapter, 6);
}

/* bleconsole serve's options (bleserve.c), for the service; an error, or NULL */
static const char *serve_options(char *req)
{
	static const struct option opts[] = {
		{ "adapter", required_argument, NULL, 'i' }, { "insecure", no_argument, NULL, 'I' },
		{ "storage", required_argument, NULL, 's' }, { "name", required_argument, NULL, 'N' },
		{ "psm", required_argument, NULL, 'P' }, { "no-winsize", no_argument, NULL, 'W' },
		{ "idle-timeout", required_argument, NULL, 'T' }, { "first-input-timeout", required_argument, NULL, 'F' },
		{ "gap", required_argument, NULL, 'G' }, { "kmsg", optional_argument, NULL, 'K' },
		{ NULL, 0, NULL, 0 }
	};
	static char *argv[64];
	int argc = 0, opt;

	argv[argc++] = "serve";
	while (*req && *req != '\n' && argc < 63) {
		argv[argc++] = req;
		req = strchr(req, '\n');
		*req++ = 0;
	}
	argv[argc] = NULL;
	adv_name = NULL;
	psm = 0xc3;
	winsize_enabled = 1;
	idle_ms = 0;
	first_input_ms = 30000;
	kmsg_level = -1;
	optind = 0;
	opterr = 0;
	while ((opt = getopt_long(argc, argv, "+i:", opts, NULL)) != -1) {
		switch (opt) {
		case 'i':
			if (!same_adapter(optarg))
				return "--adapter: minigatt has another adapter";
			break;
		case 'I': return "--insecure: not under minigatt";
		case 's': case 'G': break;	/* minigatt's own storage; no gap needed */
		case 'N': adv_name = optarg; break;
		case 'P':
			psm = strtoul(optarg, NULL, 0);
			if (psm && (psm < 0x80 || psm > 0xff))
				return "--psm: 0x80 to 0xff, or 0 for no L2CAP channel";
			break;
		case 'W': winsize_enabled = 0; break;
		case 'K':
			if ((kmsg_level = optarg ? kmsg_parse_level(optarg) : KMSG_DEFAULT_LEVEL) < 0)
				return "--kmsg=LEVEL: emerg, alert, crit, err, warn, notice, info, debug or 0-7";
			break;
		case 'T': case 'F':
			if ((*(opt == 'T' ? &idle_ms : &first_input_ms) = parse_duration_ms(optarg)) < 0)
				return "a timeout: give seconds, or a number with s, m or h";
			break;
		default: return "an option bleconsole serve doesn't have";
		}
	}
	command = optind < argc ? argv + optind : default_command();
	return command ? NULL : "no agetty, getty or login found: give the session command after --";
}

static void serve_start(int fd, char *req)
{
	const char *err = serve_client >= 0 ? "bleconsole serve runs already" : serve_options(req);

	if (err) {
		ctl_say(fd, "error %s\n", err);
		close(fd);
		return;
	}
	serve_client = fd;
	if (psm && (chan_fd = chan_listen()) < 0)
		psm = 0;	/* and no characteristic that promises one */
	nus_table();
	gatt_record(tab[nus_at].h, tab[nus_at].end, tab[nus_at].uuid, 16, NULL, -2);
	sc_indicate(tab[nus_at].h, tab[nus_at].end);
	advertise(pair_until != 0);
	logmsg("the console over BLE: Nordic UART Service at 0x%04x-0x%04x%s", tab[nus_at].h, tab[nus_at].end,
	       psm ? ", and its L2CAP channel" : "");
	ctl_say(fd, "serving %s\n", adv_name ? adv_name : dev_name);
}

static void serve_stop(const char *why)
{
	uint16_t start, end;
	int i;

	if (serve_client < 0)
		return;
	start = tab[nus_at].h;
	end = tab[nus_at].end;
	close(serve_client);
	serve_client = -1;
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].sess >= 0) {
			if (conns[i].pid > 0)
				kill(conns[i].pid, SIGTERM);
			close(conns[i].sess);
			conns[i].sess = -1;
			conns[i].pid = 0;
			conns[i].subscribed = 0;
		}
	for (i = 0; i < MAX_CHAN; i++)
		if (chans[i] > 0)
			kill(chans[i], SIGTERM);
	if (chan_fd >= 0)
		close(chan_fd);
	chan_fd = -1;
	mgmt_cmd(0x003f, (uint8_t[1]){ 1 }, 1, "remove advertising");
	n_attr = nus_at;
	nus_at = 0;
	for (i = n_attr - 1; tab[i].kind != A_SVC; i--)
		;
	last_end = tab[i].end;
	hash_table(0);
	drop_recs(-2, 0);
	sc_indicate(start, end);
	logmsg("the console over BLE is off (%s)", why);
}

static void usage(FILE *f)
{
	fprintf(f,
		"minigatt " VERSION ": bluetoothd for btconsole and bleconsole, without D-Bus\n"
		"\n"
		"usage: minigatt [options]                 run (as a service: minigatt.service)\n"
		"       minigatt pair [-w SECONDS]         open pairing mode (default 120 s; as btconsole pairing --now)\n"
		"       minigatt remove ADDRESS            unpair a device (as btconsole devices remove)\n"
		"       minigatt -V, --version\n"
		"\n"
		"  -i, --adapter ADAPTER  hciN or its address (default hci0); minigatt owns it: not with bluetoothd\n"
		"      --storage DIR      bluetoothd's state directory, for the keys (default /var/lib/bluetooth)\n"
		"\n"
		"The adapter's name is bluetoothd's: the alias it stored, or the host's name. btconsole serve and\n"
		"bleconsole serve work with it as with bluetoothd; the console over BLE is on while bleconsole\n"
		"serve runs.\n");
}

/* --adapter: hciN, or an address; sets hci_index and adapter. */
static int find_adapter(const char *want)
{
	struct hci_dev_info di;
	bdaddr_t b;
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI), id, r = -1;
	char *end;

	if (fd < 0)
		return -1;
	for (id = 0; id < 32 && r < 0; id++) {
		memset(&di, 0, sizeof(di));
		di.dev_id = id;
		if (ioctl(fd, HCIGETDEVINFO, &di) < 0)
			continue;
		if (!strncmp(want, "hci", 3) ? (strtoul(want + 3, &end, 10) == (unsigned)id && end > want + 3 && !*end)
					      : (str2ba(want, &b) == 0 && !memcmp(&b, &di.bdaddr, 6))) {
			hci_index = id;
			adapter = di.bdaddr;
			r = 0;
		}
	}
	close(fd);
	return r;
}

int main(int argc, char **argv)
{
	int att, sdp, i;

	static const struct option opts[] = {
		{ "adapter", required_argument, NULL, 'i' },
		{ "storage", required_argument, NULL, 's' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	const char *want = "hci0";
	static char name[249];
	char path[600];
	int opt;

	if (argc >= 2 && (!strcmp(argv[1], "pair") || !strcmp(argv[1], "remove")))
		return control(argc, argv);
	if (argc >= 2 && (!strcmp(argv[1], "-V") || !strcmp(argv[1], "--version"))) {
		puts("minigatt " VERSION);
		return 0;
	}
	while ((opt = getopt_long(argc, argv, "+i:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'i': want = optarg; break;
		case 's': storage = optarg; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (find_adapter(want) < 0) {
		fprintf(stderr, "minigatt: no adapter %s\n", want);
		return 1;
	}
	mgmt_open();
	adapter_wait();
	ba2str(&adapter, adapter_str);
	/* the adapter's name as bluetoothd has it: the alias it stored, or the host's name */
	snprintf(path, sizeof(path), "%s/%s/settings", storage, adapter_str);
	if (keyfile_get(path, "General", "Alias", name, sizeof(name)) < 0 || !name[0])
		gethostname(name, sizeof(name) - 1);
	dev_name = name;
	signal(SIGCHLD, SIG_DFL);
	for (i = 0; i < MAX_CONNS; i++)
		conns[i].fd = conns[i].sess = -1;

	load_keys();
	adapter_setup();
	build_table();
	att = att_fd = att_listen(0);
	att_br_fd = att_listen(1);
	sdp = sdp_fd = sdp_listen();
	sdp_records();
	hold_listen();
	ctl_listen();
	logmsg("minigatt: GATT on the ATT channel%s, SDP %s", att_br_fd >= 0 ? " and PSM 31" : "", sdp >= 0 ? "on PSM 1 and /run/sdp" : "not available");

	for (;;) {
		/* the listeners, the SDP clients, two for each ATT connection, control (3), then the holds */
		enum { B = 6 + MAX_SDP_CLIENTS, C = B + 2 * MAX_CONNS, H = C + 3 };
		struct pollfd fds[H + MAX_HOLDS] = {
			{ .fd = mgmt, .events = POLLIN }, { .fd = att, .events = POLLIN }, { .fd = sdp, .events = POLLIN },
			{ .fd = chan_fd, .events = POLLIN }, { .fd = sdp_unix, .events = POLLIN },
			{ .fd = att_br_fd, .events = POLLIN },
		};
		pid_t pid;
		uint8_t buf[1024];
		ssize_t n;

		for (i = 0; i < MAX_CONNS; i++) {
			fds[B + 2 * i] = (struct pollfd){ .fd = conns[i].fd, .events = POLLIN };
			fds[B + 1 + 2 * i] = (struct pollfd){ .fd = conns[i].subscribed ? conns[i].sess : -1, .events = POLLIN };
		}
		for (i = 0; i < MAX_SDP_CLIENTS; i++)
			fds[6 + i] = (struct pollfd){ .fd = sdp_clients[i].fd, .events = POLLIN };
		for (i = 0; i < n_holds; i++)
			fds[H + i] = (struct pollfd){ .fd = holds[i].fd, .events = POLLIN };
		fds[C] = (struct pollfd){ .fd = ctl_fd, .events = POLLIN };
		fds[C + 1] = (struct pollfd){ .fd = pair_client, .events = POLLIN };
		fds[C + 2] = (struct pollfd){ .fd = serve_client, .events = POLLIN };
		{
			int t = hold_timeout();
			long left = pair_until ? pair_until - now_ms() : -1;

			if (pair_until && (t < 0 || left < t))
				t = left > 0 ? left : 0;
			if (poll(fds, H + n_holds, t) < 0)
				continue;
		}
		if (pair_until && now_ms() >= pair_until)
			pairing_close("timeout", NULL);
		if (fds[C].revents)
			ctl_accept();
		if (pair_client >= 0 && fds[C + 1].fd == pair_client && fds[C + 1].revents)
			pairing_close("its caller went away", NULL);
		if (serve_client >= 0 && fds[C + 2].fd == serve_client && fds[C + 2].revents &&
		    read(serve_client, buf, sizeof(buf)) <= 0)
			serve_stop("bleconsole serve stopped");
		for (i = 0; i < n_holds; i++)
			if (fds[H + i].revents)
				hold_accept(i);
		hold_expire();
		while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
			for (i = 0; i < MAX_CHAN; i++)
				if (chans[i] == pid) {
					chans[i] = 0;
					n_chan--;
				}
		if (fds[3].revents)
			chan_accept();
		if (fds[0].revents && (n = read(mgmt, buf, sizeof(buf))) >= 6)
			mgmt_event(buf, n);
		if (adapter_added) {	/* bound again, or out of a reset: it has forgotten everything */
			logmsg("hci%u: back: setting it up again", hci_index);
			memset(links, 0, sizeof(links));
			adapter_wait();
			load_keys();
			adapter_setup();
		}
		if (fds[1].revents)
			att_accept(att, 0);
		if (fds[5].revents)
			att_accept(att_br_fd, 1);
		if (fds[2].revents)
			sdp_accept(sdp, 0);
		if (fds[4].revents)
			sdp_accept(sdp_unix, 1);
		for (i = 0; i < MAX_SDP_CLIENTS; i++)
			if (fds[6 + i].revents && sdp_clients[i].fd == fds[6 + i].fd)
				sdp_client(i);
		for (i = 0; i < MAX_CONNS; i++) {
			struct conn *c = &conns[i];

			if (c->fd >= 0 && fds[B + 2 * i].revents) {
				n = read(c->fd, buf, sizeof(buf));
				if (n <= 0)
					drop(c, "disconnected");
				else
					att_pdu(c, buf, n);
			}
			if (c->fd >= 0 && c->sess >= 0 && fds[B + 1 + 2 * i].revents) {
				buf[0] = 0x1b; buf[1] = h_tx & 0xff; buf[2] = h_tx >> 8;
				n = read(c->sess, buf + 3, c->mtu - 3);
				if (n <= 0)
					drop(c, "session over");
				else if (write(c->fd, buf, 3 + n) < 0)
					drop(c, "disconnected");
			}
		}
	}
}
