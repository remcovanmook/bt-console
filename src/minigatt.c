/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Spike: what btconsole and bleconsole need of bluetoothd, and nothing else. Run it with
 * bluetoothd stopped; it owns the adapter.
 *
 *   minigatt INDEX ADDRESS NAME [--storage DIR]
 *
 * - the kernel's management socket: settings, advertising, saying yes to pairings, and the keys,
 *   kept where bluetoothd keeps them (DIR, default /var/lib/bluetooth), so either can take over
 * - an SDP server with one record: Serial Port on RFCOMM channel 22 (btconsole serve listens there)
 * - a GATT server on the ATT channel: GAP, GATT and the Nordic UART Service, a session for each
 *   connection that subscribes
 *
 * The kernel does HCI, L2CAP, RFCOMM and the pairing itself.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bt.h"
#include "session.h"
#include "util.h"

#define BDADDR_BREDR		0x00
#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02
#define MAX_CONNS		8
#define MAX_KEYS		32
#define ATT_MTU_MAX		247

static int mgmt = -1, att_fd = -1, sdp_fd = -1;
static unsigned hci_index;
static bdaddr_t adapter;
static char adapter_str[18];
static const char *dev_name, *storage = "/var/lib/bluetooth";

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

static void addr_str(const uint8_t *a, char *out)
{
	sprintf(out, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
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

/* One value of a device's info file into out; 0, or -1 when it isn't there. */
static int info_get(const char *peer, const char *group, const char *key, char *out, size_t len)
{
	char path[512], line[1024], sect[64] = "";
	size_t kl = strlen(key);
	int found = -1;
	FILE *f;

	info_path(peer, path, sizeof(path), "info");
	f = fopen(path, "re");
	if (!f)
		return -1;
	while (found < 0 && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0] == '[')
			sscanf(line, "[%63[^]]", sect);
		else if (!strcmp(sect, group) && !strncmp(line, key, kl) && line[kl] == '=') {
			snprintf(out, len, "%s", line + kl + 1);
			found = 0;
		}
	}
	fclose(f);
	return found;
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

	snprintf(path, sizeof(path), "%s/%s", storage, adapter_str);
	mkdir(storage, 0700);
	mkdir(path, 0700);
	info_path(peer, path, sizeof(path), NULL);
	mkdir(path, 0700);
	info_path(peer, path, sizeof(path), "info");
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	out = fopen(tmp, "we");
	if (!out) {
		logmsg("%s: %s", tmp, strerror(errno));
		return;
	}
	fchmod(fileno(out), 0600);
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

	snprintf(dir, sizeof(dir), "%s/%s", storage, adapter_str);
	d = opendir(dir);
	if (!d)
		return;		/* no device has paired with this adapter yet */
	while ((e = readdir(d)))
		if (strlen(e->d_name) == 17 && e->d_name[2] == ':')
			load_device(e->d_name);
	closedir(d);
}

/* What the kernel called the devices that connected lately, for the Name in a new device's file. */
static struct { char peer[18], name[64]; } names[8];
static int next_name;

static void store_name(const char *peer)
{
	char v[8];
	int i;

	if (info_get(peer, "General", "Name", v, sizeof(v)) == 0)
		return;
	for (i = 0; i < 8; i++)
		if (!strcmp(names[i].peer, peer) && names[i].name[0])
			info_set(peer, "General", "Name", names[i].name);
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

static void mgmt_event(const uint8_t *buf, ssize_t n)
{
	unsigned ev = buf[0] | buf[1] << 8, index = buf[2] | buf[3] << 8;
	const uint8_t *p = buf + 6;
	char who[18];

	if (index != hci_index)
		return;
	switch (ev) {
	case 0x000f:	/* User Confirmation Request: pairing mode would decide here; the spike says yes */
		addr_str(p, who);
		logmsg("pairing: %s asks (hint %u): accepted", who, p[7]);
		mgmt_send(0x001c, p, 7);
		break;
	case 0x0009:	/* New Link Key: store hint, address, type, key, PIN length */
		addr_str(p + 1, who);
		logmsg("pairing: link key for %s (type %u)%s", who, p[8], p[0] ? ": stored" : "");
		if (p[0]) {
			info_set_key(who, "LinkKey", p + 9);
			info_set_num(who, "LinkKey", "Type", p[8]);
			info_set_num(who, "LinkKey", "PINLength", p[25]);
			store_name(who);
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
		logmsg("%s: link up (%s)", who, p[6] ? "LE" : "classic");
		for (i = 13; i + 1 < end && 6 + end <= n && p[i]; i += p[i] + 1)
			if (p[i + 1] == 0x09 && i + p[i] < end) {	/* its complete name */
				snprintf(names[next_name].peer, 18, "%s", who);
				snprintf(names[next_name].name, sizeof(names[0].name), "%.*s", p[i] - 1, (const char *)p + i + 2);
				next_name = (next_name + 1) % 8;
			}
		break;
	}
	case 0x000c:
		addr_str(p, who);
		logmsg("%s: link down", who);
		break;
	}
}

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
			if (buf[8])
				logmsg("%s: status 0x%02x", what, buf[8]);
			return buf[8];
		}
		mgmt_event(buf, n);
	}
	logmsg("%s: no answer", what);
	return -1;
}

static void mgmt_setup(void)
{
	static const uint8_t nus[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e };
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };
	uint8_t on = 1, io = 3, buf[1024], name[260];
	size_t len;

	mgmt = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (mgmt < 0 || bind(mgmt, (struct sockaddr *)&a, sizeof(a)) < 0) {
		logmsg("management socket: %s", strerror(errno));
		exit(1);
	}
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

	mgmt_cmd(0x0005, &on, 1, "power on");
	mgmt_cmd(0x000b, &on, 1, "simple pairing");
	mgmt_cmd(0x000d, &on, 1, "low energy");
	mgmt_cmd(0x0007, &on, 1, "connectable");
	mgmt_cmd(0x0009, &on, 1, "bondable");
	mgmt_cmd(0x0018, &io, 1, "io capability");
	memset(name, 0, sizeof(name));
	snprintf((char *)name, 249, "%s", dev_name);
	snprintf((char *)name + 249, 11, "%.10s", dev_name);
	mgmt_cmd(0x000f, name, sizeof(name), "name");

	/* advertising: whatever bluetoothd left goes; ours is connectable, with the service and the name */
	buf[0] = 0;
	mgmt_cmd(0x003f, buf, 1, "remove advertising");
	/*
	 * 31 bytes: the kernel's flags (3), the service's UUID (18), and what is left for the name: 8
	 * characters, so that a scan that misses the scan response still learns who this is. The whole
	 * name goes in the scan response. (With the kernel's own name flag, 0x40, it is there only.)
	 */
	{
		size_t nl = strlen(dev_name), sl = nl > 8 ? 8 : nl, fl = nl > 29 ? 29 : nl;
		uint8_t *d = buf + 11;

		memset(buf, 0, 11);
		buf[0] = 1;				/* instance */
		buf[1] = 0x01 | 0x02;			/* connectable, discoverable */
		*d++ = 17; *d++ = 0x07;
		memcpy(d, nus, 16); d += 16;
		*d++ = sl + 1; *d++ = sl < nl ? 0x08 : 0x09;	/* shortened, or complete */
		memcpy(d, dev_name, sl); d += sl;
		buf[9] = d - (buf + 11);
		*d++ = fl + 1; *d++ = 0x09;
		memcpy(d, dev_name, fl); d += fl;
		buf[10] = fl + 2;
		len = d - buf;
	}
	if (mgmt_cmd(0x003e, buf, len, "advertising") == 0)
		logmsg("hci%u: advertising as %s", hci_index, dev_name);
}

/* ---- SDP: one record, the same answer to every search ---- */

static int sdp_listen(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(1), .l2_bdaddr = adapter };
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
		logmsg("SDP: %s", strerror(errno));
		return -1;
	}
	return fd;
}

static void sdp_serve(int c)
{
	static const uint8_t rec[] = {
		0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x01,			/* handle */
		0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,			/* Serial Port */
		0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00,	/* L2CAP, */
		0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 22,				/* RFCOMM channel 22 */
		0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,			/* public browse group */
		0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x00,	/* Serial Port 1.0 */
		0x09, 0x01, 0x00, 0x25, 0x0b, 'S', 'e', 'r', 'i', 'a', 'l', ' ', 'P', 'o', 'r', 't',
		0x09, 0x01, 0x01, 0x25, 0x09, 'b', 't', 'c', 'o', 'n', 's', 'o', 'l', 'e',
	};
	/* the SDP server's own record, handle 0: macOS asks for it first (as bluetoothd answers it) */
	static const uint8_t self[] = {
		0x09, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00,
		0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x10, 0x00,
		0x09, 0x02, 0x00, 0x35, 0x03, 0x09, 0x01, 0x00,			/* version 1.0 */
		0x09, 0x02, 0x01, 0x0a, 0x00, 0x00, 0x00, 0x01,			/* database state */
	};
	uint8_t req[512], rsp[512];
	ssize_t n;

	while ((n = read(c, req, sizeof(req))) >= 5) {
		size_t len = 0;
		uint8_t *p = rsp + 5;
		int ours = 1, i, end;

		/* a search: every 16-bit UUID of its pattern has to be one the record has */
		if ((req[0] == 0x02 || req[0] == 0x06) && n > 7 && req[5] == 0x35) {
			end = 7 + req[6];
			for (i = 7; i + 2 < end && i + 2 < n; i += 3) {
				unsigned u = req[i + 1] << 8 | req[i + 2];

				if (req[i] != 0x19 || (u != 0x1101 && u != 0x0003 && u != 0x0100 && u != 0x1002))
					ours = 0;
			}
		}
		if (req[0] == 0x04 && n >= 9 && !memcmp(req + 5, "\x00\x00\x00\x00", 4)) {
			rsp[0] = 0x05;
			p[0] = 0; p[1] = sizeof(self) + 2;
			p[2] = 0x35; p[3] = sizeof(self);
			memcpy(p + 4, self, sizeof(self));
			p[4 + sizeof(self)] = 0;
			len = 5 + sizeof(self);
			goto send;
		}
		if (req[0] == 0x04 && n >= 9 && memcmp(req + 5, "\x00\x01\x00\x01", 4))
			req[0] = 0xff;		/* not our record's handle */
		if (!ours && req[0] == 0x02) {
			rsp[0] = 0x03;
			memcpy(p, "\x00\x00\x00\x00\x00", 5);
			len = 5;
			goto send;
		}
		if (!ours && req[0] == 0x06) {
			rsp[0] = 0x07;
			memcpy(p, "\x00\x02\x35\x00\x00", 5);
			len = 5;
			goto send;
		}
		switch (req[0]) {
		case 0x02:	/* ServiceSearch: one record, its handle */
			rsp[0] = 0x03;
			memcpy(p, "\x00\x01\x00\x01\x00\x01\x00\x01\x00", 9);
			len = 9;
			break;
		case 0x04:	/* ServiceAttribute: the record's attributes */
			rsp[0] = 0x05;
			p[0] = 0; p[1] = sizeof(rec) + 2;
			p[2] = 0x35; p[3] = sizeof(rec);
			memcpy(p + 4, rec, sizeof(rec));
			p[4 + sizeof(rec)] = 0;
			len = 5 + sizeof(rec);
			break;
		case 0x06:	/* ServiceSearchAttribute: a list of one record */
			rsp[0] = 0x07;
			p[0] = 0; p[1] = sizeof(rec) + 4;
			p[2] = 0x35; p[3] = sizeof(rec) + 2;
			p[4] = 0x35; p[5] = sizeof(rec);
			memcpy(p + 6, rec, sizeof(rec));
			p[6 + sizeof(rec)] = 0;
			len = 7 + sizeof(rec);
			break;
		default:
			rsp[0] = 0x01;
			p[0] = 0; p[1] = req[0] == 0xff ? 2 : 3;	/* invalid record handle, or request syntax */
			len = 2;
		}
send:
		rsp[1] = req[1]; rsp[2] = req[2];
		rsp[3] = len >> 8; rsp[4] = len;
		if (write(c, rsp, 5 + len) < 0)
			break;
	}
	close(c);
}

/* ---- GATT ---- */

/* The table. It never changes, so neither do the handles. */
#define H_NAME		3
#define H_SC_CCC	9
#define H_TX		12
#define H_TX_CCC	13
#define H_RX		15
#define H_LAST		15

static const uint8_t nus_base[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x00, 0x00, 0x40, 0x6e };

struct conn {
	int fd, sess;		/* the ATT channel; the session's stream, or -1 */
	pid_t pid;
	uint16_t mtu;
	int subscribed;
	char peer[18];
};

static struct conn conns[MAX_CONNS];
static char **command;

/*
 * Where the Nordic UART Service starts. A paired Mac remembers the handles bluetoothd gave it, so
 * taking over from bluetoothd means taking over its handles too (--nus-handle).
 */
static int nus_at = 10, sc_handle, decoy, decoy_fd = -1;
static int ext(int h) { return h < 10 ? h : nus_at + h - 10; }				/* table index -> handle */
static int idx(int e) { return e < 10 ? e : e >= nus_at && e <= nus_at + 5 ? e - nus_at + 10 : 0; }

static void nus_uuid(uint8_t *out, int which)
{
	memcpy(out, nus_base, 16);
	out[12] = which;
}

/* The type of an attribute: 2 or 16 bytes into out; its length, or 0 for no such handle. */
static int attr_type(int h, uint8_t *out)
{
	static const uint16_t t16[] = { 0, 0x2800, 0x2803, 0x2a00, 0x2803, 0x2a01, 0x2800, 0x2803, 0x2a05, 0x2902,
					0x2800, 0x2803, 0, 0x2902, 0x2803, 0 };

	if (h < 1 || h > H_LAST)
		return 0;
	if (h == H_TX || h == H_RX) {
		nus_uuid(out, h == H_TX ? 3 : 2);
		return 16;
	}
	out[0] = t16[h] & 0xff;
	out[1] = t16[h] >> 8;
	return 2;
}

/* An attribute's value; its length, or -1 when it can't be read. */
static int attr_value(const struct conn *c, int h, uint8_t *out)
{
	switch (h) {
	case 1: out[0] = 0x00; out[1] = 0x18; return 2;
	case 2: memcpy(out, "\x02\x03\x00\x00\x2a", 5); return 5;
	case 3: memcpy(out, dev_name, strlen(dev_name)); return strlen(dev_name);
	case 4: memcpy(out, "\x02\x05\x00\x01\x2a", 5); return 5;
	case 5: out[0] = out[1] = 0; return 2;
	case 6: out[0] = 0x01; out[1] = 0x18; return 2;
	case 7: memcpy(out, "\x20\x08\x00\x05\x2a", 5); return 5;
	case 9: out[0] = out[1] = 0; return 2;
	case 10: nus_uuid(out, 1); return 16;
	case 11: out[0] = 0x10; out[1] = ext(H_TX); out[2] = 0; nus_uuid(out + 3, 3); return 19;
	case 13: out[0] = c->subscribed; out[1] = 0; return 2;
	case 14: out[0] = 0x0c; out[1] = ext(H_RX); out[2] = 0; nus_uuid(out + 3, 2); return 19;
	}
	return -1;
}

static int group_end(int h)
{
	return h == 1 ? 5 : h == 6 ? 9 : ext(H_LAST);
}

static void att_error(struct conn *c, uint8_t op, uint16_t h, uint8_t code)
{
	uint8_t e[5] = { 0x01, op, h & 0xff, h >> 8, code };

	if (write(c->fd, e, 5) < 0) { }
}

static int encrypted(const struct conn *c)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(sec);

	return getsockopt(c->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) == 0 && sec.level >= BT_SECURITY_MEDIUM;
}

static void start_session(struct conn *c)
{
	sigset_t block;
	int sp[2];

	if (c->sess >= 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0)
		return;
	c->pid = fork();
	if (c->pid == 0) {
		int n = 0, i;

		for (i = 0; i < MAX_CONNS; i++)
			n += conns[i].sess >= 0;
		sigemptyset(&block);
		sigaddset(&block, SIGCHLD);
		sigaddset(&block, SIGTERM);
		sigaddset(&block, SIGHUP);
		sigaddset(&block, SIGINT);
		sigprocmask(SIG_BLOCK, &block, NULL);
		close(sp[1]);
		close(mgmt);		/* this process is the session only: none of the daemon's sockets */
		close(att_fd);
		close(sdp_fd);
		for (i = 0; i < MAX_CONNS; i++) {
			if (conns[i].fd >= 0)
				close(conns[i].fd);
			if (conns[i].sess >= 0)
				close(conns[i].sess);
		}
		session(sp[0], c->peer, command, n);
	}
	close(sp[0]);
	c->sess = sp[1];
	logmsg("%s: session started (packets of %u)", c->peer, c->mtu - 3);
}

static void drop(struct conn *c, const char *why)
{
	logmsg("%s: %s", c->peer, why);
	if (c->pid > 0)
		kill(c->pid, SIGTERM);
	if (c->sess >= 0)
		close(c->sess);
	close(c->fd);
	c->fd = c->sess = -1;
	c->pid = 0;
}

static void att_pdu(struct conn *c, const uint8_t *p, ssize_t n)
{
	uint8_t rsp[ATT_MTU_MAX], t[16], v[32];
	uint16_t start = n >= 3 ? p[1] | p[2] << 8 : 0, end = n >= 5 ? p[3] | p[4] << 8 : 0;
	int h, len = 0, size = 0, tl, vl, at = idx(start);	/* at: for a read or write, the table index */

	switch (p[0]) {
	case 0x1d:	/* an indication of the client's own (its Service Changed): confirm it */
		rsp[0] = 0x1e;
		if (write(c->fd, rsp, 1) < 0) { }
		return;
	case 0x02:	/* MTU */
		if (sc_handle) {
			/* a client that knew this address under bluetoothd: all of what it remembers is void */
			uint8_t ind[7] = { 0x1d, sc_handle & 0xff, sc_handle >> 8, 0x01, 0x00, 0xff, 0xff };

			if (write(c->fd, ind, 7) < 0) { }
		}
		c->mtu = start < 23 ? 23 : start > ATT_MTU_MAX ? ATT_MTU_MAX : start;
		rsp[0] = 0x03; rsp[1] = ATT_MTU_MAX; rsp[2] = 0;
		len = 3;
		break;
	case 0x10:	/* Read By Group Type: the primary services */
		if (n != 7 || p[5] != 0x00 || p[6] != 0x28) {
			att_error(c, p[0], start, 0x10);
			return;
		}
		rsp[0] = 0x11;
		len = 2;
		for (h = 1; h <= H_LAST; h++) {
			if (ext(h) < start || ext(h) > end || attr_type(h, t) != 2 || t[0] != 0x00 || t[1] != 0x28)
				continue;
			vl = attr_value(c, h, v);
			if ((size && size != vl) || len + 4 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = ext(h); rsp[len + 1] = 0;
			rsp[len + 2] = group_end(h); rsp[len + 3] = 0;
			memcpy(rsp + len + 4, v, vl);
			len += 4 + vl;
		}
		rsp[1] = 4 + size;
		break;
	case 0x08:	/* Read By Type: characteristics, or a value by its type (the name) */
		rsp[0] = 0x09;
		len = 2;
		for (h = 1; h <= H_LAST; h++) {
			tl = attr_type(h, t);
			if (ext(h) < start || ext(h) > end || tl != n - 5 || memcmp(t, p + 5, tl))
				continue;
			vl = attr_value(c, h, v);
			if (vl < 0 || (size && size != vl) || len + 2 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = ext(h); rsp[len + 1] = 0;
			memcpy(rsp + len + 2, v, vl);
			len += 2 + vl;
		}
		rsp[1] = 2 + size;
		break;
	case 0x04:	/* Find Information: handles and their types */
		rsp[0] = 0x05;
		len = 2;
		for (h = 1; h <= H_LAST; h++) {
			if (ext(h) < start || ext(h) > end)
				continue;
			tl = attr_type(h, t);
			if ((size && size != tl) || len + 2 + tl > c->mtu)
				break;
			size = tl;
			rsp[len] = ext(h); rsp[len + 1] = 0;
			memcpy(rsp + len + 2, t, tl);
			len += 2 + tl;
		}
		rsp[1] = size == 2 ? 1 : 2;
		break;
	case 0x0a:	/* Read */
		vl = attr_value(c, at, v);
		if (vl < 0) {
			att_error(c, p[0], start, at ? 0x02 : 0x01);
			return;
		}
		rsp[0] = 0x0b;
		memcpy(rsp + 1, v, vl);
		len = 1 + vl;
		size = 1;
		break;
	case 0x12:	/* Write Request */
	case 0x52:	/* Write Command */
		if ((at == H_TX_CCC || at == H_RX) && !encrypted(c)) {
			if (p[0] == 0x12)
				att_error(c, p[0], start, 0x0f);	/* insufficient encryption: the client pairs, or encrypts */
			return;
		}
		if (at == H_TX_CCC && n >= 4) {
			c->subscribed = p[3] & 1;
			if (c->subscribed)
				start_session(c);
		} else if (at == H_RX) {
			if (c->sess >= 0 && n > 3 && write(c->sess, p + 3, n - 3) < 0) { }
		} else if (at != H_SC_CCC) {
			if (p[0] == 0x12)
				att_error(c, p[0], start, at ? 0x03 : 0x01);
			return;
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

static int att_listen(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_cid = htole16(4), .l2_bdaddr = adapter,
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
		logmsg("ATT channel: %s", strerror(errno));
		exit(1);
	}
	return fd;
}

int main(int argc, char **argv)
{
	int att, sdp, i;

	if (argc < 4) {
		fprintf(stderr, "usage: minigatt INDEX ADDRESS NAME [--storage DIR]\n");
		return 2;
	}
	hci_index = atoi(argv[1]);
	if (str2ba(argv[2], &adapter) < 0) {
		fprintf(stderr, "minigatt: %s is not an address\n", argv[2]);
		return 2;
	}
	ba2str(&adapter, adapter_str);
	dev_name = argv[3];
	for (i = 4; i + 1 < argc; i += 2)
		if (!strcmp(argv[i], "--storage"))
			storage = argv[i + 1];
		else if (!strcmp(argv[i], "--decoy-channel"))
			decoy = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--service-changed"))
			sc_handle = strtol(argv[i + 1], NULL, 0);
		else if (!strcmp(argv[i], "--nus-handle"))
			nus_at = strtol(argv[i + 1], NULL, 0);
	command = default_command();
	signal(SIGCHLD, SIG_DFL);
	for (i = 0; i < MAX_CONNS; i++)
		conns[i].fd = conns[i].sess = -1;

	load_keys();
	mgmt_setup();
	att = att_fd = att_listen();
	sdp = sdp_fd = sdp_listen();
	if (decoy) {
		/*
		 * A Mac that knew this box under bluetoothd asks for the RFCOMM channel of a service it
		 * remembers (hands-free) before the one it was told to open. Turned down at once, it drops the
		 * whole link; bluetoothd kept it waiting. So: take that channel, say nothing, close it later.
		 */
		struct sockaddr_rc rc = { .rc_family = AF_BLUETOOTH, .rc_bdaddr = adapter, .rc_channel = decoy };

		int defer = 1;

		decoy_fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
		/* deferred setup (7): the kernel leaves the channel's request unanswered until we read or close */
		if (decoy_fd >= 0)
			setsockopt(decoy_fd, SOL_BLUETOOTH, 7, &defer, sizeof(defer));
		if (decoy_fd < 0 || bind(decoy_fd, (struct sockaddr *)&rc, sizeof(rc)) < 0 || listen(decoy_fd, 2) < 0) {
			logmsg("RFCOMM channel %d: %s", decoy, strerror(errno));
			decoy_fd = -1;
		}
	}
	logmsg("minigatt: GATT on the ATT channel, SDP %s", sdp >= 0 ? "with a Serial Port record for channel 22" : "not available");

	for (;;) {
		struct pollfd fds[3 + 2 * MAX_CONNS] = {
			{ .fd = mgmt, .events = POLLIN }, { .fd = att, .events = POLLIN }, { .fd = sdp, .events = POLLIN },
		};
		struct pollfd dp = { .fd = decoy_fd, .events = POLLIN };

		if (decoy_fd >= 0 && poll(&dp, 1, 0) > 0) {
			int c = accept4(decoy_fd, NULL, NULL, SOCK_CLOEXEC);

			logmsg("RFCOMM channel %d: a request, left unanswered for 1 s and then refused", decoy);
			if (c >= 0 && fork() == 0) {
				sleep(1);
				_exit(0);
			}
			if (c >= 0)
				close(c);
		}
		uint8_t buf[1024];
		ssize_t n;

		for (i = 0; i < MAX_CONNS; i++) {
			fds[3 + 2 * i] = (struct pollfd){ .fd = conns[i].fd, .events = POLLIN };
			fds[4 + 2 * i] = (struct pollfd){ .fd = conns[i].subscribed ? conns[i].sess : -1, .events = POLLIN };
		}
		if (poll(fds, 3 + 2 * MAX_CONNS, decoy_fd >= 0 ? 100 : -1) < 0)
			continue;
		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
		if (fds[0].revents && (n = read(mgmt, buf, sizeof(buf))) >= 6)
			mgmt_event(buf, n);
		if (fds[1].revents) {
			struct sockaddr_l2 peer;
			socklen_t len = sizeof(peer);
			int c = accept4(att, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC);

			for (i = 0; i < MAX_CONNS && conns[i].fd >= 0; i++)
				;
			if (c >= 0 && i < MAX_CONNS) {
				conns[i] = (struct conn){ .fd = c, .sess = -1, .mtu = 23 };
				ba2str(&peer.l2_bdaddr, conns[i].peer);
				logmsg("%s: ATT channel open", conns[i].peer);
			} else if (c >= 0) {
				close(c);
			}
		}
		if (fds[2].revents) {
			int c = accept4(sdp, NULL, NULL, SOCK_CLOEXEC);

			if (c >= 0 && fork() == 0) {
				sdp_serve(c);
				_exit(0);
			}
			if (c >= 0)
				close(c);
		}
		for (i = 0; i < MAX_CONNS; i++) {
			struct conn *c = &conns[i];

			if (c->fd >= 0 && fds[3 + 2 * i].revents) {
				n = read(c->fd, buf, sizeof(buf));
				if (n <= 0)
					drop(c, "disconnected");
				else
					att_pdu(c, buf, n);
			}
			if (c->fd >= 0 && c->sess >= 0 && fds[4 + 2 * i].revents) {
				buf[0] = 0x1b; buf[1] = ext(H_TX); buf[2] = 0;
				n = read(c->sess, buf + 3, c->mtu - 3);
				if (n <= 0)
					drop(c, "session over");
				else if (write(c->fd, buf, 3 + n) < 0)
					drop(c, "disconnected");
			}
		}
	}
}
