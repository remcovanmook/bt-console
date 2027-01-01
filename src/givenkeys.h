/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The keys this machine was given (docs/LINK-KEYS.md): /etc/btconsole/keys.d, one file for each, and
 * what they are for here. A machine finds out by its own adapter's address whether it is a key's box
 * or its client. Files only: the daemon's part is given.c, the command's keycmd.c.
 */
#ifndef BTCONSOLE_GIVENKEYS_H
#define BTCONSOLE_GIVENKEYS_H

#include "link.h"
#include "linkkey.h"

#ifndef SYSCONFDIR
#define SYSCONFDIR	"/etc"
#endif
#ifndef CONF_DIR
#define CONF_DIR	SYSCONFDIR "/btconsole"
#endif
#ifndef STATE_DIR
#define STATE_DIR	"/var/lib/btconsole"
#endif
#define GK_DIR		CONF_DIR "/keys.d"	/* the keys: *.key, root's, 0600 */
#define GK_CLIENTS	CONF_DIR "/clients"	/* clients the box makes a key for at its start */
#define GK_BOXES	CONF_DIR "/given"	/* a client's: which boxes it has a key for (no secrets: anyone may read it) */
#define GK_STATE	STATE_DIR "/given"	/* what the daemon put in place, to take away again */

typedef void (*gk_say)(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

struct gk {
	struct lk_key k;
	char file[100];		/* its file's name in the directory */
};

/*
 * The keys in DIR, in the order of their files' names: an array to give back to gk_free(), *N long;
 * NULL with *N 0 when there are none. A file that isn't root's (or the caller's own), that others can
 * read or write, or that isn't one key's line is left out, and SAY is told.
 */
struct gk *gk_load(const char *dir, int *n, gk_say say, void *ud);
void gk_free(struct gk *g, int n);

/* What a key is for on the machine whose adapter is LOCAL. */
enum gk_role {
	GK_NOT_OURS,	/* another box's and another client's */
	GK_BOX,		/* this is the box, for one client */
	GK_BOX_ANY,	/* this is the box, for any client (one that names neither side counts as this) */
	GK_CLIENT,	/* this is the client, for one box */
	GK_KEPT,	/* this is a client, and the key doesn't say yet for which box, or for which client */
};
enum gk_role gk_role(const struct lk_key *k, const struct lk_addr *local);

/* The LE link key of K between LOCAL and PEER, LOCAL being what ROLE says. 0, or -1: K isn't for them. */
int gk_link_key(const struct lk_key *k, enum gk_role role, const struct lk_addr *local, const struct lk_addr *peer,
		uint8_t le[16]);

/* The LE key stored for PEER in STORAGE/LOCAL/PEER/info (addresses without /static): 0, or -1: none. */
int gk_stored(const char *storage, const char *local, const char *peer, uint8_t le[16]);
/* Has it a key of either kind there? */
int gk_paired(const char *storage, const char *local, const char *peer);

/*
 * Whether PEER's stored key is one of the given ones: it is made from the secret again, and compared.
 * Sets LI's given, key and anyclient. Only for an LE link: there are no given classic keys.
 */
void gk_facts(struct link_info *li, const char *dir, const char *storage, const char *local, const char *peer);

/*
 * PEER's file in STORAGE as bluetoothd has it, with LE as its only key: what else is in the file stays.
 * LE NULL: without any key. 0, or -1 with errno.
 */
int gk_write_info(const char *storage, const char *local, const struct lk_addr *peer, const uint8_t le[16]);

/* A key's file in DIR (made if need be), written whole: 0, or -1 with errno. FILE: gk_file_name()'s. */
int gk_save(const char *dir, const char *file, const struct lk_key *k);
/* NAME.key; BOUND: NAME+BOX.key, for a key that is used with several boxes. */
void gk_file_name(char *out, size_t len, const struct lk_key *k, int bound);
/* A new random secret into K: 0, or -1 with errno. */
int gk_random(struct lk_key *k);

/* A link key's sum, to know it by without keeping it: 16 hex digits. */
void gk_sum(const uint8_t le[16], char out[17]);

/* ---- a client's list of the boxes it has a key for (GK_BOXES) ---- */

/* The list, made from the keys in DIR that are for one of the N adapters LOCAL. 0, or -1 with errno. */
int gk_boxes_write(const char *path, const char *dir, const struct lk_addr *local, int n);
/* BOX's key in PATH: its name, whether BOX is a static address, and the adapter it is for. 1, or 0: none. */
int gk_boxes_find(const char *path, const char *box, char name[LK_NAME_MAX + 1], int *is_static, char adapter[18]);

#endif
