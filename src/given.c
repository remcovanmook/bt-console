// SPDX-License-Identifier: GPL-2.0-or-later
/* The daemon and the keys it was given: see given.h. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bt.h"
#include "given.h"
#include "givenkeys.h"
#include "own.h"
#include "peers.h"
#include "share.h"
#include "util.h"

#define WAITING		16	/* devices at once that connected and haven't encrypted their link yet */
#define SHARE_KEYS	"/var/lib/btshare"

/* The key for any client, if there is one: held here, to make a device's key as it connects. */
static struct lk_key any;
static int have_any;
static struct lk_addr self;

static struct waiting {
	char addr[18];
	int is_static;
	uint8_t le[16];
} waiting[WAITING];

/* ---- the backends ---- */

static const char *storage_of(const char *peer)
{
	return backend == BACKEND_SHARE ? share_storage(peer) : opt.storage;
}

/* PEER's LE key, stored or until it is taken back; LE NULL: take that one back. 0 or -1 (WHY). */
static int put(const struct lk_addr *peer, const uint8_t *le, int store, char *why, size_t len)
{
	char a[25];

	lk_addr_str(peer, a);
	a[17] = 0;
	return backend == BACKEND_SHARE ? share_set_key(a, peer->is_static, le, store, why, len) :
	       own_set_key(a, peer->is_static, le, store, why, len);
}

static int in_place(const char *peer, const uint8_t le[16])
{
	uint8_t have[16];
	int r = gk_stored(storage_of(peer), own_addr_str, peer, have) == 0 && !memcmp(have, le, 16);

	explicit_bzero(have, sizeof(have));
	return r;
}

/* ---- what was put in place, to be taken away with its key (GK_STATE): "ADAPTER DEVICE SUM NAME" ---- */

struct placed {
	char local[18], peer[18], sum[17], name[LK_NAME_MAX + 1];
};

static struct placed *state_read(int *n)
{
	FILE *f = fopen(GK_STATE, "re");
	struct placed *p = NULL;
	char line[160];

	*n = 0;
	while (f && fgets(line, sizeof(line), f)) {
		struct placed one, *more;

		if (sscanf(line, "%17s %17s %16s %32s", one.local, one.peer, one.sum, one.name) != 4 || !lk_name_ok(one.name))
			continue;
		more = realloc(p, ((size_t)*n + 1) * sizeof(*p));
		if (!more)
			break;
		p = more;
		p[(*n)++] = one;
	}
	if (f)
		fclose(f);
	return p;
}

static void state_write(const struct placed *p, int n)
{
	FILE *f;
	int i;

	mkdir(STATE_DIR, 0700);
	f = fopen(GK_STATE ".new", "we");
	for (i = 0; f && i < n; i++)
		if (p[i].name[0])
			fprintf(f, "%s %s %s %s\n", p[i].local, p[i].peer, p[i].sum, p[i].name);
	if (!f || fclose(f) != 0 || rename(GK_STATE ".new", GK_STATE) < 0)
		logmsg("%s: %s: a given key whose file is taken away may stay", GK_STATE, strerror(errno));
}

/* PEER has NAME's key LE now. */
static void state_add(const char *peer, const uint8_t le[16], const char *name)
{
	int n, i;
	struct placed *p = state_read(&n), *more;

	for (i = 0; i < n; i++)
		if (!strcmp(p[i].local, own_addr_str) && !strcasecmp(p[i].peer, peer))
			break;
	if (i == n) {
		more = realloc(p, ((size_t)n + 1) * sizeof(*p));
		if (!more) {
			free(p);
			return;
		}
		p = more;
		n++;
	}
	snprintf(p[i].local, sizeof(p[i].local), "%s", own_addr_str);
	snprintf(p[i].peer, sizeof(p[i].peer), "%s", peer);
	snprintf(p[i].name, sizeof(p[i].name), "%s", name);
	gk_sum(le, p[i].sum);
	state_write(p, n);
	free(p);
}

/* ---- the clients that the box makes a key for itself (GK_CLIENTS): "ADDRESS [NAME]" ---- */

static void log_line(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_line(void *ud, const char *fmt, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	logmsg("%s%s", ud ? (const char *)ud : "", line);
}

static void make_client_keys(void)
{
	FILE *f = fopen(GK_CLIENTS, "re");
	char line[256], who[64], name[64], file[100], path[200];
	const char *why;
	size_t i;

	while (f && fgets(line, sizeof(line), f)) {
		struct lk_key k = { .has_box = 1, .has_client = 1, .box = self };
		int words, n, j;
		struct gk *g;

		line[strcspn(line, "#\r\n")] = 0;
		words = sscanf(line, "%63s %63s", who, name);
		if (words < 1)
			continue;
		if (lk_addr_parse(who, &k.client, &why) < 0) {
			logmsg("%s: \"%s\": %s", GK_CLIENTS, who, why);
			continue;
		}
		if (words < 2) {	/* its address, with dashes: a file's name */
			snprintf(name, sizeof(name), "%.17s", who);
			for (i = 0; name[i]; i++)
				name[i] = name[i] == ':' ? '-' : (char)toupper((unsigned char)name[i]);
		}
		if (!lk_name_ok(name)) {
			logmsg("%s: \"%s\": not a key's name", GK_CLIENTS, name);
			continue;
		}
		memcpy(k.name, name, strlen(name) + 1);	/* a name: it fits */
		g = gk_load(GK_DIR, &n, NULL, NULL);
		for (j = 0; j < n; j++)
			if (!strcmp(g[j].k.name, name) || (gk_role(&g[j].k, &self) == GK_BOX &&
			    !memcmp(&g[j].k.client, &k.client, sizeof(k.client))))
				break;
		gk_free(g, n);
		if (j < n)
			continue;	/* it has one */
		gk_file_name(file, sizeof(file), &k, 0);
		snprintf(path, sizeof(path), "%s/%s", GK_DIR, file);
		if (access(path, F_OK) == 0) {	/* there, and not read: never in its place */
			logmsg("%s: no key made for %s: %s is there, and isn't used", GK_CLIENTS, who, path);
			continue;
		}
		if (gk_random(&k) < 0 || gk_save(GK_DIR, file, &k) < 0)
			logmsg("a key for %s: %s/%s: %s", who, GK_DIR, file, strerror(errno));
		else
			logmsg("made the key %s for %s, from %s: \"btconsole devices key show %s\" prints it", name, who, GK_CLIENTS, name);
		explicit_bzero(&k, sizeof(k));
	}
	if (f)
		fclose(f);
}

/* ---- all of them ---- */

static void waiting_clear(struct waiting *w)
{
	struct lk_addr a;
	const char *y;
	char why[200];

	if (!w->addr[0])
		return;
	if (lk_addr_parse(w->addr, &a, &y) == 0) {
		a.is_static = (uint8_t)w->is_static;
		put(&a, NULL, 0, why, sizeof(why));
	}
	explicit_bzero(w, sizeof(*w));
}

void given_make_way(void)
{
	int i;

	for (i = 0; i < WAITING; i++)
		waiting_clear(&waiting[i]);
}

/* Is NAME's key for PEER one of the first UPTO in G? The first key for a device is the one it gets. */
static int earlier(const struct gk *g, int upto, const struct lk_addr *peer)
{
	int i;

	for (i = 0; i < upto; i++) {
		enum gk_role r = gk_role(&g[i].k, &self);

		if ((r == GK_BOX && !memcmp(&g[i].k.client, peer, sizeof(*peer))) ||
		    (r == GK_CLIENT && !memcmp(&g[i].k.box, peer, sizeof(*peer))))
			return 1;
	}
	return 0;
}

static int reload_bluetoothd(say_fn say, void *ud);

int given_reload(say_fn say, void *ud)
{
	struct gk *g;
	struct placed *was;
	int n, n_was, i, j, changes = 0, had_any = have_any;
	struct lk_key old = any;
	char why[256], a[25];
	const char *y;

	if (backend == BACKEND_BLUETOOTHD)
		return reload_bluetoothd(say, ud);
	if (lk_addr_parse(own_addr_str, &self, &y) < 0)
		return 0;
	make_client_keys();
	g = gk_load(GK_DIR, &n, say, ud);
	if (n && adapter_privacy((uint16_t)own_index) == 1) {
		say(ud, "given keys: not used: hci%u has LE privacy on, and changes its address", own_index);
		gk_free(g, n);
		g = NULL;
		n = 0;
	}

	have_any = 0;
	explicit_bzero(&any, sizeof(any));
	for (i = 0; i < n; i++) {
		enum gk_role role = gk_role(&g[i].k, &self);
		const struct lk_addr *peer = role == GK_BOX ? &g[i].k.client : &g[i].k.box;
		uint8_t le[16];

		if (role == GK_BOX_ANY) {
			if (have_any) {
				say(ud, "key %s: not used: a box has one key for any client, and that is %s", g[i].k.name, any.name);
				continue;
			}
			any = g[i].k;
			have_any = 1;
			continue;
		}
		if (role != GK_BOX && role != GK_CLIENT)
			continue;	/* another adapter's, or one that "use" is still to say the box of */
		lk_addr_str(peer, a);
		a[17] = 0;
		if (earlier(g, i, peer)) {
			say(ud, "key %s: not used: %s has another key in %s", g[i].k.name, a, GK_DIR);
			continue;
		}
		if (gk_link_key(&g[i].k, role, &self, peer, le) < 0)
			continue;
		if (!in_place(a, le)) {
			int paired = gk_paired(storage_of(a), own_addr_str, a);

			if (put(peer, le, 1, why, sizeof(why)) < 0) {
				say(ud, "key %s: not in place for %s: %s", g[i].k.name, a, why);
			} else {
				say(ud, "key %s: in place for %s%s", g[i].k.name, a, paired ? ", instead of the key it had" : "");
				changes++;
			}
		}
		if (in_place(a, le))
			state_add(a, le, g[i].k.name);
		explicit_bzero(le, sizeof(le));
	}
	if (have_any != had_any || memcmp(&any, &old, sizeof(any))) {
		given_make_way();	/* made from the one before */
		if (have_any)
			say(ud, "key %s: for any client that has it", any.name);
		else
			say(ud, "key %s: no longer for any client", old.name);
		changes++;
	}
	explicit_bzero(&old, sizeof(old));

	/* what was put in place, and has no key any more */
	was = state_read(&n_was);
	for (i = 0; i < n_was; i++) {
		struct lk_addr peer;
		uint8_t le[16], have[16];
		char sum[17];
		int keep = 0;

		if (strcmp(was[i].local, own_addr_str) || lk_addr_parse(was[i].peer, &peer, &y) < 0)
			continue;
		for (j = 0; j < n && !keep; j++)
			for (peer.is_static = 0; peer.is_static < 2 && !keep; peer.is_static++) {
				enum gk_role role = gk_role(&g[j].k, &self);

				if ((role == GK_BOX_ANY && strcmp(g[j].k.name, any.name)) ||
				    gk_link_key(&g[j].k, role, &self, &peer, le) < 0)
					continue;
				gk_sum(le, sum);
				keep = !strcmp(sum, was[i].sum);
			}
		explicit_bzero(le, sizeof(le));
		if (keep)
			continue;
		/* the key it has now may be another one: a pairing's, that came in this one's place */
		if (gk_stored(storage_of(was[i].peer), own_addr_str, was[i].peer, have) == 0 &&
		    (gk_sum(have, sum), !strcmp(sum, was[i].sum))) {
			if (backend == BACKEND_SHARE)
				share_remove(was[i].peer);
			else
				own_remove(was[i].peer);
			say(ud, "key %s: taken away from %s; its links are ended", was[i].name, was[i].peer);
			changes++;
		}
		explicit_bzero(have, sizeof(have));
		was[i].name[0] = 0;
	}
	if (n_was)
		state_write(was, n_was);
	free(was);
	gk_free(g, n);
	return changes;
}

void given_start(void)
{
	given_reload(log_line, NULL);
}

/* ---- under bluetoothd: its keys are its own to load ---- */

static void each_key(say_fn say, void *ud, int only_missing);

static int reload_bluetoothd(say_fn say, void *ud)
{
	each_key(say, ud, 1);
	return 0;
}

static void each_key(say_fn say, void *ud, int only_missing)
{
	struct gk *g;
	int n, i, idx, last = backend == BACKEND_BLUETOOTHD ? 16 : 1;

	g = gk_load(GK_DIR, &n, only_missing ? say : NULL, ud);
	for (idx = 0; n && idx < last; idx++) {
		char local[18], a[25];
		struct lk_addr me;
		const char *y;
		bdaddr_t ba;

		if (backend != BACKEND_BLUETOOTHD)
			snprintf(local, sizeof(local), "%s", own_addr_str);
		else if (!adapter_selected(&opt.sel, (uint16_t)idx) || index_address((uint16_t)idx, &ba) < 0)
			continue;
		else
			ba2str(&ba, local);
		if (lk_addr_parse(local, &me, &y) < 0)
			continue;
		for (i = 0; i < n; i++) {
			enum gk_role role = gk_role(&g[i].k, &me);
			const struct lk_addr *peer = role == GK_BOX ? &g[i].k.client : &g[i].k.box;
			uint8_t le[16], have[16];
			int ok;

			if (role == GK_BOX_ANY) {
				ok = backend != BACKEND_BLUETOOTHD && have_any && !strcmp(any.name, g[i].k.name);
				if (!ok || !only_missing)
					say(ud, "key %s for=any adapter=%s state=%s", g[i].k.name, local, ok ? "ok" :
					    backend == BACKEND_BLUETOOTHD ? "not used: a key for any client can't be used while bluetoothd runs" :
					    "not used: the box has another key for any client");
				continue;
			}
			if ((role != GK_BOX && role != GK_CLIENT) || gk_link_key(&g[i].k, role, &me, peer, le) < 0)
				continue;
			lk_addr_str(peer, a);
			a[17] = 0;
			ok = gk_stored(backend == BACKEND_BLUETOOTHD ? opt.storage : storage_of(a), local, a, have) == 0 &&
			     !memcmp(have, le, 16);
			if (!ok || !only_missing)
				say(ud, "key %s for=%s adapter=%s state=%s", g[i].k.name, a, local, ok ? "ok" :
				    backend == BACKEND_BLUETOOTHD ? "bluetoothd doesn't have it: btconsole devices key install --restart-bluetoothd" :
				    "not in place");
			explicit_bzero(le, sizeof(le));
			explicit_bzero(have, sizeof(have));
		}
	}
	gk_free(g, n);
}

void given_say(say_fn say, void *ud)
{
	each_key(say, ud, 0);
}

/* ---- a key for any client ---- */

static struct waiting *waiting_of(const char *addr)
{
	int i;

	for (i = 0; i < WAITING; i++)
		if (waiting[i].addr[0] && !strcasecmp(waiting[i].addr, addr))
			return &waiting[i];
	return NULL;
}

int given_waiting(const char *addr)
{
	return waiting_of(addr) != NULL;
}

/*
 * The kernel looks a device's key up when the device asks for encryption, not when it connects: so the
 * key is made and loaded in between. Anyone who connects gets one made; only who has the secret can
 * use it (given_admit()).
 */
void given_link_up(const char *addr, int type)
{
	struct waiting *w = NULL;
	struct lk_addr peer;
	const char *y;
	char why[200];
	int i;

	if (!have_any || backend == BACKEND_BLUETOOTHD || pairing_left() || waiting_of(addr) ||
	    lk_addr_parse(addr, &peer, &y) < 0)
		return;
	peer.is_static = type == BDADDR_LE_RANDOM;
	if (peer.is_static && (peer.addr[0] & 0xc0) != 0xc0)
		return;		/* an address that changes: it has no key of its own to make */
	/* a device with a key of its own, given or from a pairing, keeps that */
	if (gk_paired(storage_of(addr), own_addr_str, addr))
		return;
	for (i = 0; i < WAITING && !w; i++)
		if (!waiting[i].addr[0])
			w = &waiting[i];
	if (!w) {
		logmsg("%s: no key made from %s: %d devices are waiting already", addr, any.name, WAITING);
		return;
	}
	if (gk_link_key(&any, GK_BOX_ANY, &self, &peer, w->le) < 0)
		return;
	if (put(&peer, w->le, 0, why, sizeof(why)) < 0) {
		logmsg("%s: no key made from %s: %s", addr, any.name, why);
		explicit_bzero(w, sizeof(*w));
		return;
	}
	snprintf(w->addr, sizeof(w->addr), "%s", addr);
	w->is_static = peer.is_static;
}

void given_link_down(const char *addr)
{
	struct waiting *w = waiting_of(addr);

	if (w)
		waiting_clear(w);
}

int given_admit(const char *addr)
{
	struct link_info li = LINK_UNKNOWN;
	struct waiting *w = waiting_of(addr);
	struct lk_addr peer;
	const char *y;
	char why[200];
	bdaddr_t ba;

	if (!w)
		return -1;
	li.le = 1;
	if (str2ba(addr, &ba) < 0 || link_kernel((int)own_index, &own_addr, &ba, &li) < 0 || li.encrypted != 1 ||
	    lk_addr_parse(addr, &peer, &y) < 0)
		return 0;
	peer.is_static = (uint8_t)w->is_static;
	if (put(&peer, w->le, 1, why, sizeof(why)) < 0) {
		logmsg("%s: has the key %s, but it can't be stored: %s", addr, any.name, why);
		return 0;
	}
	state_add(addr, w->le, any.name);
	logmsg("%s: has the key %s, for any client: let in", addr, any.name);
	explicit_bzero(w, sizeof(*w));
	return 1;
}

/* ---- the links ---- */

void given_facts(struct link_info *li, const char *local, const char *peer)
{
	gk_facts(li, GK_DIR, backend == BACKEND_SHARE ? share_storage(peer) : opt.storage, local, peer);
}

struct named {
	const char *name;
	int n;
	char addrs[PEERS_MAX][18];
};

static void with_name(int index, const char *addr, int central, void *ud)
{
	struct named *w = ud;
	struct link_info li = LINK_UNKNOWN;
	char local[18];
	bdaddr_t ba;

	if (backend != BACKEND_BLUETOOTHD)
		snprintf(local, sizeof(local), "%s", own_addr_str);
	else if (index < 0 || index_address((uint16_t)index, &ba) < 0)
		return;
	else
		ba2str(&ba, local);
	li.le = 1;
	given_facts(&li, local, addr);
	if (li.given == 1 && !strcmp(li.key, w->name) && w->n < PEERS_MAX)
		snprintf(w->addrs[w->n++], sizeof(w->addrs[0]), "%s", addr);
}

int given_drop(const char *name)
{
	struct named w = { .name = name };
	int i;

	peers_each_link(BEARER_LE, with_name, &w);
	for (i = 0; i < w.n; i++)
		peers_drop(w.addrs[i]);
	return w.n;
}
