// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The share backend: the daemon is one of the programs on a shared adapter (btshare,
 * https://github.com/remcovanmook/btshare). It owns nothing of the adapter. btshare loads the
 * keys, keeps the advertisement on air, answers pairings while a window of ours is open, serves
 * SDP and GATT together with the other programs, and ends a link only when nobody uses it.
 *
 * What stays the daemon's own: its listeners (rfcomm.c, ble.c, forward.c), which are kernel
 * sockets as under the other backends, and everything above them.
 *
 * What differs from the own backend, because the adapter is shared:
 *  - nothing is switched off, and no setting is forced: btshare switches on what its programs need;
 *  - a link is not disconnected while another program uses the device;
 *  - GATT is served by whichever program holds that place: the console's service is ours, the
 *    ATT connection is not, so it is not closed when a session ends;
 *  - keys are in btshare's directory (and read from bluetoothd's, for the bonds made before).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <btshare.h>

#include "bt.h"
#include "daemon.h"
#include "enrol.h"
#include "ev.h"
#include "given.h"
#include "ondemand.h"
#include "link.h"
#include "own.h"
#include "peers.h"
#include "share.h"
#include "util.h"

#define KEY_DIR		"/var/lib/btshare"
#define NAMES_DIR	"/var/lib/btconsole/names"
#define GAP_MS		8	/* between notifications: about what a link carries (as bluez.c) */
#define PAIR_GRACE_MS	3000	/* after a device has paired: the rest of its keys still come */
#define MAX_SESS	4
#define MAX_USES	16

static struct bts *bt;
static struct bts_item *adv, *window, *record, *nus;
static unsigned nus_psm;
static char host[64];

/* ---- keys ---- */

int share_has_keys(const char *peer, int le)
{
	struct bts_device_keys k;

	if (!bt || bts_device_keys(bt, peer, &k) < 0)
		return 0;
	return le ? k.le.present : k.classic.present;
}

/*
 * May PEER in as a paired device? It has a key, and the key is one this daemon's pairing mode let
 * in (or an older one, from bluetoothd's directory). On a shared adapter another program can pair
 * a device too: that device has a key, and no business on the console.
 */
int share_bonded(const char *peer, int le)
{
	static char said[18];

	if (le && given_admit(peer) == 0)	/* it has only the key made for it as it connected */
		return 0;
	if (!share_has_keys(peer, le))
		return 0;
	if (pairing_ours(own_addr_str, peer))
		return 1;
	if (strcasecmp(said, peer)) {	/* once for a device that keeps trying */
		snprintf(said, sizeof(said), "%s", peer);
		logmsg("%s: has a key that was not made in btconsole's pairing mode (another program on the adapter paired it): "
		       "not let in. Remove it there, and pair it with \"btconsole pairing --now\"", peer);
	}
	return 0;
}

/* Where a device's key file is, for the link report: btshare's directory, or bluetoothd's for an older bond. */
const char *share_storage(const char *peer)
{
	char path[256];
	struct stat st;

	snprintf(path, sizeof(path), KEY_DIR "/%s/%s/info", own_addr_str, peer);
	return stat(path, &st) == 0 ? KEY_DIR : opt.storage;
}

int share_set_key(const char *peer, int is_static, const uint8_t *le, int store, char *why, size_t len)
{
	struct bts_peer p = { .address = peer, .random = is_static };

	if (!bt)
		return snprintf(why, len, "no adapter"), -1;
	if (bts_set_keys(bt, &p, le, NULL, store) < 0)
		return snprintf(why, len, "%s", bts_why()), -1;
	if (store)
		pairing_mark(own_addr_str, peer);	/* as one that pairing mode let in */
	return 0;
}

int share_store_alone(const char *adapter, const char *peer, int is_static, const uint8_t le[16], char *why, size_t len)
{
	struct bts_config c = { .name = "btconsole-key", .adapter = adapter };
	struct bts_peer p = { .address = peer, .random = is_static };
	struct bts *b = bts_join(&c);
	int r = !b ? -1 : le ? bts_set_keys(b, &p, le, NULL, 1) : bts_forget(b, peer);

	if (r < 0)
		snprintf(why, len, "%s", bts_why());
	else if (le)
		pairing_mark(adapter, peer);
	else
		pairing_unmark(adapter, peer);
	if (b)
		bts_leave(b);
	return r;
}

/* ---- the advertisement: the console's service, and the name in the scan response ---- */

/*
 * Whether it is on air: btshare tries again by itself, every 30 s, and says only what changes. The
 * flag outlives the item, which pairing mode replaces: a refusal is logged once, not per window.
 */
static void on_advert(struct bts_item *item, enum bts_item_state state, void *user)
{
	static int down;

	if (state == BTS_ITEM_DOWN && !down) {
		down = 1;
		logmsg("hci%u: not advertising: the adapter is off, or refuses it. Not found over LE until it does; "
		       "trying again every 30 s (if it goes on: unplug the adapter, or switch it off and on)", own_index);
	} else if (state == BTS_ITEM_UP && down) {
		down = 0;
		logmsg("hci%u: advertising again", own_index);
	}
}

void share_advertise(void)
{
	static const uint8_t service[18] = { 17, 0x07, 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5,
					     0x01, 0x00, 0x40, 0x6e };
	const char *nm = opt.name ? opt.name : own_name;
	size_t nl = strlen(nm) > 29 ? 29 : strlen(nm);
	struct bts_spec spec = { .kind = BTS_ADVERT, .notice = on_advert };
	uint8_t rsp[31];

	if (adv)
		bts_remove(adv);
	adv = NULL;
	if (!bt || !nus || (!on_air() && !window))
		return;		/* nothing to advertise, or not now */
	rsp[0] = (uint8_t)(nl + 1);
	rsp[1] = nl < strlen(nm) ? 0x08 : 0x09;
	memcpy(rsp + 2, nm, nl);
	spec.advert.data = service;
	spec.advert.data_len = sizeof(service);
	spec.advert.scan_rsp = rsp;
	spec.advert.scan_rsp_len = (unsigned)(nl + 2);
	spec.advert.connectable = 1;
	spec.advert.discoverable = window != NULL;	/* only pairing mode says "discoverable" */
	spec.advert.min_ms = ADV_MIN_MS;
	spec.advert.max_ms = ADV_MAX_MS;
	adv = bts_add(bt, &spec);
	if (!adv)
		logmsg("hci%u: not advertising: %s", own_index, bts_why());
	else
		logmsg("hci%u: advertising as %s%s", own_index, nm, window ? ", discoverable" : "");
}

/* ---- pairing mode: the first device that pairs is let in and closes it; one with keys is refused ---- */

static long long pair_until;
static unsigned pair_timer, grace_timer;
static char pair_who[18];

static void pairing_close(const char *why, const char *who)
{
	if (!window)
		return;
	ev_cancel(pair_timer);
	ev_cancel(grace_timer);
	pair_timer = grace_timer = 0;
	pair_until = 0;
	if (pair_who[0])
		pairing_mark(own_addr_str, pair_who);	/* as its key file is now, with every key of its pairing */
	bts_remove(window);
	window = NULL;
	share_advertise();
	logmsg("pairing mode closed (%s%s%s)", why, who ? " " : "", who ? who : "");
	if (who)
		control_pair_event(1, "paired %s", who);
	else
		control_pair_event(1, "closed %s", why);
	pairing_closed();
}

static void pair_grace(void *ud)
{
	grace_timer = 0;
	pairing_mark(own_addr_str, pair_who);	/* with the keys that came after the first */
	pairing_close("paired with", pair_who);
}

static void pair_timeout(void *ud)
{
	pair_timer = 0;
	pairing_close("timeout", NULL);
}

/* The kernel asks whether a device may pair ("just works"). */
static int on_allow(struct bts_item *item, const struct bts_peer *peer, void *user)
{
	int again = share_has_keys(peer->address, 0) || share_has_keys(peer->address, 1);
	int other = pair_who[0] && strcasecmp(pair_who, peer->address);

	logmsg("pairing: %s asks to pair: %s", peer->address,
	       again ? "refused: paired here already; \"btconsole devices remove\" it first" :
	       other ? "refused: another device is pairing" : "accepted (pairing mode)");
	if (again)
		control_pair_event(0, "refused %s", peer->address);
	return !again && !other;
}

/*
 * A pairing has made a key. The kernel completes some pairings without asking (on_allow is not
 * called for them), so this is where a new key for a device that has keys already is refused: it
 * would stand beside the device's own, with its access list line and its enrolment, for whoever
 * used its address. btshare takes a refused key out of the kernel and ends its link.
 */
static int on_store(struct bts_item *item, const struct bts_new_key *key, void *user)
{
	if (key->had.classic.present || key->had.le.present) {
		logmsg("pairing: a new key for %s, which is paired here already: not kept. That pairing is undone and the device's "
		       "links are dropped (\"btconsole devices remove\" it first to pair it again)", key->address);
		bond_block(key->address, 5000);
		peers_drop(key->address);
		control_pair_event(0, "refused %s", key->address);
		return 0;
	}
	if (pair_who[0] && strcasecmp(pair_who, key->address)) {
		logmsg("pairing: %s was still pairing when another device was let in: its key isn't kept", key->address);
		return 0;
	}
	logmsg("pairing: %s%s%s key for %s: stored", key->classic ? "a classic" : "", key->classic && key->le ? " and " : "",
	       key->le ? (key->classic ? "an LE" : "an LE") : "", key->address);
	return 1;
}

static void on_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user)
{
	if (!ok) {
		logmsg("pairing: %s failed, or was refused", peer->address);
		return;
	}
	if (pair_who[0])
		return;
	/* the device that was let in: the window is its alone from here, and closes when its keys are in */
	snprintf(pair_who, sizeof(pair_who), "%s", peer->address);
	pairing_mark(own_addr_str, pair_who);
	grace_timer = ev_after(PAIR_GRACE_MS, pair_grace, NULL);
}

int share_pair_open(unsigned secs, int ble, char *why, size_t len)
{
	struct bts_spec spec = { .kind = BTS_PAIRING, .pairing = { .allow = on_allow, .paired = on_paired, .store = on_store } };

	if (window)
		return snprintf(why, len, "pairing mode is open already"), -1;
	if (!bt)
		return snprintf(why, len, "no adapter"), -1;
	if (ble && (adv ? bts_state(adv) == BTS_ITEM_DOWN : on_air() || !nus)) {
		logmsg("pairing mode: discoverable over classic too: hci%u isn't advertising the console", own_index);
		ble = 0;
	}
	given_make_way();
	spec.pairing.discoverable = !ble;	/* BLE only: classic stays connectable, the advertisement alone says discoverable */
	window = bts_add(bt, &spec);
	if (!window)
		return snprintf(why, len, "%s", bts_why()), -1;
	pair_who[0] = 0;
	pair_until = now_ms() + secs * 1000L;
	pair_timer = ev_after(secs * 1000L, pair_timeout, NULL);
	share_advertise();
	logmsg("pairing mode open for %u s%s: pair from the other device now", secs, ble ? ", discoverable over BLE only" : "");
	return 0;
}

void share_pair_stop(void)
{
	pairing_close("as asked", NULL);
}

long long share_pair_left(void)
{
	return pair_until ? pair_until - now_ms() : 0;
}

/* Unpair a device, ending its sessions and links: 1, or 0 if it isn't known. */
int share_remove(const char *peer)
{
	int known = share_has_keys(peer, 0) || share_has_keys(peer, 1);

	if (!bt || !known)
		return 0;
	peers_drop(peer);
	if (bts_forget_links(bt, peer) < 0)
		logmsg("%s: %s", peer, bts_why());
	enrol_remove(peer);
	{
		char path[128];

		snprintf(path, sizeof(path), NAMES_DIR "/%s", peer);
		unlink(path);
		pairing_unmark(own_addr_str, peer);
	}
	logmsg("%s: removed", peer);
	return 1;
}

/* ---- the Serial Port record of the console's RFCOMM channel ---- */

void share_record(unsigned channel)
{
	static const unsigned char spp[2] = { 0x11, 0x01 };
	struct bts_spec spec = { .kind = BTS_RECORD, .record = { .channel = channel, .service_uuid = spp, .service_uuid_len = 2,
								   .service_name = "btconsole" } };

	if (record)
		bts_remove(record);
	record = NULL;
	if (!bt || !channel)
		return;
	record = bts_add(bt, &spec);
	if (record)
		logmsg("SDP: Serial Port record published for channel %u", channel);
	else
		logmsg("SDP: no Serial Port record: %s", bts_why());
}

int share_record_is_on(void)
{
	return record != NULL;
}

/* ---- the console's GATT service: the Nordic UART Service, and the L2CAP channel's PSM ---- */

static const unsigned char nus_service[16] = { 0x6e, 0x40, 0x00, 0x01, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e };
static const unsigned char nus_rx[16] = { 0x6e, 0x40, 0x00, 0x02, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e };
static const unsigned char nus_tx[16] = { 0x6e, 0x40, 0x00, 0x03, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e };
/* abdd3056-28fa-441d-a470-55a75a52553a: the UUID Apple defined for "the PSM of my L2CAP channel" */
static const unsigned char psm_uuid[16] = { 0xab, 0xdd, 0x30, 0x56, 0x28, 0xfa, 0x44, 0x1d, 0xa4, 0x70, 0x55, 0xa7, 0x5a, 0x52, 0x55, 0x3a };

static unsigned c_rx, c_psm, c_tx;	/* which characteristic is which, in the service as it was added */

struct sess {
	int fd;			/* the session's stream, or -1 */
	pid_t pid;
	char peer[18];
	int random;
	unsigned timer;
	long long next;		/* when the next notification may go */
};
static struct sess sess[MAX_SESS];

static struct sess *sess_of(const char *peer)
{
	int i;

	for (i = 0; i < MAX_SESS; i++)
		if (sess[i].fd >= 0 && !strcasecmp(sess[i].peer, peer))
			return &sess[i];
	return NULL;
}

static void sess_end(struct sess *s, const char *why)
{
	if (s->fd < 0)
		return;
	logmsg("%s: %s on the service", s->peer, why);
	ev_cancel(s->timer);
	s->timer = 0;
	if (s->pid > 0)
		kill(s->pid, SIGTERM);
	ev_del(s->fd);
	close(s->fd);
	s->fd = -1;
	s->pid = 0;
}

static void sess_resume(void *ud)
{
	struct sess *s = ud;

	s->timer = 0;
	if (s->fd >= 0)
		ev_set_events(s->fd, POLLIN);
}

/* What the session prints: a notification per read, to its device alone, spaced GAP_MS apart. */
static void on_sess(int fd, short revents, void *ud)
{
	struct sess *s = ud;
	struct bts_peer peer = { .address = s->peer, .random = s->random };
	unsigned room = nus ? bts_notify_room(nus, c_tx, &peer) : 0;
	long long now = now_ms();
	char buf[512];
	ssize_t n;

	if (s->timer)
		return;		/* paused: a hangup comes even with no events asked for */
	if (s->next > now) {
		ev_set_events(fd, 0);
		s->timer = ev_after(s->next - now, sess_resume, s);
		return;
	}
	if (!room) {
		sess_end(s, "the device no longer listens: session over");
		return;
	}
	n = read(fd, buf, room > sizeof(buf) ? sizeof(buf) : room);
	if (n <= 0) {
		sess_end(s, "session over");
		return;
	}
	if (bts_notify_to(nus, c_tx, &peer, buf, (unsigned)n) < 0) {
		sess_end(s, bts_why());
		return;
	}
	s->next = now + GAP_MS;
}

static void refuse(const struct bts_peer *peer, const char *why)
{
	char text[96];
	unsigned room = bts_notify_room(nus, c_tx, peer);
	int len = snprintf(text, sizeof(text), "\r\nbtconsole: refused: %s\r\n", why);

	logmsg("%s: refused on the service: %s", peer->address, why);
	if (len > (int)sizeof(text) - 1)
		len = sizeof(text) - 1;
	if ((unsigned)len > room)
		len = (int)room;
	if (len > 0)
		bts_notify_to(nus, c_tx, peer, text, (unsigned)len);
}

/* A device subscribes to the console's output: that starts its session, as under the other backends. */
static void on_subscribed(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, int on, void *user)
{
	struct sess *s = sess_of(peer->address);
	char why[128], link[128];
	bdaddr_t pa;
	int sp[2], i;
	pid_t pid;

	if (chrc != c_tx)
		return;
	if (!on) {
		if (s)
			sess_end(s, "the device has left: session over");
		return;
	}
	if (s)
		return;
	if (!opt.insecure && (!share_bonded(peer->address, 1) || bond_blocked(peer->address))) {
		refuse(peer, "not paired with this adapter");
		return;
	}
	for (i = 0; i < MAX_SESS && sess[i].fd >= 0; i++)
		;
	if (i == MAX_SESS)
		snprintf(why, sizeof(why), "too many sessions on the service");
	if (i == MAX_SESS || peers_may_start(peer->address, T_SERVICE, why, sizeof(why)) < 0) {
		refuse(peer, why);
		return;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0)
		return;
	str2ba(peer->address, &pa);
	link_describe(link, sizeof(link), share_storage(peer->address), own_index, &own_addr, &pa, 1, -1);
	pid = session_start(sp[0], peer->address, &own_addr, link, T_SERVICE);
	close(sp[0]);
	if (pid < 0) {
		close(sp[1]);
		return;
	}
	s = &sess[i];
	memset(s, 0, sizeof(*s));
	s->fd = sp[1];
	s->pid = pid;
	s->random = peer->random;
	snprintf(s->peer, sizeof(s->peer), "%s", peer->address);
	ev_add(s->fd, POLLIN, on_sess, s);
	logmsg("%s: session started on the service (packets of %u)", peer->address, bts_notify_room(nus, c_tx, peer));
}

/* What the device types. */
static int on_write(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len,
		    void *user)
{
	struct sess *s = sess_of(peer->address);

	if (chrc != c_rx)
		return -1;
	if (s && len && write(s->fd, data, len) < 0)
		sess_end(s, "session over");
	return 0;
}

static int on_read(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user)
{
	if (chrc != c_psm || !nus_psm)
		return -1;
	out[0] = (unsigned char)nus_psm;
	out[1] = (unsigned char)(nus_psm >> 8);
	return 2;
}

void share_service_on(unsigned with_psm)
{
	struct bts_chrc chrcs[3];
	struct bts_spec spec = { .kind = BTS_GATT_SERVICE, .gatt = { .uuid = nus_service, .uuid_len = 16, .chrcs = chrcs,
								    .read = on_read, .write = on_write, .subscribed = on_subscribed } };
	unsigned n = 0;
	int enc = !opt.insecure, i;

	share_service_off("reopening");
	if (!bt)
		return;
	for (i = 0; i < MAX_SESS; i++)
		if (!sess[i].pid)
			sess[i].fd = -1;
	/* in bluetoothd's order, as the own backend has it: what a device types, the PSM, what it reads */
	c_rx = n;
	chrcs[n++] = (struct bts_chrc){ .uuid = nus_rx, .uuid_len = 16, .properties = BTS_CHRC_WRITE | BTS_CHRC_WRITE_NO_ANSWER, .encrypted = enc };
	c_psm = n;
	if (with_psm)
		chrcs[n++] = (struct bts_chrc){ .uuid = psm_uuid, .uuid_len = 16, .properties = BTS_CHRC_READ, .encrypted = enc };
	c_tx = n;
	chrcs[n++] = (struct bts_chrc){ .uuid = nus_tx, .uuid_len = 16, .properties = BTS_CHRC_NOTIFY, .encrypted = enc };
	spec.gatt.n_chrcs = n;
	nus_psm = with_psm;
	nus = bts_add(bt, &spec);
	if (!nus)
		logmsg("BLE: the GATT service: %s", bts_why());
	else
		logmsg("BLE: the GATT service%s", with_psm ? ", with the L2CAP channel's PSM" : "");
}

void share_service_off(const char *why)
{
	int i;

	for (i = 0; i < MAX_SESS; i++)
		if (sess[i].fd >= 0)
			sess_end(&sess[i], why);
	if (nus)
		bts_remove(nus);
	nus = NULL;
}

int share_service_is_on(void)
{
	return nus != NULL;
}

/* ---- links: recorded while a paired device has one, ended only when nobody else uses the device ---- */

static struct { char addr[18]; enum bearer b; struct bts_use *use; } uses[MAX_USES];

static int use_at(const char *addr, enum bearer b)
{
	int i;

	for (i = 0; i < MAX_USES; i++)
		if (uses[i].use && uses[i].b == b && !strcasecmp(uses[i].addr, addr))
			return i;
	return -1;
}

/*
 * A paired device's name, as it gave it when it connected, for "btconsole devices": btshare's key
 * files hold keys and nothing else, so it is kept beside the daemon's other state.
 */
void share_name(const char *addr, const char *name)
{
	char path[128], clean[64];
	size_t i;
	FILE *f;

	if (!bt || !name[0] || given_waiting(addr) || !(share_has_keys(addr, 0) || share_has_keys(addr, 1)))
		return;
	snprintf(clean, sizeof(clean), "%s", name);
	for (i = 0; clean[i]; i++)	/* the device says what its name is: no line of its own making */
		if ((unsigned char)clean[i] < 0x20 || clean[i] == 0x7f)
			clean[i] = ' ';
	mkdir("/var/lib/btconsole", 0755);
	mkdir(NAMES_DIR, 0755);
	snprintf(path, sizeof(path), NAMES_DIR "/%s", addr);
	f = fopen(path, "we");
	if (!f)
		return;
	fprintf(f, "%s\n", clean);
	fclose(f);
}

/* From links.c: a link came up. TYPE: the kernel's address type (0 classic, 1 LE public, 2 LE random). */
void share_link_up(const char *addr, enum bearer b, int type)
{
	struct bts_peer peer = { .address = addr, .random = type == 2 };
	int i;

	if (!bt || use_at(addr, b) >= 0 || !(share_has_keys(addr, 0) || share_has_keys(addr, 1)))
		return;		/* a device that is not paired here is not ours to hold */
	for (i = 0; i < MAX_USES && uses[i].use; i++)
		;
	if (i == MAX_USES)
		return;
	uses[i].use = bts_use(bt, &peer, b == BEARER_CLASSIC);
	uses[i].b = b;
	snprintf(uses[i].addr, sizeof(uses[i].addr), "%s", addr);
}

void share_link_down(const char *addr, enum bearer b)
{
	int i = use_at(addr, b);

	if (b == BEARER_LE) {
		int k;

		for (k = 0; k < MAX_SESS; k++)
			if (sess[k].fd >= 0 && !strcasecmp(sess[k].peer, addr))
				sess_end(&sess[k], "disconnected: session over");
	}
	if (i < 0)
		return;
	bts_drop_use(uses[i].use);	/* the link has gone by itself */
	uses[i].use = NULL;
}

/* The peer table wants a link gone (peers.c): it goes if no other program uses the device. */
void share_disconnect(int index, const char *addr, enum bearer b)
{
	struct bts_peer peer = { .address = addr };
	int i = use_at(addr, b);
	struct bts_use *u;

	if (!bt)
		return;
	u = i >= 0 ? uses[i].use : bts_use(bt, &peer, b == BEARER_CLASSIC);
	if (i >= 0)
		uses[i].use = NULL;
	bts_unuse(u);
}

/* ---- a scan, for "btconsole scan" and for connecting by name (nearby.c) ---- */

static void (*scan_gone)(void *ud);

static void on_scan(struct bts_item *item, enum bts_item_state state, void *user)
{
	if (state == BTS_ITEM_DOWN)
		scan_gone(user);
}

struct bts_item *share_scan_start(const char *adapter, void (*found)(struct bts_item *item, const struct bts_found *f, void *ud),
				  void (*gone)(void *ud), void *ud, char *why, size_t len)
{
	struct bts_spec spec = { .kind = BTS_SCAN, .scan = { .active = 1, .repeat_ms = 1000, .found = found },
				 .notice = on_scan, .user = ud };
	struct bts_item *it;
	char index[16];

	if (!bt) {
		snprintf(why, len, "no adapter");
		return NULL;
	}
	snprintf(index, sizeof(index), "hci%u", own_index);
	if (adapter && strcasecmp(adapter, own_addr_str) && strcmp(adapter, index)) {
		snprintf(why, len, "it uses %s (%s), not %s", index, own_addr_str, adapter);
		return NULL;
	}
	scan_gone = gone;
	it = bts_add(bt, &spec);
	if (!it) {
		snprintf(why, len, "%s", bts_why());
	} else if (bts_state(it) == BTS_ITEM_DOWN) {
		bts_remove(it);
		it = NULL;
		snprintf(why, len, "%s is off or gone", index);
	}
	return it;
}

void share_scan_stop(struct bts_item *scan)
{
	if (bt)		/* else share_stop() has taken it away */
		bts_remove(scan);
}

/* ---- the backend ---- */

static void on_adapter(struct bts *b, enum bts_adapter_state state, void *user)
{
	static const char *const words[] = { "gone: waiting for it to come back", "back", "switched off", "switched on" };

	if (state == BTS_ADAPTER_BACK)
		own_index = (unsigned)bts_index(b);
	logmsg("hci%u: %s", own_index, words[state]);
}

static void on_bts(int fd, short revents, void *ud)
{
	if (bts_dispatch(bt) < 0) {
		logmsg("the management socket failed: stopping");
		ev_stop();
	}
}

int share_start(void)
{
	static const struct bts_events events = { .adapter = on_adapter };
	struct bts_config c = { .name = "btconsole", .adapter = opt.adapter, .events = &events };
	char *dot;
	int i;

	for (i = 0; i < MAX_SESS; i++)
		sess[i].fd = -1;
	/*
	 * As the own backend: hci0 unless --adapter says otherwise (btshare's own choice is the first
	 * the kernel lists, which need not be hci0). The daemon may start while the adapter's driver
	 * still loads its firmware: wait for it, as bluetoothd waits for Index Added.
	 */
	if (!c.adapter)
		c.adapter = "hci0";
	for (i = 0; !(bt = bts_join(&c)) && errno == ENODEV && i < 30; i++) {
		if (!i)
			logmsg("%s: not there yet: waiting for it", c.adapter);
		sleep(2);
	}
	if (!bt) {
		logmsg("the share backend: %s", bts_why());
		return -1;
	}
	own_index = (unsigned)bts_index(bt);
	snprintf(own_addr_str, sizeof(own_addr_str), "%s", bts_adapter(bt));
	str2ba(own_addr_str, &own_addr);
	if (gethostname(host, sizeof(host) - 1) < 0 || !host[0])
		snprintf(host, sizeof(host), "btconsole");
	if ((dot = strchr(host, '.')))
		*dot = 0;
	own_name = host;
	ev_add(bts_fd(bt), POLLIN, on_bts, NULL);
	if (opt.le_int_min && bts_le_interval(bt, (unsigned)(opt.le_int_min * 5 / 4), (unsigned)(opt.le_int_max * 5 / 4)) < 0)
		logmsg("hci%u: LE connection interval: %s", own_index, bts_why());
	logmsg("hci%u (%s): shared with other programs through btshare; %d device%s with keys", own_index, own_addr_str,
	       bts_keys(bt), bts_keys(bt) == 1 ? "" : "s");
	return 0;
}

void share_reload(void)
{
	if (!bt)
		return;
	if (bts_le_interval(bt, (unsigned)(opt.le_int_min * 5 / 4), (unsigned)(opt.le_int_max * 5 / 4)) < 0)
		logmsg("hci%u: LE connection interval: %s", own_index, bts_why());
}

void share_stop(void)
{
	int i;

	if (!bt)
		return;
	for (i = 0; i < MAX_SESS; i++)
		if (sess[i].fd >= 0)
			sess_end(&sess[i], "stopping");
	ev_del(bts_fd(bt));
	bts_leave(bt);	/* takes the advertisement, the records, the service and the window with it */
	bt = NULL;
	adv = window = record = nus = NULL;
	memset(uses, 0, sizeof(uses));
}

void share_status(say_fn say, void *ud)
{
	say(ud, "backend share adapter=hci%u address=%s name=%s keys=%d", own_index, own_addr_str, opt.name ? opt.name : own_name,
	    bt ? bts_keys(bt) : 0);
	say(ud, "gatt service=%s advertising=%s", nus ? "on" : "off", !adv ? "no" :
	    bts_state(adv) == BTS_ITEM_UP ? "yes" : bts_state(adv) == BTS_ITEM_DOWN ? "no (the adapter is off, or refuses it)" : "asked");
}
