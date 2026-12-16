// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btclient on a machine where nothing looks after the Bluetooth controller: no bluetoothd, no
 * btconsole serve. Then btclient does, for as long as it takes: through the kernel's management
 * socket it loads the keys of earlier pairings, turns the controller on, and with -P pairs. The
 * kernel does the pairing itself and keeps what it was given after btclient has gone, so the next
 * run finds the controller as this one left it and loads the same keys again.
 *
 * The keys are kept in bluetoothd's format (src/own.c has the details), in btclient's own
 * directory: <store>/<adapter>/<device>/info. Not in bluetoothd's: a machine may start bluetoothd
 * when it finds a pairing there (the ESP32-S31 image does at boot), and a pairing made here isn't
 * a reason to. Bluetoothd's keys are read too, so its pairings work while it doesn't run.
 *
 * Where something else has the controller, this touches nothing: the keys are in the kernel
 * already, and pairing is that program's business. The sign of it is an SDP server, which both
 * bluetoothd and btconsole serve run: L2CAP PSM 1 is taken.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "btclient.h"

/* The kernel's key records (include/net/bluetooth/mgmt.h); addr: 6 bytes and the address type. */
struct link_key { uint8_t addr[7], type, val[16], pin_len; } __attribute__((packed));
struct ltk { uint8_t addr[7], type, central, enc_size; uint16_t ediv; uint64_t rand; uint8_t val[16]; } __attribute__((packed));
struct irk { uint8_t addr[7], val[16]; } __attribute__((packed));

#define MAX_KEYS	16
#define PAIR_TRY_MS	5000
#define PAIR_TRIES	3
#define MAX_LTKS	28	/* what one management command holds */

static int mgmt = -1;
static unsigned hci_index;
static char dir[200];		/* <store>/<adapter> */

/* The devices whose keys the kernel got from us (own_setup(), own_pair()), and of which kind: own_knows(). */
static struct { uint8_t addr[6], kinds; } known[MAX_KEYS + MAX_LTKS];
static int n_known;

static void know(const uint8_t addr[6], int kinds)
{
	int i;

	for (i = 0; i < n_known && memcmp(known[i].addr, addr, 6); i++)
		;
	if (i == n_known) {
		if (n_known == (int)(sizeof(known) / sizeof(known[0])))
			return;
		memcpy(known[n_known++].addr, addr, 6);
		known[i].kinds = 0;
	}
	known[i].kinds |= (uint8_t)kinds;
}

int own_knows(const bdaddr_t *peer)
{
	int i;

	for (i = 0; i < n_known; i++)
		if (!memcmp(known[i].addr, peer->b, 6))
			return known[i].kinds;
	return 0;
}

/* A pairing under way: the device, and the keys the kernel has announced for it. */
static struct {
	int on;
	uint8_t peer[6];
	struct link_key lk;
	struct ltk ltk[2];
	struct irk irk;
	int has_lk, n_ltk, has_irk, le_type;
} pair;

#define getdents_(fd, buf, len)	syscall(SYS_getdents64, fd, buf, len)

/* ---- small things ---- */

static char *app(char *p, const char *s)
{
	size_t n = strlen(s);

	memcpy(p, s, n);
	return p + n;
}

/* V in decimal, without a 64-bit division (a library call on 32-bit machines). */
static char *app_u64(char *p, uint64_t v)
{
	char tmp[20];
	int n = 0, i;

	do {
		uint64_t q = 0;
		unsigned r = 0;

		for (i = 63; i >= 0; i--) {
			r = r << 1 | (unsigned)(v >> i & 1);
			q <<= 1;
			if (r >= 10) {
				r -= 10;
				q |= 1;
			}
		}
		tmp[n++] = (char)('0' + r);
		v = q;
	} while (v);
	while (n)
		*p++ = tmp[--n];
	return p;
}

static char *app_key(char *p, const uint8_t val[16])
{
	int i;

	for (i = 0; i < 16; i++) {
		*p++ = "0123456789ABCDEF"[val[i] >> 4];
		*p++ = "0123456789ABCDEF"[val[i] & 15];
	}
	return p;
}

/* ---- the key files ---- */

/* The value of KEY in [GROUP] of a key file's TEXT (it ends at the line's end), or NULL. */
static const char *info_get(const char *text, const char *group, const char *key)
{
	size_t gl = strlen(group), kl = strlen(key);
	const char *p = text;
	int in = 0;

	while (*p) {
		if (*p == '[')
			in = !strncmp(p + 1, group, gl) && p[1 + gl] == ']';
		else if (in && !strncmp(p, key, kl) && p[kl] == '=')
			return p + kl + 1;
		while (*p && *p != '\n')
			p++;
		if (*p)
			p++;
	}
	return NULL;
}

static uint64_t info_num(const char *text, const char *group, const char *key, uint64_t otherwise)
{
	const char *v = info_get(text, group, key);
	uint64_t n = 0;

	if (!v || *v < '0' || *v > '9')
		return otherwise;
	for (; *v >= '0' && *v <= '9'; v++)
		n = n * 10 + (uint64_t)(*v - '0');
	return n;
}

/* [GROUP] Key: 32 hex digits. 0, or -1. */
static int info_key(const char *text, const char *group, uint8_t val[16])
{
	const char *v = info_get(text, group, "Key");
	int i;

	if (!v)
		return -1;
	for (i = 0; i < 16; i++) {
		if (hex(v[2 * i]) < 0 || hex(v[2 * i + 1]) < 0)
			return -1;
		val[i] = (uint8_t)(hex(v[2 * i]) << 4 | hex(v[2 * i + 1]));
	}
	return 0;
}

static char *info_path(char *path, const char *in, const char *peer)
{
	char *p = app(path, in);

	*p++ = '/';
	p = app(p, peer);
	return p;
}

/* One device's keys, as bluetoothd's load_devices() takes them from its file. */
static void load_device(const char *in, const char *peer, struct link_key *lks, int *n_lk, struct ltk *ltks, int *n_ltk,
			struct irk *irks, int *n_irk)
{
	static const char *const groups[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey" };
	char text[4096], path[260];
	const char *v;
	bdaddr_t ba;
	uint8_t addr[7];
	ssize_t n;
	int fd, i;

	if (parse_addr(peer, &ba) < 0)
		return;
	/* a device that has keys already (from the store read before this one) keeps those */
	for (i = 0; i < *n_lk; i++)
		if (!memcmp(lks[i].addr, ba.b, 6))
			return;
	for (i = 0; i < *n_ltk; i++)
		if (!memcmp(ltks[i].addr, ba.b, 6))
			return;
	*app(info_path(path, in, peer), "/info") = 0;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0)
		return;
	text[n] = 0;
	memcpy(addr, ba.b, 6);
	v = info_get(text, "General", "AddressType");
	addr[6] = v && !strncmp(v, "static", 6) ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;

	if (*n_lk < MAX_KEYS && info_key(text, "LinkKey", lks[*n_lk].val) == 0) {
		struct link_key *k = &lks[(*n_lk)++];

		memcpy(k->addr, ba.b, 6);
		k->addr[6] = BDADDR_BREDR;
		k->type = (uint8_t)info_num(text, "LinkKey", "Type", 0);
		k->pin_len = (uint8_t)info_num(text, "LinkKey", "PINLength", 0);
	}
	for (i = 0; i < 3; i++) {
		struct ltk *k = &ltks[*n_ltk];

		if (*n_ltk >= MAX_LTKS || (i == 2 && info_get(text, groups[1], "Key")) || info_key(text, groups[i], k->val) < 0)
			continue;	/* SlaveLongTermKey: the older name of the one before it */
		memcpy(k->addr, addr, 7);
		k->central = i == 0;
		k->type = (uint8_t)info_num(text, groups[i], "Authenticated", 0);
		k->enc_size = (uint8_t)info_num(text, groups[i], "EncSize", 16);
		k->ediv = htole16((uint16_t)info_num(text, groups[i], "EDiv", 0));
		k->rand = htole64(info_num(text, groups[i], "Rand", 0));
		(*n_ltk)++;
	}
	if (*n_irk < MAX_KEYS && info_key(text, "IdentityResolvingKey", irks[*n_irk].val) == 0)
		memcpy(irks[(*n_irk)++].addr, addr, 7);
}

/* The keys of every device in <STORE>/<ADAPTER>. */
static void load_store(const char *store, const char *adapter, struct link_key *lks, int *n_lk,
		       struct ltk *ltks, int *n_ltk, struct irk *irks, int *n_irk)
{
	unsigned char ents[1024];
	char in[200];
	long n, at;
	int fd;

	*app(app(app(in, store), "/"), adapter) = 0;
	fd = open(in, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return;
	while ((n = getdents_(fd, ents, sizeof(ents))) > 0)
		for (at = 0; at < n; at += ents[at + 16] | ents[at + 17] << 8) {
			const char *name = (const char *)ents + at + 19;	/* struct linux_dirent64: d_name */

			if (strlen(name) == 17 && name[2] == ':')
				load_device(in, name, lks, n_lk, ltks, n_ltk, irks, n_irk);
		}
	close(fd);
}

/* The keys of the pairing just made, as a new info file for the device: what was there is replaced. */
static int store_keys(void)
{
	char text[1024], path[260], tmp[270], peer[18], *p = text, *end;
	const uint8_t *id = pair.n_ltk ? pair.ltk[0].addr : pair.has_lk ? pair.lk.addr : pair.peer;
	int fd, i, ok;

	*put_addr(peer, id) = 0;
	/* the directories, one by one: a machine that never had bluetoothd has none of them */
	end = info_path(path, dir, peer);
	*end = 0;
	for (p = path + 1; p <= end; p++)
		if (*p == '/' || p == end) {
			char c = *p;

			*p = 0;
			mkdir(path, 0700);
			*p = c;
		}
	*app(end, "/info") = 0;

	p = app(text, "[General]\nAddressType=");
	p = app(p, pair.le_type == BDADDR_LE_RANDOM ? "static\n" : "public\n");
	if (pair.has_lk) {
		p = app_key(app(p, "\n[LinkKey]\nKey="), pair.lk.val);
		p = app_u64(app(p, "\nType="), pair.lk.type);
		p = app_u64(app(p, "\nPINLength="), pair.lk.pin_len);
		*p++ = '\n';
	}
	for (i = 0; i < pair.n_ltk; i++) {
		const struct ltk *k = &pair.ltk[i];
		const char *groups[2] = { k->central ? "LongTermKey" : "PeripheralLongTermKey",
					  k->central ? NULL : "SlaveLongTermKey" };
		int g;

		for (g = 0; g < 2 && groups[g]; g++) {
			p = app(app(app(p, "\n["), groups[g]), "]\nKey=");
			p = app_key(p, k->val);
			p = app_u64(app(p, "\nAuthenticated="), k->type);
			p = app_u64(app(p, "\nEncSize="), k->enc_size);
			p = app_u64(app(p, "\nEDiv="), le16toh(k->ediv));
			p = app_u64(app(p, "\nRand="), le64toh(k->rand));
			*p++ = '\n';
		}
	}
	if (pair.has_irk) {
		p = app_key(app(p, "\n[IdentityResolvingKey]\nKey="), pair.irk.val);
		*p++ = '\n';
	}
	/* a new file beside it, then in its place: a write cut short leaves the old pairing, not half a key */
	*app(app(tmp, path), ".new") = 0;
	unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	ok = fd >= 0 && write_full(fd, text, (size_t)(p - text)) == 0 && fsync(fd) == 0;
	if (fd >= 0)
		close(fd);
	if (!ok || rename(tmp, path) < 0) {
		unlink(tmp);
		say("btclient: ", path, ": can't write it: the pairing won't outlast this controller's power\n", NULL);
		return -1;
	}
	return 0;
}

/* ---- scanning ---- */

#define SCAN_MS		5000
#define MAX_FOUND	16

/* The boxes a scan found: btconsole serve advertises the Nordic UART Service. */
static struct {
	int on;
	int n;
	struct {
		uint8_t addr[7];	/* the address, and its type */
		int8_t rssi;
		char name[40];
	} dev[MAX_FOUND];
} scan;

/* 6e400001-b5a3-f393-e0a9-e50e24dcca9e, as it is in an advertisement: the last byte first */
static const uint8_t nus_uuid[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
				      0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e };

/* A Device Found event's parameters: address (7), RSSI, flags (4), the advertisement's length (2), and it. */
static void found(const uint8_t *p, size_t n)
{
	const uint8_t *name = NULL;
	size_t end, i, k, nl = 0;
	int box = 0, at;

	if (n < 14 || p[6] == BDADDR_BREDR)
		return;
	end = 14 + (p[12] | p[13] << 8);
	if (end > n)
		return;
	for (i = 14; i + 1 < end && p[i]; i += p[i] + 1u) {
		const uint8_t *d = p + i + 2;
		size_t dl = p[i] - 1u;

		if (i + 1 + p[i] > end)
			break;
		if (p[i + 1] == 0x06 || p[i + 1] == 0x07)	/* 128-bit service UUIDs */
			for (k = 0; k + 16 <= dl; k += 16)
				box |= !memcmp(d + k, nus_uuid, 16);
		if (p[i + 1] == 0x08 || p[i + 1] == 0x09) {	/* its name, shortened or whole */
			name = d;
			nl = dl;
		}
	}
	for (at = 0; at < scan.n && memcmp(scan.dev[at].addr, p, 7); at++)
		;
	if (at == scan.n) {	/* new: only a box; one known already may send its name apart */
		if (!box || scan.n == MAX_FOUND)
			return;
		memset(&scan.dev[at], 0, sizeof(scan.dev[at]));
		memcpy(scan.dev[at].addr, p, 7);
		scan.n++;
	}
	scan.dev[at].rssi = (int8_t)p[7];
	if (name) {
		if (nl > sizeof(scan.dev[at].name) - 1)
			nl = sizeof(scan.dev[at].name) - 1;
		for (k = 0; k < nl; k++)	/* the device's words, on our terminal */
			scan.dev[at].name[k] = name[k] < 0x20 || name[k] == 0x7f ? '?' : (char)name[k];
		scan.dev[at].name[nl] = 0;
	}
}

/* ---- the management socket ---- */

/* An event that isn't the answer waited for: the keys of the pairing, and its question. */
/* Is ADDR the device being paired: the address asked for, or the identity it then gave for itself? */
static int pairing_with(const uint8_t *addr)
{
	return !memcmp(addr, pair.peer, 6) || (pair.has_irk && !memcmp(addr, pair.irk.addr, 6));
}

static void on_event(const uint8_t *buf, size_t n)
{
	unsigned ev = buf[0] | buf[1] << 8;
	const uint8_t *p = buf + 6;
	uint8_t hdr_and_addr[6 + 7] = { 0x1c, 0, (uint8_t)hci_index, (uint8_t)(hci_index >> 8), 7, 0 };

	if ((buf[2] | buf[3] << 8) != (int)hci_index)
		return;
	n -= 6;
	if (scan.on && ev == 0x0012) {
		found(p, n);
		return;
	}
	if (!pair.on)
		return;
	switch (ev) {
	case 0x000f:	/* User Confirmation Request: "just works" needs a yes; ours, for the device asked for */
		if (n < 7 || memcmp(p, pair.peer, 6))
			break;
		memcpy(hdr_and_addr + 6, p, 7);
		write_full(mgmt, hdr_and_addr, sizeof(hdr_and_addr));	/* User Confirmation Reply */
		break;
	case 0x0009:	/* New Link Key: store hint, then the key */
		if (n >= 1 + sizeof(pair.lk) && p[0] && pairing_with(p + 1)) {
			memcpy(&pair.lk, p + 1, sizeof(pair.lk));
			pair.has_lk = 1;
		}
		break;
	case 0x000a:	/* New Long Term Key: store hint, then the key; one for each role at most */
		if (n >= 1 + sizeof(pair.ltk[0]) && p[0] && pair.n_ltk < 2 && pairing_with(p + 1)) {
			memcpy(&pair.ltk[pair.n_ltk], p + 1, sizeof(pair.ltk[0]));
			pair.le_type = pair.ltk[pair.n_ltk++].addr[6];
		}
		break;
	case 0x0018:	/* New IRK: store hint, the private address it used, then identity address and key */
		if (n >= 7 + sizeof(pair.irk) && p[0] && (!memcmp(p + 1, pair.peer, 6) || !memcmp(p + 7, pair.peer, 6))) {
			memcpy(&pair.irk, p + 7, sizeof(pair.irk));
			pair.has_irk = 1;
		}
		break;
	}
}

/*
 * A command, and its answer within MS: the status (0: done), or -1. RSP gets the first 20 bytes of
 * what it returned. What else arrives meanwhile goes to on_event().
 */
static int cmd(unsigned op, const void *data, size_t len, int ms, uint8_t *rsp)
{
	uint8_t buf[6 + 2 + MAX_LTKS * sizeof(struct ltk)], ev[512];
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	ssize_t n;

	buf[0] = (uint8_t)op;
	buf[1] = (uint8_t)(op >> 8);
	buf[2] = (uint8_t)hci_index;
	buf[3] = (uint8_t)(hci_index >> 8);
	buf[4] = (uint8_t)len;
	buf[5] = (uint8_t)(len >> 8);
	if (len)
		memcpy(buf + 6, data, len);
	if (write(mgmt, buf, 6 + len) < 0)
		return -1;
	while (poll(&p, 1, ms) > 0) {
		n = read(mgmt, ev, sizeof(ev));
		if (n < 6)
			return -1;
		if (n >= 9 && (ev[0] | ev[1] << 8) <= 2 && (ev[6] | ev[7] << 8) == (int)op) {
			if (rsp) {
				memset(rsp, 0, 20);
				memcpy(rsp, ev + 9, n - 9 > 20 ? 20 : (size_t)(n - 9));
			}
			return ev[8];
		}
		on_event(ev, (size_t)n);
	}
	return -1;
}

static int set(unsigned op, int on)
{
	uint8_t v = (uint8_t)on;

	return cmd(op, &v, 1, 3000, NULL);
}

/*
 * Is an SDP server running on the adapter: PSM 1 taken at its address, or at any (bluetoothd's)?
 * 1, 0, or -1: not for us to find out (the PSM is root's), and then the controller isn't ours either.
 */
static int has_sdp(const bdaddr_t *adapter)
{
	int i, fd, r, e;

	for (i = 0; i < 2; i++) {
		struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(1) };

		if (i)
			a.l2_bdaddr = *adapter;
		fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);
		if (fd < 0)
			return 0;	/* no L2CAP sockets at all: nobody has one */
		r = bind(fd, (struct sockaddr *)&a, sizeof(a));
		e = errno;
		close(fd);
		if (r < 0 && e == EADDRINUSE)
			return 1;
		if (r < 0 && e != EADDRNOTAVAIL)
			return -1;
	}
	return 0;
}

int own_setup(int index, const char *store)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };
	struct link_key lks[MAX_KEYS];
	struct ltk ltks[MAX_LTKS];
	struct irk irks[MAX_KEYS];
	uint8_t buf[3 + MAX_LTKS * sizeof(struct ltk)], info[20], io = 3;	/* NoInputNoOutput */
	int n_lk = 0, n_ltk = 0, n_irk = 0, st;
	bdaddr_t adapter;
	char name[18];

	mgmt = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (mgmt < 0)
		return OWN_NOT_ROOT;	/* or no Bluetooth in this kernel: the connect says so */
	if (bind(mgmt, (struct sockaddr *)&a, sizeof(a)) < 0)
		goto not_ours;
	hci_index = (unsigned)index;
	/* Read Info: address (6), version, manufacturer (2), supported and current settings (4 each) */
	st = cmd(0x0004, NULL, 0, 3000, info);
	if (st) {
		char n[12];

		n[put_num(n, (unsigned)index)] = 0;
		/* Invalid Index for a device that exists: a program has it to itself (an HCI user channel) */
		if (st == 0x11)
			say("btclient: another program has adapter hci", n, " to itself (a proxy or scanner that "
			    "uses the adapter directly, such as ble-ha): stop that program first\n", NULL);
		else
			say("btclient: the kernel doesn't answer for adapter hci", n, "\n", NULL);
		close(mgmt);
		return OWN_FAILED;
	}
	memcpy(adapter.b, info, 6);
	st = has_sdp(&adapter);
	if (st < 0)
		goto not_ours;
	if (st) {
		close(mgmt);
		mgmt = -1;
		return OWN_THEIRS;
	}

	*put_addr(name, adapter.b) = 0;
	*app(app(app(dir, store), "/"), name) = 0;
	/* ours first: where both have a device, ours is the pairing made last */
	load_store(store, name, lks, &n_lk, ltks, &n_ltk, irks, &n_irk);
	if (strcmp(store, BLUEZ_STORE))
		load_store(BLUEZ_STORE, name, lks, &n_lk, ltks, &n_ltk, irks, &n_irk);
	/* keys, settings, then power: in bluetoothd's order, so the controller has them all as it comes up */
	buf[0] = 0;	/* no debug keys */
	buf[1] = (uint8_t)n_lk;
	buf[2] = 0;
	memcpy(buf + 3, lks, (size_t)n_lk * sizeof(lks[0]));
	cmd(0x0012, buf, 3 + (size_t)n_lk * sizeof(lks[0]), 3000, NULL);
	buf[0] = (uint8_t)n_ltk;
	buf[1] = 0;
	memcpy(buf + 2, ltks, (size_t)n_ltk * sizeof(ltks[0]));
	cmd(0x0013, buf, 2 + (size_t)n_ltk * sizeof(ltks[0]), 3000, NULL);
	buf[0] = (uint8_t)n_irk;
	memcpy(buf + 2, irks, (size_t)n_irk * sizeof(irks[0]));
	cmd(0x0030, buf, 2 + (size_t)n_irk * sizeof(irks[0]), 3000, NULL);
	for (st = 0; st < n_lk; st++)
		know(lks[st].addr, OWN_KEY_CLASSIC);
	for (st = 0; st < n_ltk; st++)
		know(ltks[st].addr, OWN_KEY_LE);
	/* what the controller hasn't got is refused, and then it isn't needed: an LE-only one has no simple pairing */
	set(0x000b, 1);		/* simple pairing */
	set(0x000d, 1);		/* low energy */
	if (info[10] & 8)	/* supported setting 11 */
		set(0x002d, 1);	/* secure connections */
	set(0x0009, 0);		/* not bondable, but for own_pair() */
	cmd(0x0018, &io, 1, 3000, NULL);
	if (set(0x0005, 1)) {
		say("btclient: the Bluetooth adapter doesn't switch on (rfkill?)\n", NULL);
		close(mgmt);
		return OWN_FAILED;
	}
	return OWN_OURS;
not_ours:
	close(mgmt);
	mgmt = -1;
	return OWN_NOT_ROOT;
}

int own_pair(const bdaddr_t *peer, int type)
{
	uint8_t cp[8], rsp[20];
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	uint8_t ev[512];
	ssize_t n;
	int st, tries;

	memcpy(cp, peer->b, 6);
	cp[6] = (uint8_t)type;
	cp[7] = 3;		/* NoInputNoOutput: "just works", as the box's side */
	set(0x0009, 1);		/* bondable: the keys are kept */
	/*
	 * A pairing takes a second or two. One that hasn't ended after PAIR_TRY_MS has most likely lost
	 * its first packet: the box's kernel can get that packet before it knows of the link and drop it
	 * ("ACL packet for unknown connection handle" in the box's log; seen on a 6.1 kernel, mostly when
	 * the pairing follows a scan). The kernel here would wait 30 s to give up, so the attempt is
	 * cancelled and made again.
	 */
	for (tries = 0; tries < PAIR_TRIES; tries++) {
		memset(&pair, 0, sizeof(pair));
		memcpy(pair.peer, peer->b, 6);
		pair.le_type = type == BDADDR_LE_RANDOM ? type : BDADDR_LE_PUBLIC;
		pair.on = 1;
		st = cmd(0x0019, cp, sizeof(cp), PAIR_TRY_MS, rsp);	/* Pair Device */
		if (st >= 0)
			break;
		cmd(0x001a, cp, 7, 3000, NULL);		/* Cancel Pair Device */
		cmd(0x0014, cp, 7, 3000, NULL);		/* Disconnect */
		while (poll(&p, 1, 500) > 0 && read(mgmt, ev, sizeof(ev)) >= 6)
			;	/* what the cancelled attempt still says */
	}
	/* the rest of the keys follow the answer: an identity key, the classic key an LE pairing derives */
	while (!st && poll(&p, 1, 1500) > 0 && (n = read(mgmt, ev, sizeof(ev))) >= 6)
		on_event(ev, (size_t)n);
	set(0x0009, 0);
	pair.on = 0;
	if (st) {
		char code[12];

		code[put_num(code, (unsigned)(st < 0 ? 0 : st))] = 0;
		say("btclient: pairing failed: ",
		    st < 0 ? "no answer from the box, three times (is it in pairing mode, and in range?)" :
		    st == 0x04 || st == 0x08 ? "no answer (is the box in pairing mode, and in range?)" :
		    st == 0x05 || st == 0x0b || st == 0x10 ? "the box refused (is it in pairing mode? does it have an old pairing with this machine? \"btconsole devices\" on the box)" :
		    st == 0x09 ? "paired already: remove the device's directory in the key store to pair again" :
		    "the kernel refused, with management status ", code, "\n", NULL);
		return -1;
	}
	/* the kernel has these now, kept or not: an LE pairing brings the classic key only where both ends derive it */
	know(peer->b, (pair.has_lk ? OWN_KEY_CLASSIC : 0) | (pair.n_ltk ? OWN_KEY_LE : 0));
	if (!pair.has_lk && !pair.n_ltk) {
		say("btclient: paired, but the kernel gave no key to keep: it lasts until this controller is switched off\n", NULL);
		return 0;
	}
	return store_keys();
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

int own_scan(const char *name, bdaddr_t *addr, int *type)
{
	uint8_t types = 0x06, ev[512];	/* LE, public and random addresses */
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	long long end = now_ms() + SCAN_MS, left;
	int i, match = -1, matches = 0, exact = 0;
	ssize_t n;

	memset(&scan, 0, sizeof(scan));
	scan.on = 1;
	if (cmd(0x0023, &types, 1, 3000, NULL)) {	/* Start Discovery */
		scan.on = 0;
		say("btclient: the scan didn't start (does this adapter do Bluetooth LE?)\n", NULL);
		return -1;
	}
	while (!exact && (left = end - now_ms()) > 0 && poll(&p, 1, (int)left) > 0) {
		n = read(mgmt, ev, sizeof(ev));
		if (n < 6)
			break;
		on_event(ev, (size_t)n);
		for (i = 0; name && i < scan.n; i++)	/* the name asked for: no need to go on */
			exact |= !strcmp(scan.dev[i].name, name);
	}
	cmd(0x0024, &types, 1, 3000, NULL);	/* Stop Discovery */
	scan.on = 0;

	if (!name) {
		for (i = 0; i < scan.n; i++) {
			char line[100], *l = put_addr(line, scan.dev[i].addr);
			int rssi = scan.dev[i].rssi;

			if (rssi < 0 && rssi > -128) {
				l = app(l, "  -");
				l = app_u64(l, (uint64_t)-rssi);
				l = app(l, " dBm");
			}
			l = app(app(l, "  "), scan.dev[i].name);
			*l++ = '\n';
			write_full(STDOUT_FILENO, line, (size_t)(l - line));
		}
		if (!scan.n)
			say("btclient: no btconsole box found (is it switched on, in range, and serving over Bluetooth LE?)\n", NULL);
		return 0;
	}
	/* the name itself, or a part of it (3 characters or more) that only one box has */
	for (i = 0; i < scan.n; i++) {
		if (!strcmp(scan.dev[i].name, name)) {
			match = i;
			matches = 1;
			break;
		}
		if (strlen(name) >= 3 && strstr(scan.dev[i].name, name)) {
			match = i;
			matches++;
		}
	}
	if (matches != 1) {
		say("btclient: ", matches ? "more than one box found with \"" : "no box found with the name \"", name,
		    "\" (btclient -S lists the boxes in range)\n", NULL);
		return -1;
	}
	memcpy(addr->b, scan.dev[match].addr, 6);
	*type = scan.dev[match].addr[6];
	return 0;
}
