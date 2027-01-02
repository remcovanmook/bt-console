// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The own backend (docs/DESIGN.md, "The backends"; built only with make OWN=1): with no bluetoothd, the daemon owns one
 * controller through the kernel's management socket:
 *
 * - settings, advertising, saying yes to pairings while pairing mode is open, and the keys, kept
 *   where bluetoothd keeps them (opt.storage, /var/lib/bluetooth), so either can take over
 * - the SDP server (sdp.c) and the GATT server on LE (gattd.c)
 * - holding the RFCOMM channels of bluetoothd's profiles for a second, as bluetoothd does
 *
 * The kernel does HCI, L2CAP, RFCOMM and the pairing itself. links.c follows the links, for both
 * backends.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "enrol.h"
#include "ev.h"
#include "given.h"
#include "ondemand.h"
#include "givenkeys.h"
#include "link.h"
#include "own.h"
#include "peers.h"
#include "util.h"

#define MAX_KEYS		32

unsigned own_index;
bdaddr_t own_addr;
char own_addr_str[18];
const char *own_name;
unsigned own_class;
int own_ll_privacy;

static int mgmt = -1;
#define storage		opt.storage
#define adapter_str	own_addr_str
#define hci_index	own_index
#define adapter		own_addr
#define dev_class	own_class
#define ll_privacy	own_ll_privacy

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
/*
 * The kernel takes a management command of 1028 bytes at most: 28 long-term keys (36 bytes each),
 * where 40 link keys and 44 identity keys fit. One more and the whole load is refused, and no
 * device gets in over LE. Kernels that let the socket's limit be raised (mgmt_open) take MAX_KEYS.
 */
#define LTKS_DEFAULT		28
static int max_ltk = LTKS_DEFAULT, more_ltk;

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
	/* on disk before it replaces the old one: a power cut mustn't cost the bond */
	if (fflush(out) || fsync(fd) < 0 || fclose(out) || rename(tmp, path) < 0)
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

	if (info_get(peer, group, "Key", key, sizeof(key)) < 0 || strlen(key) < 32)
		return 0;
	if (n_ltk >= max_ltk) {
		if (!more_ltk++)
			logmsg("%s: its long-term key isn't loaded, nor those after it: the kernel takes %d at a time. "
			       "These devices can't connect over LE until others are removed (btconsole devices remove)",
			       peer, max_ltk);
		return 0;
	}
	if (unhex(key, k->val, 16) < 0)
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

/* Keys that devices were given for as long as they are connected (given.c): in no file. */
static struct { char peer[18]; int is_static; uint8_t le[16]; } lent[16];

static void load_lent(void)
{
	size_t i;

	for (i = 0; i < sizeof(lent) / sizeof(lent[0]); i++) {
		struct ltk *k = &ltks[n_ltk];

		if (!lent[i].peer[0] || n_ltk >= max_ltk)
			continue;
		memset(k, 0, sizeof(*k));
		set_addr(k->addr, lent[i].peer, lent[i].is_static ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC);
		k->type = 3;		/* Secure Connections, authenticated */
		k->enc_size = 16;
		memcpy(k->val, lent[i].le, 16);
		n_ltk++;
	}
}

static void load_keys(void)
{
	char dir[512];
	struct dirent *e;
	DIR *d;

	n_lk = n_ltk = n_irk = more_ltk = 0;
	load_lent();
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
	struct mgmt_hdr h = { htole16(op), htole16(hci_index), htole16(len) };
	struct iovec iov[2] = { { &h, sizeof(h) }, { (void *)data, len } };

	if (writev(mgmt, iov, len ? 2 : 1) < 0)
		logmsg("mgmt 0x%04x: %s", op, strerror(errno));
}

static unsigned again_timer;
static void keys_again(void *ud);
static long long pair_until;
static char pair_who[18];	/* the device whose pairing closed pairing mode: the rest of its keys still come */

/*
 * A new key for WHO (ADDR: its address and type): not kept if pairing mode has closed, for
 * another device, while this one was still pairing. The first device to pair is the one that was
 * let in; a second one, accepted while the window was open, would be bonded behind its back.
 * QUIET for the identity key, which comes before the others: they say it and unpair.
 */
static int key_unwanted(const char *who, const uint8_t *addr, int quiet)
{
	uint8_t cp[8];

	if (pair_until || !strcmp(who, pair_who) || has_keys(who, 0) || has_keys(who, 1))
		return 0;
	if (quiet)
		return 1;
	logmsg("pairing: %s was still pairing when pairing mode closed: its key isn't kept, and it is unpaired", who);
	memcpy(cp, addr, 7);
	cp[7] = 1;	/* and disconnected */
	mgmt_send(0x001b, cp, 8);
	return 1;
}

/*
 * A new key for WHO, which has keys here already and isn't the device this pairing mode let in:
 * a pairing on the bearer it has no key for. The kernel accepts one without asking where it has
 * no key of that kind (a "just works" pairing, with pairing mode open), and keys are kept by
 * address: the new one would stand beside the device's own, with its access list line and its
 * enrolment, for whoever used its address. Not kept; unpaired on that bearer, which takes the
 * new key from the kernel and leaves the device's own.
 */
static void undo_claim(const char *who, const uint8_t *addr, const char *what)
{
	uint8_t cp[8];

	logmsg("pairing: %s for %s, which is paired here already: not kept. That pairing is undone and the device's "
	       "links are dropped (\"btconsole devices remove\" it first to pair it again)", what, who);
	/*
	 * Until the kernel has the stored keys again, and nothing else: the pairing that used this
	 * address may have left a key, or an identity, of its own there, and a link that goes by the
	 * address. So nothing starts as this device meanwhile, what it has open ends, and every link
	 * to the address goes: the device's own too, which comes back with its own key.
	 */
	bond_block(who, 5000);
	peers_drop(who);
	memcpy(cp, addr, 7);
	cp[7] = 1;	/* and disconnected */
	mgmt_send(0x001b, cp, 8);
	mgmt_send(0x0014, addr, 7);	/* a second link to the address, if there is one */
	if (!again_timer)
		again_timer = ev_after(1000, keys_again, NULL);
	control_pair_event(0, "refused %s", who);
}

/* Is WHO a device with keys here that this pairing mode didn't let in: one whose address somebody uses? */
static int claimed(const char *who)
{
	return strcmp(who, pair_who) && (has_keys(who, 0) || has_keys(who, 1));
}

static int key_beside(const char *who, const uint8_t *addr)
{
	if (!claimed(who))
		return 0;
	undo_claim(who, addr, "a new key");
	return 1;
}

static void pairing_done(const char *who);
static void kick(void);

static int adapter_added;	/* Index Added for ours: set it up (again) */
static int gone;		/* Index Removed for ours: it may come back under another index */
static int candidate = -1;	/* an index added while ours is gone: ours, renumbered? */
static void hci_watch_close(void), hci_watch_open(void);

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

	if (index != hci_index) {
		if (ev == 0x0004 && gone) {
			candidate = index;
			kick();
		}
		return;
	}
	/* the kernel sends whole events; this is so a short one can't read what an earlier one left */
	if (n < 6 || 6 + plen > (size_t)n || plen < mgmt_event_min(ev))
		return;
	switch (ev) {
	case 0x0004:	/* Index Added: after its driver's setup (firmware) is done, or bound again */
		adapter_added = 1;
		gone = 0;
		kick();
		break;
	case 0x0005:	/* Index Removed */
		logmsg("hci%u: gone: waiting for it to come back", hci_index);
		gone = 1;
		hci_watch_close();
		break;
	case 0x000f: {	/* User Confirmation Request: address (7), "just works" hint, value */
		/*
		 * As bluetoothd's device_confirm_passkey(): a device that has keys already doesn't pair
		 * again through "just works" (JustWorksRepairing = never); any other is the agent's to
		 * decide, which is pairing mode's yes while it is open. Outside it there is no agent and
		 * bluetoothd refuses (user_confirm_request_callback).
		 */
		int again;

		addr_str(p, who);	/* for the log, whatever the hint says */
		/* keys of either kind: they are kept by address, so a pairing on the other bearer would
		 * put a stranger's key beside the device's own, with its access list line and enrolment */
		again = p[7] && (has_keys(who, 0) || has_keys(who, 1));

		logmsg("pairing: %s asks to pair: %s", who, again ? "refused: paired here already; \"btconsole devices remove\" it first" :
		       pair_until ? "accepted (pairing mode)" : "refused: pairing mode is closed");
		mgmt_send(again || !pair_until ? 0x001d : 0x001c, p, 7);
		if (again)	/* so btconsole pairing can say what to do */
			control_pair_event(0, "refused %s", who);
		break;
	}
	case 0x000e:	/* PIN Code Request, User Passkey Request: a box with no keyboard can't */
	case 0x0010:
		logmsg("pairing: %s asks for a %s: refused", addr_str(p, who), ev == 0x000e ? "PIN" : "passkey");
		mgmt_send(ev == 0x000e ? 0x0017 : 0x001f, p, 7);
		break;
	case 0x0009: {	/* New Link Key: store hint, address, type, key, PIN length */
		int keep;

		addr_str(p + 1, who);
		keep = p[0] && !key_beside(who, p + 1) && !key_unwanted(who, p + 1, 0);
		logmsg("pairing: link key for %s (type %u)%s", who, p[8], keep ? ": stored" : "");
		/* a key that isn't to be kept, for a device that has keys: the kernel uses it all the same,
		 * on a link sessions would take for the bonded device's (kernels before 5.7 pair again
		 * with a known address without asking; a pairing without bonding is another way) */
		if (!p[0] && claimed(who))
			undo_claim(who, p + 1, "a link key that isn't kept");
		if (keep) {
			info_set_key(who, "LinkKey", p + 9);
			info_set_num(who, "LinkKey", "Type", p[8]);
			info_set_num(who, "LinkKey", "PINLength", p[25]);
			store_name(who);
			pairing_done(who);
		}
		break;
	}
	case 0x000a: {	/* New Long Term Key: store hint, then a struct ltk */
		const struct ltk *k = (const struct ltk *)(p + 1);
		const char *groups[] = { k->central ? "LongTermKey" : "PeripheralLongTermKey",
					 k->central ? NULL : "SlaveLongTermKey" };
		/* a key for a private address is of no use later (bluetoothd: new_long_term_key_callback) */
		int keep = p[0] && !(k->addr[6] == BDADDR_LE_RANDOM && (k->addr[5] & 0xc0) != 0xc0), i;

		addr_str(k->addr, who);
		keep = keep && !key_beside(who, k->addr) && !key_unwanted(who, k->addr, 0);
		logmsg("pairing: long-term key for %s (type %u, %s)%s", who, k->type, k->central ? "central" : "peripheral",
		       keep ? ": stored" : "");
		if (!p[0] && claimed(who))	/* as for a link key, above */
			undo_claim(who, k->addr, "a long-term key that isn't kept");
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
	{
		/* an identity that is a paired device's, claimed in another pairing: its key and address
		 * type stay as they are (the long-term key that follows says so, and undoes it) */
		int theirs = claimed(who);
		int keep = p[0] && !theirs && !key_unwanted(who, p + 7, 1);

		logmsg("pairing: identity key for %s%s", who, keep ? ": stored" : "");
		if (theirs) {
			/*
			 * A pairing that names a paired device's address as its own identity. The kernel
			 * takes its word: the link now goes by that address, whether a key follows or not,
			 * and whether anything is to be kept or not. Undone here and now, and the link that
			 * came from the private address too.
			 */
			uint8_t used[7];

			memcpy(used, p + 1, 6);
			used[6] = BDADDR_LE_RANDOM;
			mgmt_send(0x0014, used, 7);
			undo_claim(who, p + 7, "an identity");
		}
		if (keep) {
			info_set_key(who, "IdentityResolvingKey", p + 14);
			info_set_type(who, p[13]);
		}
		break;
	}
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
				char *c;

				snprintf(names[next_name].name, sizeof(names[0].name), "%.*s", p[i] - 1, (const char *)p + i + 2);
				/* the device says what its name is: a newline would be a line of its own in the key file */
				for (c = names[next_name].name; *c; c++)
					if ((unsigned char)*c < 0x20 || *c == 0x7f)
						*c = ' ';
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
		if (n < 6)
			continue;
		/* Command Complete or Status for it; anything else is an event, the short ones too
		 * (Index Added and Removed are six bytes, and the adapter's coming and going) */
		if (n >= 9 && (buf[0] | buf[1] << 8) <= 2 && (buf[6] | buf[7] << 8) == op) {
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

static int mgmt_open(void)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };

	mgmt = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (mgmt < 0 || bind(mgmt, (struct sockaddr *)&a, sizeof(a)) < 0) {
		logmsg("management socket: %s", strerror(errno));
		if (mgmt >= 0)
			close(mgmt);
		mgmt = -1;
		return -1;
	}
	{	/* room for MAX_KEYS long-term keys in one command, where the kernel allows it */
		uint16_t mtu = 2048;

		max_ltk = setsockopt(mgmt, SOL_BLUETOOTH, BT_SNDMTU, &mtu, sizeof(mtu)) == 0 ? MAX_KEYS : LTKS_DEFAULT;
	}
	return 0;
}

static int sc_supported;

/*
 * Wait until the kernel offers the adapter: the daemon may start when the device appears,
 * while its driver may still be loading firmware, and until that is done every command gets
 * Invalid Index. bluetoothd waits for Index Added the same way. Then its address, as the kernel
 * has it (the device's own may still read 00:00:00:00:00:00 at that point).
 */
static int adapter_wait(int limit_ms)
{
	struct pollfd p = { .fd = mgmt, .events = POLLIN };
	long long until = limit_ms ? now_ms() + limit_ms : 0;
	uint8_t buf[1024];
	int st, said = 0;
	ssize_t n;

	/* Read Info: address (6), version, manufacturer (2), supported and current settings (4 each), class (3) */
	while ((st = mgmt_cmd(0x0004, NULL, 0, NULL)) != 0) {
		if (!said++)
			logmsg("hci%u: not ready (status 0x%02x): waiting for it", hci_index, st < 0 ? 0xff : st);
		if (until && now_ms() >= until)
			return -1;	/* the caller is the daemon's loop, which has more to do: it asks again */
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
	return 0;
}

/*
 * Keys, settings, the advertisement, then power: in bluetoothd's order, so an adapter that comes
 * up powered off has them all before it goes on. It is never powered off here: some controllers
 * (an RTL8822CS on UART) lose the firmware patch their driver loaded when they are, and run
 * their ROM code after.
 */
/* The three key lists (load_keys()) to the kernel: each command replaces what it had of that kind. */
static void keys_to_kernel(void)
{
	/* the largest of the three key lists: 32 long-term keys are 1154 bytes */
	uint8_t buf[3 + MAX_KEYS * sizeof(ltks[0])];

	_Static_assert(sizeof(lks[0]) <= sizeof(ltks[0]) && sizeof(irks[0]) <= sizeof(ltks[0]), "buf");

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
}

/*
 * After a pairing that was undone (key_beside()): the kernel may have dropped more than the key
 * that wasn't wanted (a key of the same kind that the new one had replaced, an identity key), and
 * the device whose address was used would find its own gone. What is stored is what holds: given
 * to the kernel again, a moment later, from the loop and not from inside the event.
 */
static void keys_again(void *ud)
{
	again_timer = 0;
	if (mgmt < 0 || gone)
		return;
	load_keys();
	keys_to_kernel();
	logmsg("keys loaded again, after a pairing that was undone");
}

static void adapter_setup(void)
{
	uint8_t on = 1, off = 0, io = 3, buf[4], name[260];

	keys_to_kernel();
	logmsg("keys loaded: %d link keys, %d long-term keys, %d identity keys", n_lk, n_ltk, n_irk);

	mgmt_cmd(0x000b, &on, 1, "simple pairing");
	mgmt_cmd(0x000d, &on, 1, "low energy");
	if (sc_supported)	/* bluetoothd's SecureConnections = on */
		mgmt_cmd(0x002d, &on, 1, "secure connections");
	mgmt_cmd(0x0007, opt.rfcomm && opt.connectable ? &on : &off, 1, opt.rfcomm && opt.connectable ? "connectable" : "connectable off");
	/* not pairable but in pairing mode: bluetoothd's Pairable=false, which leaves bondable off */
	/* bondable only in pairing mode: which may be open, when this is a controller that came back */
	mgmt_cmd(0x0009, pair_until ? &on : &off, 1, pair_until ? "bondable" : "bondable off");
	mgmt_cmd(0x0006, (uint8_t[3]){ 0 }, 3, "discoverable off");
	mgmt_cmd(0x0018, &io, 1, "io capability");
	memset(name, 0, sizeof(name));
	snprintf((char *)name, 249, "%s", own_name);	/* no short name, as bluetoothd's set_name() */
	mgmt_cmd(0x000f, name, sizeof(name), "name");

	buf[0] = 0;
	mgmt_cmd(0x003f, buf, 1, NULL);	/* whatever bluetoothd left, if anything */
	hci_watch_open();
	advertise(pair_until != 0);
	mgmt_cmd(0x0005, &on, 1, "power on");
	/*
	 * LL Privacy, as bluetoothd sees it when it builds its table: the kernel turns it on with the
	 * identity keys and power, after adapter_wait() read the settings.
	 */
	if (mgmt_cmd(0x0004, NULL, 0, NULL) == 0)
		ll_privacy = mgmt_rsp[15] >> 6 & 1;
}

/*
 * Whether advertising took. mgmt says yes to Add Advertising before the kernel has sent the
 * controller the commands, and doesn't say when those fail: an RTL8851BU refused the enable after
 * a restart (status unknown to the kernel, -ENOSYS) and the box was invisible over LE, though the
 * log said it advertised. So the daemon reads the controller's answers to those commands itself,
 * on a raw HCI socket that only sees Command Complete and Command Status, and on a refusal removes
 * the advertisement and adds it again, a second later, up to ADV_TRIES times.
 */
#define ADV_TRIES	3
#define HCI_CHANNEL_RAW	0
#define SOL_HCI		0
#define HCI_FILTER	2
struct hci_filter { uint32_t type_mask; uint32_t event_mask[2]; uint16_t opcode; };

static int hci_watch = -1;
static enum { ADV_OFF, ADV_ASKED, ADV_ON, ADV_REFUSED } adv_state;
static int adv_tries, adv_discoverable;
static unsigned adv_timer;
static void adv_add(int discoverable);

static int is_adv_opcode(unsigned op)
{
	return (op >= 0x2035 && op <= 0x2039) || (op >= 0x2006 && op <= 0x200a);
}

static void adv_retry(void *ud)
{
	adv_timer = 0;
	mgmt_cmd(0x003f, (uint8_t[1]){ 1 }, 1, NULL);
	adv_add(adv_discoverable);
}

static void on_hci(int fd, short revents, void *ud)
{
	uint8_t b[260];
	ssize_t n = read(fd, b, sizeof(b));
	unsigned op, st;

	if (n < 7 || b[0] != 0x04)
		return;
	if (b[1] == 0x0e)		/* Command Complete: ncmd, opcode, status */
		op = b[4] | b[5] << 8, st = b[6];
	else if (b[1] == 0x0f)		/* Command Status: status, ncmd, opcode */
		op = b[5] | b[6] << 8, st = b[3];
	else
		return;
	if (!is_adv_opcode(op) || adv_state == ADV_OFF)
		return;
	if (!st) {
		if ((op == 0x2039 || op == 0x200a) && adv_state == ADV_ASKED)
			adv_state = ADV_ON;
		return;
	}
	adv_state = ADV_REFUSED;
	if (adv_timer)
		return;
	if (adv_tries < ADV_TRIES) {
		logmsg("hci%u: the controller refused advertising (command 0x%04x, status 0x%02x): trying again",
		       hci_index, op, st);
		adv_timer = ev_after(1000, adv_retry, NULL);
	} else
		logmsg("hci%u: the controller refused advertising (command 0x%04x, status 0x%02x) %d times: "
		       "not advertising, so not found over LE (btconsole reload tries again)", hci_index, op, st, adv_tries);
}

static void hci_watch_close(void)
{
	if (hci_watch < 0)
		return;
	ev_del(hci_watch);
	close(hci_watch);
	hci_watch = -1;
}

static void hci_watch_open(void)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = hci_index, .hci_channel = HCI_CHANNEL_RAW };
	struct hci_filter f = { .type_mask = 1 << 4, .event_mask = { 1u << 0x0e | 1u << 0x0f, 0 } };

	hci_watch_close();
	hci_watch = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (hci_watch < 0 || bind(hci_watch, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    setsockopt(hci_watch, SOL_HCI, HCI_FILTER, &f, sizeof(f)) < 0) {
		logmsg("hci%u: can't watch the controller's answers (%s): advertising unchecked", hci_index, strerror(errno));
		if (hci_watch >= 0)
			close(hci_watch);
		hci_watch = -1;
		return;
	}
	ev_add(hci_watch, POLLIN, on_hci, NULL);
}

/*
 * The advertisement bluetoothd makes of the bluetoothd backend's (Type peripheral, the service's UUID,
 * Includes local-name): the UUID alone, and flags connectable, discoverable while the adapter is,
 * and local name (0x40), with which the kernel puts the adapter's name in the scan response,
 * shortened if it doesn't fit (advertising.c: get_adv_flags(), generate_scan_rsp()).
 */
static void advertise(int discoverable)
{
	adv_tries = 0;
	if (adv_timer)
		ev_cancel(adv_timer);
	adv_timer = 0;
	adv_add(discoverable);
}

/*
 * Add Advertising (BUF, as for 0x003e) as Add Extended Advertising Parameters and Data, which
 * take an interval: every ADV_MIN_MS to ADV_MAX_MS, not the kernel's 1.28 s, since a client's LE
 * connection waits for an advertisement. -1 where the kernel has no such commands (before 5.11).
 */
static int adv_ext(const uint8_t *buf, size_t len)
{
	uint32_t flags = (buf[1] | buf[2] << 8 | buf[3] << 16 | (uint32_t)buf[4] << 24) | 1u << 14;	/* INTERVALS */
	uint32_t lo = ADV_MIN_MS * 8 / 5, hi = ADV_MAX_MS * 8 / 5;	/* in 0.625 ms */
	uint8_t p[18] = { buf[0], flags, flags >> 8, flags >> 16, flags >> 24, 0, 0, 0, 0,
			  lo, lo >> 8, lo >> 16, lo >> 24, hi, hi >> 8, hi >> 16, hi >> 24, 127 };	/* tx power: no preference */
	uint8_t d[3 + 18 + 31];

	if (mgmt_cmd(0x0054, p, sizeof(p), NULL) != 0)
		return -1;
	d[0] = buf[0];
	d[1] = buf[9];
	d[2] = buf[10];
	memcpy(d + 3, buf + 11, len - 11);
	return mgmt_cmd(0x0055, d, 3 + len - 11, "advertising");
}

static void adv_add(int discoverable)
{
	uint8_t buf[11 + 18 + 31] = { 1, 0x01 | (discoverable ? 0x02 : 0) | 0x40, 0, 0, 0, 0, 0, 0, 0, 18, 0,
				      17, 0x07, 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5,
				      0x01, 0x00, 0x40, 0x6e };	/* instance 1, flags, ..., advert length 18: the UUID */
	size_t len = 11 + 18, nl;

	if (!gatt_service_is_on() || (!on_air() && !discoverable)) {	/* nothing to advertise: bluetoothd advertises only what is registered */
		adv_state = ADV_OFF;
		mgmt_cmd(0x003f, (uint8_t[1]){ 1 }, 1, NULL);
		return;
	}
	adv_discoverable = discoverable;
	adv_tries++;
	adv_state = ADV_ASKED;
	/*
	 * The name (--name, else the adapter's) in the scan response ourselves, as bluetoothd does with
	 * a LocalName (generate_scan_rsp(), serialize_name()): with the local-name flag the kernel
	 * shortens any name over 10 bytes to its first 10 (eir_append_local_name(),
	 * HCI_MAX_SHORT_NAME_LENGTH), and "rock-5b-plus" is found as "rock-5b-pl". 29 bytes fit.
	 */
	{
		const char *nm = opt.name ? opt.name : own_name;

		nl = strlen(nm) > 29 ? 29 : strlen(nm);
		buf[1] &= ~0x40;
		buf[10] = nl + 2;
		buf[len++] = nl + 1;
		buf[len++] = nl < strlen(nm) ? 0x08 : 0x09;
		memcpy(buf + len, nm, nl);
		len += nl;
	}
	if (adv_ext(buf, len) == 0 || mgmt_cmd(0x003e, buf, len, "advertising") == 0) {
		if (adv_tries == 1)
			logmsg("hci%u: advertising as %s%s", hci_index, opt.name ? opt.name : own_name,
			       discoverable ? ", discoverable" : "");
	} else
		adv_state = ADV_REFUSED;
}

/*
 * ---- pairing mode ----
 *
 * The policy of btconsole pairing, without D-Bus: pairable (bondable) and discoverable for a
 * while, the first device that pairs is accepted and closes it, a device with keys already is
 * refused. Asked for on the control socket ("pair", control.c), which hears how it goes.
 */
static unsigned pair_timer;

static void pairing_close(const char *why, const char *who)
{
	uint8_t off = 0;

	if (!pair_until)
		return;
	pair_until = 0;
	ev_cancel(pair_timer);
	pair_timer = 0;
	mgmt_cmd(0x0009, &off, 1, "bondable off");
	mgmt_cmd(0x0006, (uint8_t[3]){ 0 }, 3, "discoverable off");
	advertise(0);
	logmsg("pairing mode closed (%s%s%s)", why, who ? " " : "", who ? who : "");
	if (who)
		control_pair_event(1, "paired %s", who);
	else
		control_pair_event(1, "closed %s", why);
}

static void pairing_done(const char *who)
{
	if (pair_until)
		snprintf(pair_who, sizeof(pair_who), "%s", who);
	pairing_close("paired with", who);
}

static void pair_timeout(void *ud)
{
	pair_timer = 0;
	pairing_close("timeout", NULL);
}

int own_pair_open(unsigned secs, int ble, char *why, size_t len)
{
	uint8_t on = 1, d[3] = { 1, secs & 0xff, secs >> 8 };

	if (pair_until)
		return snprintf(why, len, "pairing mode is open already"), -1;
	if (mgmt < 0)
		return snprintf(why, len, "no adapter"), -1;
	/* discoverable over BLE only needs the advertisement: a controller without LE refuses it */
	if (ble && ((adv_state == ADV_OFF && (on_air() || !gatt_service_is_on())) || adv_state == ADV_REFUSED)) {
		logmsg("pairing mode: discoverable over classic too: hci%u isn't advertising the console "
		       "(no BLE on the controller?)", hci_index);
		ble = 0;
	}
	pair_who[0] = 0;
	pair_until = now_ms() + secs * 1000L;
	pair_timer = ev_after(secs * 1000L, pair_timeout, NULL);
	mgmt_cmd(0x0009, &on, 1, "bondable");
	if (!ble)	/* BLE only: classic stays connectable, the advertisement alone says discoverable */
		mgmt_cmd(0x0006, d, 3, "discoverable");	/* the kernel ends it itself after secs */
	advertise(1);
	logmsg("pairing mode open for %u s%s: pair from the other device now", secs,
	       ble ? ", discoverable over BLE only" : "");
	return 0;
}

void own_pair_stop(void)
{
	pairing_close("as asked", NULL);
}

long long own_pair_left(void)
{
	return pair_until ? pair_until - now_ms() : 0;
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

/* As bluetoothd's RemoveDevice, and btconsole devices remove's enrolment: 1, or 0 if unknown. */
int own_remove(const char *peer)
{
	char path[512], file[800], v[8];
	uint8_t cp[8];
	struct dirent *e;
	bdaddr_t ba;
	DIR *d;
	int type;

	info_path(peer, path, sizeof(path), NULL);
	if (str2ba(peer, &ba) < 0 || !(d = opendir(path)))
		return 0;
	peers_drop(peer);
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
	load_keys();	/* so that keys loaded again after a reset don't bring it back */
	logmsg("%s: removed", peer);
	return 1;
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

#define MAX_HOLDS	16	/* listeners for what is held and refused */
#define MAX_HELD	16
static struct { int fd; unsigned channel; } holds[MAX_HOLDS];
static struct { int fd; unsigned timer; } held[MAX_HELD];
static int n_holds;

static void hold_expire(void *ud)
{
	int k = (int)(intptr_t)ud;

	close(held[k].fd);	/* the kernel refuses it */
	held[k].fd = -1;
	held[k].timer = 0;
}

static void on_hold(int fd, short revents, void *ud)
{
	int i = (int)(intptr_t)ud, s = accept4(fd, NULL, NULL, SOCK_CLOEXEC), k;

	if (s < 0)
		return;
	for (k = 0; k < MAX_HELD && held[k].fd >= 0; k++)
		;
	if (k == MAX_HELD) {
		close(s);
		return;
	}
	logmsg("RFCOMM channel %u: held, refused in %d ms, as bluetoothd does", holds[i].channel, HOLD_MS);
	held[k].fd = s;
	held[k].timer = ev_after(HOLD_MS, hold_expire, (void *)(intptr_t)k);
}

static void hold_listen(void)
{
	int defer = 1, fd;
	size_t i;

	for (i = 0; i < MAX_HELD; i++)
		held[i].fd = -1;
	for (i = 0; i < sizeof(held_channels) && n_holds < MAX_HOLDS; i++) {
		struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_bdaddr = adapter, .rc_channel = held_channels[i] };

		if (held_channels[i] == opt.channel)
			continue;
		fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
		if (fd < 0)
			continue;
		if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
		    setsockopt(fd, SOL_BLUETOOTH, BT_DEFER_SETUP, &defer, sizeof(defer)) < 0 || listen(fd, 4) < 0) {
			close(fd);
			continue;
		}
		holds[n_holds].fd = fd;
		holds[n_holds].channel = held_channels[i];
		ev_add(fd, POLLIN, on_hold, (void *)(intptr_t)n_holds);
		n_holds++;
	}
}

static void hold_close(void)
{
	int i;

	for (i = 0; i < n_holds; i++) {
		ev_del(holds[i].fd);
		close(holds[i].fd);
	}
	n_holds = 0;
	for (i = 0; i < MAX_HELD; i++)
		if (held[i].fd >= 0) {
			ev_cancel(held[i].timer);
			close(held[i].fd);
			held[i].fd = -1;
		}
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

#undef adapter

/* ---- the backend's entry points ---- */

int own_info_get(const char *peer, const char *group, const char *key, char *out, size_t len)
{
	return info_get(peer, group, key, out, len);
}

void own_info_set_num(const char *peer, const char *group, const char *key, unsigned long long v)
{
	info_set_num(peer, group, key, v);
}

int own_set_key(const char *peer, int is_static, const uint8_t *le, int store, char *why, size_t len)
{
	size_t i, at = sizeof(lent) / sizeof(lent[0]);
	struct lk_addr a;
	const char *y;

	for (i = 0; i < sizeof(lent) / sizeof(lent[0]); i++) {
		if (!strcasecmp(lent[i].peer, peer))
			explicit_bzero(&lent[i], sizeof(lent[i]));
		if (!lent[i].peer[0] && at == sizeof(lent) / sizeof(lent[0]))
			at = i;
	}
	if (le && store) {
		if (lk_addr_parse(peer, &a, &y) < 0)
			return snprintf(why, len, "%s", y), -1;
		a.is_static = (uint8_t)is_static;
		if (gk_write_info(storage, adapter_str, &a, le) < 0)
			return snprintf(why, len, "its key file: %s", strerror(errno)), -1;
	} else if (le) {
		if (at == sizeof(lent) / sizeof(lent[0]))
			return snprintf(why, len, "too many devices"), -1;
		snprintf(lent[at].peer, sizeof(lent[at].peer), "%s", peer);
		lent[at].is_static = is_static;
		memcpy(lent[at].le, le, 16);
	}
	if (mgmt < 0 || gone)
		return 0;	/* loaded when the adapter is back */
	load_keys();
	keys_to_kernel();
	return 0;
}

int own_has_keys(const char *peer, int type)
{
	if (type && given_admit(peer) == 0)
		return 0;
	return !bond_blocked(peer) && has_keys(peer, type);
}

/*
 * Index Added for another index while ours is gone: the same controller under another number,
 * as after a USB reset that renumbered it, if its address is ours. Then it is ours from now on.
 */
static void adapter_back(void *ud);

static void adopt(unsigned index)
{
	unsigned old = hci_index;

	hci_index = index;
	if (mgmt_cmd(0x0004, NULL, 0, NULL) == 0 && !memcmp(mgmt_rsp, &own_addr, 6)) {
		logmsg("hci%u: back, as hci%u", old, index);
		gone = 0;
		adapter_added = 1;
	} else
		hci_index = old;
}

void own_advertise(void)
{
	advertise(pair_until != 0);
}

static void on_mgmt(int fd, short revents, void *ud)
{
	uint8_t buf[1024];
	ssize_t n;

	/*
	 * All that is waiting, not one event a round: a pairing's keys come as several events at once,
	 * and a device that asks for a session right after pairing was refused between two of them
	 * (its identity key stored, its long-term key not yet).
	 */
	while ((n = recv(mgmt, buf, sizeof(buf), MSG_DONTWAIT)) > 0)
		if (n >= 6)
			mgmt_event(buf, n);
	if (candidate >= 0) {
		int c = candidate;

		candidate = -1;
		adopt(c);
	}
	if (adapter_added)	/* bound again, or out of a reset: it has forgotten everything */
		adapter_back(NULL);
}

/*
 * The adapter is back. From the daemon's loop, so it is waited for a few seconds at a time: a
 * controller that takes its time (firmware) doesn't keep the loop from the sessions and forwards
 * of other transports, from the control socket, or from a signal to stop.
 */
static unsigned back_timer;

static void adapter_back(void *ud)
{
	if (!ud) {
		logmsg("hci%u: back: setting it up again", hci_index);
		if (back_timer)
			ev_cancel(back_timer);
	}
	back_timer = 0;
	memset(links, 0, sizeof(links));
	if (adapter_wait(5000) < 0) {
		adapter_added = 0;
		if (!gone)	/* gone again: its next Index Added starts this anew */
			back_timer = ev_after(2000, adapter_back, &back_timer);
		return;
	}
	load_keys();
	adapter_setup();
}

/*
 * An adapter that came (back), noted in mgmt_event(): acted on from the loop. on_mgmt() does so
 * for the events it reads itself, but one read while a command waited for its answer, or while
 * the adapter was waited for, had nobody to act on it: an adapter that isn't set up says nothing
 * more, so nothing would have come to wake that up.
 */
static unsigned kick_timer;

static void on_kick(void *ud)
{
	kick_timer = 0;
	if (candidate >= 0) {
		int c = candidate;

		candidate = -1;
		adopt(c);
	}
	if (adapter_added)
		adapter_back(NULL);
}

static void kick(void)
{
	if (!kick_timer)
		kick_timer = ev_after(0, on_kick, NULL);
}

int own_start(void)
{
	static char name[249];
	char path[600];

	if (find_adapter(opt.adapter ? opt.adapter : "hci0") < 0) {
		logmsg("own backend: no adapter %s", opt.adapter ? opt.adapter : "hci0");
		return -1;
	}
	if (mgmt_open() < 0)
		return -1;
	adapter_wait(0);
	ba2str(&own_addr, adapter_str);
	/* a box that never had bluetoothd has no /var/lib/bluetooth: the keys go there all the same */
	snprintf(path, sizeof(path), "%s", storage);
	for (char *sl = strchr(path + 1, '/'); ; sl = strchr(sl + 1, '/')) {
		if (sl)
			*sl = 0;
		mkdir(path, 0700);
		if (!sl)
			break;
		*sl = '/';
	}
	/* the adapter's name as bluetoothd has it: the alias it stored, or the host's name */
	snprintf(path, sizeof(path), "%s/%s/settings", storage, adapter_str);
	if (keyfile_get(path, "General", "Alias", name, sizeof(name)) < 0 || !name[0])
		gethostname(name, sizeof(name) - 1);
	own_name = name;
	load_keys();
	adapter_setup();
	gatt_build();
	gatt_start();
	sdp_start();
	hold_listen();
	ev_add(mgmt, POLLIN, on_mgmt, NULL);
	logmsg("own backend: hci%u %s as \"%s\": GATT on LE and PSM 31, SDP on PSM 1", hci_index, adapter_str, own_name);
	return 0;
}

void own_stop(void)
{
	if (mgmt < 0)
		return;
	pairing_close("stopping", NULL);
	gatt_stop();
	advertise(0);
	if (adv_timer)
		ev_cancel(adv_timer);
	adv_timer = 0;
	hci_watch_close();
	sdp_stop();
	hold_close();
	ev_del(mgmt);
	close(mgmt);
	mgmt = -1;
}

/* After a reload: connectable follows RFCOMM, the advertisement the name. */
void own_reload(void)
{
	uint8_t v = opt.rfcomm && opt.connectable;

	if (mgmt < 0)
		return;
	mgmt_cmd(0x0007, &v, 1, "connectable");
	advertise(pair_until != 0);
}

void own_status(say_fn say, void *ud)
{
	static const char *const adv[] = { "off", "asked", "on", "refused" };

	say(ud, "backend own adapter=hci%u address=%s name=%s keys=%d/%d/%d%s", hci_index, adapter_str, own_name,
	    n_lk, n_ltk, n_irk, gone ? " gone" : "");
	say(ud, "advertising %s%s", adv[adv_state], hci_watch < 0 && adv_state != ADV_OFF ? " (unchecked)" : "");
	if (pair_until)
		say(ud, "pairing open left=%llds", (pair_until - now_ms() + 999) / 1000);
	else
		say(ud, "pairing closed");
	gatt_status(say, ud);
}
