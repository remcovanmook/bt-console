// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole devices key: keys for the link that are given to both sides, without a pairing
 * (docs/LINK-KEYS.md). The keys are files (givenkeys.c). Putting one in place is the daemon's work where one
 * runs that has its own keys (given.c, over the control socket), and otherwise done here: in
 * bluetoothd's files, which it reads only as it starts, or through btshare.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "adapter.h"
#include "ble.h"
#include "bt.h"
#include "devices.h"
#include "givenkeys.h"
#include "keycmd.h"
#include "share.h"
#include "util.h"

#define BT_KEYS		"/var/lib/bluetooth"
#define SHARE_KEYS	"/var/lib/btshare"
#define ADAPTERS	16
#define FRESH		64	/* keys in one command */

int control_request(const char *given, const char *line, char *why, size_t len);	/* control.c */
int control_read_line(int fd, char *buf, size_t len);

extern char **environ;

static int no_install, replace, restart, link_key_only;	/* the options */
static const char *master_file;

/* Who loads this machine's keys into the kernel. */
static enum { DAEMON, BLUETOOTHD, NOBODY } stack;
static char daemon_addr[18];		/* DAEMON: its adapter */
static int daemon_own;			/* and it is on the own backend, which keeps its keys where bluetoothd does */

static struct lk_addr local[ADAPTERS];	/* this machine's adapters, or the one that was named */
static uint16_t local_index[ADAPTERS];
static int nlocal;

static void key_usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole devices [--adapter hciN] key new NAME [--client ADDRESS]   make a key, on the box\n"
		"       btconsole devices key new NAME [--box ADDRESS] [--client ADDRESS] [--no-install]\n"
		"                                                       only print one, for any two machines\n"
		"       btconsole devices key new NAME --master FILE --box ADDRESS [--client ADDRESS --link-key]\n"
		"                                                       the key of one of many boxes; or what one client\n"
		"                                                       needs for it, without the box's secret\n"
		"       btconsole devices key master                    make a master key, and print it\n"
		"       btconsole devices key install [- | FILE...]     put keys in place here; without a file: those\n"
		"                                                       this machine has already\n"
		"       btconsole devices key use NAME BOX...           a client: use the key NAME with this box\n"
		"       btconsole devices key show [NAME]               this machine's keys; NAME: print that key\n"
		"       btconsole devices key remove NAME               take a key away, and end the links that use it\n"
		"\n"
		"A key is given to both the box and the client instead of pairing them. It is one line of text, and a\n"
		"secret: whoever has it can connect. For a key without --client that is anyone, up to the login.\n"
		"new makes a key, puts it in place here as the box's, and prints it for the client:\n"
		"  ssh root@BOX btconsole devices key new laptop --client ADDRESS | sudo btconsole devices key install -\n"
		"\n"
		"With a master key each box gets a key of its own, and none of them has to be kept: the same command\n"
		"makes it again. The master opens every box, and stays where the keys are made. FILE may be -.\n"
		"\n"
		"An address is written AA:BB:CC:00:22:AB, or with /static after it for a static random one.\n"
		"  --replace             also where the device has a key, or a pairing, or NAME is taken\n"
		"  --restart-bluetoothd  bluetoothd reads its keys only as it starts: restart it, which ends every\n"
		"                        Bluetooth connection of this machine. Not needed where btconsole serve runs\n"
		"                        without bluetoothd\n"
		"The keys are in " GK_DIR ", one file each.\n");
}

static void __attribute__((format(printf, 2, 3))) complain(void *ud, const char *fmt, ...)
{
	va_list ap;

	fputs("btconsole: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---- this machine ---- */

static int look_around(const char *adapter)
{
	struct adapter_sel sel = { 0 };
	char line[256], why[200], a[18];
	const char *y;
	bdaddr_t ba;
	int i, fd;

	if (adapter && parse_adapter(adapter, &sel) < 0) {
		complain(NULL, "%s: hciN, or an adapter's address", adapter);
		return -1;
	}
	for (i = 0; i < ADAPTERS; i++) {
		if (index_address((uint16_t)i, &ba) < 0 || !bacmp(&ba, &bt_addr_any) || !adapter_selected(&sel, (uint16_t)i))
			continue;
		ba2str(&ba, a);
		if (lk_addr_parse(a, &local[nlocal], &y) == 0)
			local_index[nlocal++] = (uint16_t)i;
	}
	stack = no_bluetoothd() ? NOBODY : BLUETOOTHD;
	fd = control_request(NULL, "status\n", why, sizeof(why));
	while (fd >= 0 && control_read_line(fd, line, sizeof(line)) > 0) {
		char kind[16], *at = strstr(line, " address=");

		if (sscanf(line, "backend %15s", kind) == 1 && (!strcmp(kind, "share") || !strcmp(kind, "own")) && at) {
			stack = DAEMON;
			daemon_own = !strcmp(kind, "own");
			snprintf(daemon_addr, sizeof(daemon_addr), "%.17s", at + strlen(" address="));
			break;
		}
	}
	if (fd >= 0)
		close(fd);
	if (nlocal)
		return 0;
	if (adapter)
		complain(NULL, "no adapter %s", adapter);
	else
		complain(NULL, "no Bluetooth adapter on this machine");
	return -1;
}

/* The one adapter a key is to be for: 0, or -1 and it was said. */
static int one_adapter(struct lk_addr *out)
{
	const char *y;

	if (nlocal == 1) {
		*out = local[0];
		return 0;
	}
	if (stack == DAEMON && lk_addr_parse(daemon_addr, out, &y) == 0)
		return 0;
	complain(NULL, "this machine has %d Bluetooth adapters: say which one the key is for "
		 "(btconsole devices --adapter hciN key ...)", nlocal);
	return -1;
}

/* The adapter whose key K is, and as what; GK_NOT_OURS: none's. */
static enum gk_role ours(const struct lk_key *k, struct lk_addr *me)
{
	enum gk_role r, kept = GK_NOT_OURS;
	struct lk_addr d;
	const char *y;
	int i;

	/* one that names no box is for the daemon's adapter, where there are more */
	if (stack == DAEMON && lk_addr_parse(daemon_addr, &d, &y) == 0)
		for (i = 1; i < nlocal; i++)
			if (!memcmp(&local[i], &d, sizeof(d))) {
				uint16_t x = local_index[i];

				local[i] = local[0];
				local_index[i] = local_index[0];
				local[0] = d;
				local_index[0] = x;
			}
	for (i = 0; i < nlocal; i++) {
		r = gk_role(k, &local[i]);
		if (r == GK_KEPT)
			kept = r;
		else if (r != GK_NOT_OURS) {
			*me = local[i];
			return r;
		}
	}
	return kept;
}

static const char *peer_str(const struct lk_key *k, enum gk_role role, char out[25])
{
	lk_addr_str(role == GK_CLIENT ? &k->box : &k->client, out);
	return out;
}

static const char *store(void)
{
	return stack == BLUETOOTHD || (stack == DAEMON && daemon_own) ? BT_KEYS : SHARE_KEYS;
}

static void addr17(const struct lk_addr *a, char out[25])
{
	lk_addr_str(a, out);
	out[17] = 0;
}

/* ---- may it be put in place? ---- */

static int same_key(const struct lk_key *a, const struct lk_key *b)
{
	char la[LK_LINE_MAX + 1], lb[LK_LINE_MAX + 1];
	const char *y;
	size_t n = lk_line(a, la, &y);
	int r = n && lk_line(b, lb, &y) == n && !memcmp(la, lb, n);

	explicit_bzero(la, sizeof(la));
	explicit_bzero(lb, sizeof(lb));
	return r;
}

/* 0, or -1 and it was said. */
static int may_install(const struct lk_key *k, const char *file)
{
	struct lk_addr me, other;
	enum gk_role role = ours(k, &me), r;
	uint8_t le[16], have[16];
	char l[25], p[25], b[25] = "any", c[25] = "any";
	int n, i, bad = 0;
	struct gk *g;

	if (role == GK_NOT_OURS) {
		if (k->has_box)
			lk_addr_str(&k->box, b);
		if (k->has_client)
			lk_addr_str(&k->client, c);
		complain(NULL, "key %s is for the box %s and the client %s, and neither is an adapter of this machine", k->name, b, c);
		return -1;
	}
	for (i = 0; i < nlocal; i++)
		if ((role == GK_BOX || role == GK_CLIENT || role == GK_BOX_ANY) && !memcmp(&local[i], &me, sizeof(me)) &&
		    adapter_privacy(local_index[i]) == 1) {
			complain(NULL, "hci%d has LE privacy on, and changes its address: no key can be made for it", local_index[i]);
			return -1;
		}
	if (role == GK_BOX_ANY && k->has_box && stack == BLUETOOTHD) {
		complain(NULL, "key %s is for any client, which can't work while bluetoothd runs on the box", k->name);
		return -1;
	}
	g = gk_load(GK_DIR, &n, complain, NULL);
	for (i = 0; i < n && !bad; i++) {
		if (!strcmp(g[i].file, file) && !same_key(&g[i].k, k) && !replace)
			bad = 1, complain(NULL, "there is another key %s already: --replace puts this one in its place", k->name);
		r = ours(&g[i].k, &other);
		if (!bad && role == GK_BOX_ANY && r == GK_BOX_ANY && strcmp(g[i].file, file) && !memcmp(&other, &me, sizeof(me)))
			bad = 1, complain(NULL, "this box has a key for any client already, %s, and can have only one", g[i].k.name);
		if (!bad && (role == GK_BOX || role == GK_CLIENT) && r == role && strcmp(g[i].file, file) &&
		    !memcmp(&other, &me, sizeof(me)) &&
		    !memcmp(role == GK_BOX ? &g[i].k.client : &g[i].k.box, role == GK_BOX ? &k->client : &k->box, sizeof(me)))
			bad = 1, complain(NULL, "%s has the key %s already: btconsole devices key remove %s",
					  peer_str(k, role, p), g[i].k.name, g[i].k.name);
	}
	gk_free(g, n);
	if (bad)
		return -1;
	if (role != GK_BOX && role != GK_CLIENT)
		return 0;
	if (gk_link_key(k, role, &me, role == GK_BOX ? &k->client : &k->box, le) < 0)
		return -1;
	addr17(&me, l);
	addr17(role == GK_BOX ? &k->client : &k->box, p);
	if (!replace && gk_paired(store(), l, p) && (gk_stored(store(), l, p, have) < 0 || memcmp(have, le, 16))) {
		complain(NULL, "%s has another key, or is paired: --replace puts this one in its place", p);
		bad = 1;
	}
	explicit_bzero(le, sizeof(le));
	explicit_bzero(have, sizeof(have));
	return bad ? -1 : 0;
}

/* ---- putting them in place ---- */

static int run(const char *const argv[])
{
	int st = -1;
	pid_t pid;

	if (posix_spawnp(&pid, argv[0], NULL, NULL, (char *const *)argv, environ) != 0)
		return -1;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int bluetoothd_service(const char *what)
{
	const char *const sysd[] = { "systemctl", what, "bluetooth.service", NULL };
	const char *const init[] = { "service", "bluetooth", what, NULL };
	int r;

	if (access("/run/systemd/system", F_OK) == 0)
		r = run(sysd);
	else
		r = run(init);
	if (r)
		complain(NULL, "bluetoothd's service didn't %s", what);
	return r ? -1 : 0;
}

static int in_place(const struct lk_key *k, enum gk_role role, const struct lk_addr *me, int write)
{
	const struct lk_addr *peer = role == GK_BOX ? &k->client : &k->box;
	uint8_t le[16], have[16];
	char l[25], p[25];
	int ok;

	addr17(me, l);
	addr17(peer, p);
	if (gk_link_key(k, role, me, peer, le) < 0)
		return 0;
	ok = gk_stored(store(), l, p, have) == 0 && !memcmp(have, le, 16);
	if (!ok && write) {
		ok = gk_write_info(BT_KEYS, l, peer, le) == 0;
		if (!ok)
			complain(NULL, "%s/%s/%s: %s", BT_KEYS, l, p, strerror(errno));
	}
	explicit_bzero(le, sizeof(le));
	explicit_bzero(have, sizeof(have));
	return ok;
}

/* Does bluetoothd say that the key's device is paired? Waits for it to have started. */
static int bluetoothd_has(const struct lk_key *k, enum gk_role role, const struct lk_addr *me)
{
	char l[25], p[25], on[4][18];
	int tries, i, n;

	addr17(me, l);
	addr17(role == GK_BOX ? &k->client : &k->box, p);
	for (tries = 0; tries < 40; tries++) {
		n = no_bluetoothd() ? 0 : dbus_paired_adapters(p, on, 4);
		for (i = 0; i < n; i++)
			if (!strcasecmp(on[i], l))
				return 1;
		usleep(250000);
	}
	return 0;
}

static int lists(void)
{
	/* of every adapter, whatever --adapter says */
	struct lk_addr all[ADAPTERS];
	const char *y;
	char a[18];
	bdaddr_t ba;
	int i, n = 0;

	for (i = 0; i < ADAPTERS; i++)
		if (index_address((uint16_t)i, &ba) == 0 && bacmp(&ba, &bt_addr_any)) {
			ba2str(&ba, a);
			if (lk_addr_parse(a, &all[n], &y) == 0)
				n++;
		}
	if (gk_boxes_write(GK_BOXES, GK_DIR, all, n) == 0)
		return 0;
	complain(NULL, "%s: %s", GK_BOXES, strerror(errno));
	return -1;
}

/* The daemon reads the directory again, and says what became of it. 0, or -1. */
static int tell_daemon(void)
{
	char line[400], why[200] = "";
	int fd = control_request(NULL, "keys\n", why, sizeof(why)), ok = 0;

	while (fd >= 0 && control_read_line(fd, line, sizeof(line)) > 0)
		ok |= !strcmp(line, "keys");
	if (fd >= 0)
		close(fd);
	if (!ok)
		complain(NULL, "btconsole serve doesn't take given keys (%s): restart it", why[0] ? why : "an older version?");
	return ok ? 0 : -1;
}

/*
 * The keys in K, which are files already, in place: 0, or 1 when one isn't. What it says goes to stderr, as "new"
 * prints its key on stdout.
 */
static int put_in_place(const struct gk *k, int n)
{
	int i, rc = 0, todo = 0, stopped = 0, was_up[ADAPTERS] = { 0 }, tries;

	if (lists() < 0)
		return 1;
	if (stack == DAEMON && tell_daemon() < 0)
		return 1;
	for (i = 0; i < n && stack == BLUETOOTHD; i++) {
		struct lk_addr me;
		enum gk_role role = ours(&k[i].k, &me);

		if (role == GK_BOX || role == GK_CLIENT)
			todo += !in_place(&k[i].k, role, &me, 0);
	}
	if (stack == BLUETOOTHD && todo && restart) {
		for (i = 0; i < nlocal; i++)
			was_up[i] = adapter_powered(local_index[i]);
		if (bluetoothd_service("stop") < 0)
			return 1;
		stopped = 1;
	}
	for (i = 0; i < n; i++) {
		struct lk_addr me, *peer;
		enum gk_role role = ours(&k[i].k, &me);
		struct lk_key key = k[i].k;
		char p[25], l[25], why[200];
		uint8_t le[16];

		if (role == GK_KEPT || role == GK_NOT_OURS) {
			fprintf(stderr, "key %s: kept. Before this machine can use it: btconsole devices key use %s BOX\n", key.name, key.name);
			explicit_bzero(&key, sizeof(key));
			continue;
		}
		if (role == GK_BOX_ANY) {
			if (stack == BLUETOOTHD || (stack == NOBODY && !key.has_box))
				fprintf(stderr, "key %s: kept. To use it from here as a client: btconsole devices key use %s BOX\n",
					key.name, key.name);
			else
				fprintf(stderr, "key %s: in place, for any client that has it%s\n", key.name,
					stack == NOBODY ? ", once btconsole serve runs" : "");
			explicit_bzero(&key, sizeof(key));
			continue;
		}
		peer = role == GK_BOX ? &key.client : &key.box;
		addr17(peer, p);
		addr17(&me, l);
		if (stack == NOBODY && gk_link_key(&key, role, &me, peer, le) == 0) {
			if (share_store_alone(l, p, peer->is_static, le, why, sizeof(why)) < 0) {
				complain(NULL, "key %s: not in place for %s: %s", key.name, p, why);
				rc = 1;
			}
			explicit_bzero(le, sizeof(le));
		}
		if (in_place(&key, role, &me, stopped)) {
			if (!stopped)
				fprintf(stderr, "key %s: in place for %s, this machine being the %s\n", key.name, p,
					role == GK_BOX ? "box" : "client");
		} else if (stack == BLUETOOTHD && !stopped) {
			complain(NULL, "key %s: kept, but not in place for %s: bluetoothd reads its keys only as it starts. "
				 "This restarts it, and ends every Bluetooth connection of this machine:\n"
				 "  btconsole devices key install --restart-bluetoothd", key.name, p);
			rc = 1;
		} else if (stack == DAEMON && strcasecmp(l, daemon_addr)) {
			complain(NULL, "key %s: is for the adapter %s, and btconsole serve runs on %s: not in place", key.name, l, daemon_addr);
			rc = 1;
		} else if (!rc) {
			complain(NULL, "key %s: not in place for %s: btconsole serve's log says why", key.name, p);
			rc = 1;
		}
		explicit_bzero(&key, sizeof(key));
	}
	if (stopped) {
		if (bluetoothd_service("start") < 0)
			return 1;
		for (i = 0; i < n; i++) {
			struct lk_addr me;
			enum gk_role role = ours(&k[i].k, &me);
			char p[25];

			if (role != GK_BOX && role != GK_CLIENT)
				continue;
			addr17(role == GK_BOX ? &k[i].k.client : &k[i].k.box, p);
			if (bluetoothd_has(&k[i].k, role, &me)) {
				fprintf(stderr, "key %s: in place for %s, this machine being the %s\n", k[i].k.name, p,
					role == GK_BOX ? "box" : "client");
			} else {
				complain(NULL, "key %s: written for %s, but bluetoothd doesn't show it as paired", k[i].k.name, p);
				rc = 1;
			}
		}
		for (i = 0; i < nlocal; i++)	/* a connection right after this command is to work */
			for (tries = 0; was_up[i] && !adapter_powered(local_index[i]) && tries < 40; tries++)
				usleep(250000);
	}
	return rc;
}

/* ---- the commands ---- */

static int keep(const struct lk_key *k, const char *file)
{
	if (gk_save(GK_DIR, file, k) == 0)
		return 0;
	complain(NULL, "%s/%s: %s", GK_DIR, file, strerror(errno));
	return -1;
}

static int print_key(const struct lk_key *k)
{
	char line[LK_LINE_MAX + 1];
	const char *why;
	int r = lk_line(k, line, &why) ? 0 : -1;

	if (r < 0)
		complain(NULL, "%s", why);
	else if (puts(line) == EOF || fflush(stdout) == EOF)
		r = -1;
	explicit_bzero(line, sizeof(line));
	return r;
}

static int parse_addr(const char *opt, const char *s, struct lk_addr *a, int *has)
{
	const char *why;

	if (lk_addr_parse(s, a, &why) < 0) {
		complain(NULL, "%s %s: %s", opt, s, why);
		return -1;
	}
	*has = 1;
	return 0;
}

/* The master key in FILE, which nobody else may read, or on the standard input. 0, or -1 and it was said. */
static int read_master(const char *file, uint8_t master[LK_SECRET])
{
	int use_stdin = !strcmp(file, "-"), r = -1;
	FILE *f = use_stdin ? stdin : fopen(file, "re");
	char line[512], more[2];
	const char *why;
	struct stat st;

	if (!f) {
		complain(NULL, "%s: %s", file, strerror(errno));
		return -1;
	}
	if (!use_stdin && (fstat(fileno(f), &st) < 0 || (S_ISREG(st.st_mode) && (st.st_mode & 077)))) {
		complain(NULL, "%s: a master key's file is for its owner alone: chmod 600 %s", file, file);
		fclose(f);
		return -1;
	}
	setvbuf(f, NULL, _IONBF, 0);	/* no copy of it in stdio's buffer */
	if (!fgets(line, sizeof(line), f))
		complain(NULL, "%s: no master key in it", file);
	else if (fgets(more, sizeof(more), f))
		complain(NULL, "%s: not a master key: there is more in it than one line", file);
	else if (lk_master_parse(line, strlen(line), master, &why) < 0)
		complain(NULL, "%s: %s", file, why);
	else
		r = 0;
	explicit_bzero(line, sizeof(line));
	if (!use_stdin)
		fclose(f);
	return r;
}

static int cmd_master(void)
{
	char line[LK_LINE_MAX + 1];
	struct lk_key k;
	const char *why;
	int r = -1;

	if (gk_random(&k) < 0)
		complain(NULL, "no random bytes: %s", strerror(errno));
	else if (!lk_master_line(k.secret, line, &why))
		complain(NULL, "%s", why);
	else if (puts(line) != EOF && fflush(stdout) != EOF)
		r = 0;
	explicit_bzero(&k, sizeof(k));
	explicit_bzero(line, sizeof(line));
	return r < 0;
}

/* A box's key from the master key, or the link key that one client needs for it. Only printed. */
static int new_from_master(struct lk_key *k)
{
	uint8_t master[LK_SECRET];
	const char *why;

	if (!k->has_box) {
		complain(NULL, "--master: say which box the key is for, with --box ADDRESS");
		return 2;
	}
	if (k->has_client && !link_key_only) {
		/* the line would say that it is for one client, and hold the secret that is for all of them */
		complain(NULL, "--master with --client also needs --link-key: the client gets its link key, and not the box's secret");
		return 2;
	}
	if (link_key_only && !k->has_client) {
		complain(NULL, "--link-key: say which client it is for, with --client ADDRESS");
		return 2;
	}
	if (read_master(master_file, master) < 0)
		return 1;
	lk_box_secret(master, &k->box, k->secret);
	explicit_bzero(master, sizeof(master));
	if (link_key_only && lk_to_link_key(k, &why) < 0) {
		complain(NULL, "%s", why);
		return 1;
	}
	return print_key(k) < 0;
}

static int cmd_new(const char *name, struct lk_key *k, const char *adapter)
{
	char file[100];
	struct gk g;
	int rc;

	if (!lk_name_ok(name)) {
		complain(NULL, "\"%s\": a key's name has up to %d letters, digits, '.', '_' and '-', and starts with a letter or digit",
			 name, LK_NAME_MAX);
		return 2;
	}
	snprintf(k->name, sizeof(k->name), "%s", name);
	if (master_file)
		return new_from_master(k);
	if (link_key_only) {
		complain(NULL, "--link-key needs --master FILE, from which the box's secret is made");
		return 2;
	}
	if (gk_random(k) < 0) {
		complain(NULL, "no random bytes: %s", strerror(errno));
		return 1;
	}
	if (k->has_box || no_install)
		return print_key(k) < 0;
	if (look_around(adapter) < 0 || one_adapter(&k->box) < 0)
		return 1;
	k->has_box = 1;
	if (stack == BLUETOOTHD && k->has_client && !restart) {
		complain(NULL, "bluetoothd runs here and reads its keys only as it starts: --restart-bluetoothd restarts it, and ends "
			 "every Bluetooth connection of this machine. Or --no-install, to only print a key");
		return 1;
	}
	gk_file_name(file, sizeof(file), k, 0);
	if (may_install(k, file) < 0 || keep(k, file) < 0)
		return 1;
	g.k = *k;
	snprintf(g.file, sizeof(g.file), "%s", file);
	rc = put_in_place(&g, 1);
	explicit_bzero(&g, sizeof(g));
	/* printed all the same when it isn't in place yet: the key is made and kept */
	return print_key(k) < 0 || rc;
}

/* The keys in F, one a line, added to G. */
static int read_keys(FILE *f, const char *name, struct gk *g, int *n)
{
	char line[1024];
	int ln = 0, r = 0, any = 0;

	while (fgets(line, sizeof(line), f)) {
		size_t len = strcspn(line, "\r\n");
		const char *why;

		ln++;
		if (!len || line[0] == '#')
			continue;
		any = 1;
		if (*n == FRESH)
			r = -1, complain(NULL, "%s: more than %d keys at once", name, FRESH);
		else if (lk_parse(line, len, &g[*n].k, &why) < 0)
			r = -1, complain(NULL, "%s, line %d: not a key: %s", name, ln, why);
		else
			(*n)++;
		if (r < 0)
			break;
	}
	explicit_bzero(line, sizeof(line));
	if (!r && !any)
		r = -1, complain(NULL, "%s: no key in it", name);
	return r;
}

static int cmd_install(int argc, char **argv, const char *adapter)
{
	static struct gk g[FRESH];
	struct gk *all;
	int n = 0, i, rc;

	if (look_around(adapter) < 0)
		return 1;
	if (!argc) {	/* those that are here: after an image was written, or when bluetoothd has forgotten one */
		all = gk_load(GK_DIR, &n, complain, NULL);
		if (!n)
			complain(NULL, "%s: no keys", GK_DIR);
		rc = n ? put_in_place(all, n) : 1;
		gk_free(all, n);
		return rc;
	}
	for (i = 0; i < argc; i++) {
		FILE *f = strcmp(argv[i], "-") ? fopen(argv[i], "re") : stdin;
		int r;

		if (!f) {
			complain(NULL, "%s: %s", argv[i], strerror(errno));
			explicit_bzero(g, sizeof(g));
			return 1;
		}
		r = read_keys(f, strcmp(argv[i], "-") ? argv[i] : "standard input", g, &n);
		if (f != stdin)
			fclose(f);
		if (r < 0) {
			explicit_bzero(g, sizeof(g));
			return 1;
		}
	}
	/* first all of them looked at, then all kept, and bluetoothd restarted once */
	for (i = 0; i < n; i++) {
		struct lk_addr me;

		/* a box that is known, and any client: this machine is one */
		if (g[i].k.has_box && !g[i].k.has_client && ours(&g[i].k, &me) == GK_KEPT) {
			if (one_adapter(&g[i].k.client) < 0) {
				explicit_bzero(g, sizeof(g));
				return 1;
			}
			g[i].k.has_client = 1;
		}
		gk_file_name(g[i].file, sizeof(g[i].file), &g[i].k, 0);
		if (may_install(&g[i].k, g[i].file) < 0) {
			explicit_bzero(g, sizeof(g));
			return 1;
		}
	}
	for (i = 0, rc = 0; i < n && !rc; i++)
		rc = keep(&g[i].k, g[i].file) < 0;
	if (!rc)
		rc = put_in_place(g, n);
	explicit_bzero(g, sizeof(g));
	return rc;
}

static int cmd_use(const char *name, int argc, char **argv, const char *adapter)
{
	static struct gk g[FRESH];
	struct lk_key base;
	struct gk *all;
	int n, i, have = 0, rc = 1;

	if (look_around(adapter) < 0)
		return 1;
	if (argc > FRESH) {
		complain(NULL, "more than %d boxes at once", FRESH);
		return 1;
	}
	memset(&base, 0, sizeof(base));
	all = gk_load(GK_DIR, &n, complain, NULL);
	for (i = 0; i < n; i++)
		if (!strcmp(all[i].k.name, name) && (!have || !all[i].k.has_box)) {
			base = all[i].k;
			have = 1;
		}
	gk_free(all, n);
	if (!have) {
		complain(NULL, "no key %s here (btconsole devices key show lists them)", name);
		return 1;
	}
	if (base.has_box) {
		complain(NULL, "the key %s is for one box, and says which: btconsole devices key install", name);
		goto out;
	}
	if (!base.has_client && one_adapter(&base.client) < 0)
		goto out;
	base.has_client = 1;
	for (i = 0; i < argc; i++) {
		struct ble_dev d;
		const char *why;
		int r;

		g[i].k = base;
		if (lk_addr_parse(argv[i], &g[i].k.box, &why) < 0) {
			fprintf(stderr, "looking for \"%s\"...\n", argv[i]);
			r = ble_find(adapter, argv[i], 10, &d);
			if (r < 0) {
				if (r == -1)
					complain(NULL, "%s: not seen in a scan: is it in range and switched on? Or give its address", argv[i]);
				goto out;
			}
			if (lk_addr_parse(d.address, &g[i].k.box, &why) < 0)
				goto out;
			g[i].k.box.is_static = d.random == 1;
			if (d.random == 1 && (g[i].k.box.addr[0] & 0xc0) != 0xc0) {
				complain(NULL, "%s: its address %s changes: give its own address", argv[i], d.address);
				goto out;
			}
			fprintf(stderr, "%s: %s\n", d.name, d.address);
		}
		g[i].k.has_box = 1;
		gk_file_name(g[i].file, sizeof(g[i].file), &g[i].k, 1);
		{
			struct lk_addr me;

			if (ours(&g[i].k, &me) != GK_CLIENT) {
				complain(NULL, "the key %s is for another client than this machine", name);
				goto out;
			}
		}
		if (may_install(&g[i].k, g[i].file) < 0)
			goto out;
	}
	for (i = 0; i < argc; i++)
		if (keep(&g[i].k, g[i].file) < 0)
			goto out;
	rc = put_in_place(g, argc);
out:
	explicit_bzero(&base, sizeof(base));
	explicit_bzero(g, sizeof(g));
	return rc;
}

static int cmd_show(const char *name, const char *adapter)
{
	int n, i, found = 0, r = 0;
	struct gk *g = gk_load(GK_DIR, &n, complain, NULL);

	if (name) {	/* the one that came in, rather than those that "use" made of it */
		for (i = 0; i < n && !found; i++)
			if (!strcmp(g[i].k.name, name) && !strchr(g[i].file, '+'))
				found = 1, r = print_key(&g[i].k);
		for (i = 0; i < n && !found; i++)
			if (!strcmp(g[i].k.name, name))
				found = 1, r = print_key(&g[i].k);
		if (!found)
			complain(NULL, "no key %s in %s", name, GK_DIR);
		gk_free(g, n);
		return !found || r < 0;
	}
	if (!n) {
		printf("no given keys\n");
		return 0;
	}
	if (look_around(adapter) < 0) {
		gk_free(g, n);
		return 1;
	}
	printf("%-24s %-8s %-24s %s\n", "key", "this is", "for", "state");
	for (i = 0; i < n; i++) {
		struct lk_addr me;
		enum gk_role role = ours(&g[i].k, &me);
		char p[25] = "any client", l[25] = "";

		if (role == GK_BOX || role == GK_CLIENT)
			peer_str(&g[i].k, role, p);
		if (role != GK_KEPT && role != GK_NOT_OURS)
			addr17(&me, l);
		if (role == GK_BOX_ANY && (stack == BLUETOOTHD || (stack == NOBODY && !g[i].k.has_box)))
			role = GK_KEPT;
		printf("%-24s %-8s %-24s %s\n", g[i].k.name, role == GK_CLIENT ? "client" : role == GK_BOX || role == GK_BOX_ANY ? "box" : "-",
		       role == GK_KEPT || role == GK_NOT_OURS ? "-" : p,
		       role == GK_NOT_OURS ? "for other machines' adapters" :
		       role == GK_KEPT ? "kept (btconsole devices key use)" :
		       role == GK_BOX_ANY ? (stack != DAEMON ? "btconsole serve isn't running" : strcasecmp(l, daemon_addr) ?
					     "for an adapter that btconsole serve isn't on" : "in place") :
		       in_place(&g[i].k, role, &me, 0) ? "in place" : "not in place (btconsole devices key install)");
	}
	gk_free(g, n);
	return 0;
}

/* The device's key, away from where the stack has it, if it is still the given one. */
static int take_away(const struct lk_key *k)
{
	struct lk_addr me;
	enum gk_role role = ours(k, &me);
	char l[25], p[25], why[200];

	if ((role != GK_BOX && role != GK_CLIENT) || !in_place(k, role, &me, 0))
		return 0;
	addr17(&me, l);
	addr17(role == GK_BOX ? &k->client : &k->box, p);
	if (stack == BLUETOOTHD ? dbus_remove(p, l) < 0 : share_store_alone(l, p, 0, NULL, why, sizeof(why)) < 0) {
		complain(NULL, "%s: its key isn't taken away: %s", p, stack == BLUETOOTHD ? "bluetoothd doesn't do it" : why);
		return -1;
	}
	return 0;
}

static int cmd_remove(const char *name, const char *adapter)
{
	char path[400];
	int n, i, found = 0, rc = 0;
	struct gk *g = gk_load(GK_DIR, &n, complain, NULL);

	for (i = 0; i < n; i++)
		found += !strcmp(g[i].k.name, name);
	if (!found) {
		complain(NULL, "no key %s in %s", name, GK_DIR);
		gk_free(g, n);
		return 1;
	}
	if (look_around(adapter) < 0)	/* no adapter now: the files go all the same */
		stack = DAEMON;
	for (i = 0; i < n; i++) {
		if (strcmp(g[i].k.name, name))
			continue;
		if (stack != DAEMON)
			rc |= take_away(&g[i].k) < 0;
		snprintf(path, sizeof(path), "%s/%s", GK_DIR, g[i].file);
		if (unlink(path) < 0) {
			complain(NULL, "%s: %s", path, strerror(errno));
			rc = 1;
		}
	}
	gk_free(g, n);
	rc |= lists() < 0;
	if (stack == DAEMON && nlocal)
		rc |= tell_daemon() < 0;
	if (!rc)
		fprintf(stderr, "key %s: removed\n", name);
	return rc;
}

void key_forget(const char *address)
{
	char path[400], p[25];
	int n, i, gone = 0;
	struct gk *g = gk_load(GK_DIR, &n, NULL, NULL);

	if (!n || look_around(NULL) < 0) {
		gk_free(g, n);
		return;
	}
	for (i = 0; i < n; i++) {
		struct lk_addr me;
		enum gk_role role = ours(&g[i].k, &me);

		if (role == GK_BOX_ANY && stack == DAEMON) {
			struct link_info li = LINK_UNKNOWN;

			gk_facts(&li, GK_DIR, store(), daemon_addr, address);
			if (li.anyclient)
				fprintf(stderr, "%s has the key %s, for any client: it can come back for as long as that key is here\n",
					address, li.key);
		}
		if (role != GK_BOX && role != GK_CLIENT)
			continue;
		addr17(role == GK_BOX ? &g[i].k.client : &g[i].k.box, p);
		if (strcasecmp(p, address))
			continue;
		snprintf(path, sizeof(path), "%s/%s", GK_DIR, g[i].file);
		if (unlink(path) == 0) {
			gone = 1;
			fprintf(stderr, "key %s: removed with it\n", g[i].k.name);
		}
	}
	gk_free(g, n);
	if (gone)
		lists();
}

int key_main(int argc, char **argv, const char *adapter)
{
	struct lk_key k = { .has_box = 0 };
	const char *cmd = argc ? argv[0] : "";
	char *arg[FRESH + 2];
	int i, n = 0, rc = 2;

	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
		key_usage(stdout);
		return 0;
	}
	for (i = 1; i < argc; i++) {
		int new = !strcmp(cmd, "new");

		if (new && !strcmp(argv[i], "--client") && i + 1 < argc) {
			if (parse_addr("--client", argv[++i], &k.client, &k.has_client) < 0)
				return 2;
		} else if (new && !strcmp(argv[i], "--box") && i + 1 < argc) {
			if (parse_addr("--box", argv[++i], &k.box, &k.has_box) < 0)
				return 2;
		} else if (new && !strcmp(argv[i], "--no-install")) {
			no_install = 1;
		} else if (new && !strcmp(argv[i], "--master") && i + 1 < argc) {
			master_file = argv[++i];
		} else if (new && !strcmp(argv[i], "--link-key")) {
			link_key_only = 1;
		} else if (!strcmp(argv[i], "--replace")) {
			replace = 1;
		} else if (!strcmp(argv[i], "--restart-bluetoothd")) {
			restart = 1;
		} else if ((argv[i][0] == '-' && argv[i][1]) || n == FRESH + 1) {
			key_usage(stderr);
			return 2;
		} else {
			arg[n++] = argv[i];
		}
	}
	umask(077);
	if (geteuid() != 0 && !(!strcmp(cmd, "new") && (k.has_box || no_install || master_file)) && strcmp(cmd, "master") && cmd[0]) {
		complain(NULL, "devices key %s: only root can do that (sudo)", cmd);
		return 1;
	}
	if (!strcmp(cmd, "new") && n == 1)
		rc = cmd_new(arg[0], &k, adapter);
	else if (!strcmp(cmd, "master") && !n)
		rc = cmd_master();
	else if (!strcmp(cmd, "install"))
		rc = cmd_install(n, arg, adapter);
	else if (!strcmp(cmd, "use") && n >= 2)
		rc = cmd_use(arg[0], n - 1, arg + 1, adapter);
	else if (!strcmp(cmd, "show") && n <= 1)
		rc = cmd_show(n ? arg[0] : NULL, adapter);
	else if (!strcmp(cmd, "remove") && n == 1)
		rc = cmd_remove(arg[0], adapter);
	else
		key_usage(stderr);
	explicit_bzero(&k, sizeof(k));
	return rc;
}
