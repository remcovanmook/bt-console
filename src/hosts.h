/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The client's hosts file, ~/.btconsole/hosts: a line per box, "name key=value ...".
 *
 *   nanopi  classic=AA:BB:CC:DD:EE:FF le=AA:BB:CC:DD:EE:FF/public last=l2cap l2cap_ms=310 rfcomm_ms=1150
 *   aircon  le=11:22:33:44:55:66/random profile=airconsole
 *   lab     classic=11:22:33:44:55:77 user=ops identity=~/.ssh/lab_ed25519 identity=root:~/.ssh/lab_sk
 *
 * classic= and channel= are for RFCOMM, le= for Bluetooth LE (macOS writes a CoreBluetooth ID
 * there), key=NAME says that this machine was given a key for the box (docs/LINK-KEYS.md), profile= names a BLE serial adapter's kind; user= and identity= are who logs in, with
 * which key first, as ssh's User and IdentityFile (written by hand; identity=USER:FILE is that user's key,
 * and there can be several); last= and the times are what the client
 * learned connecting (btconsole.c). Keys it doesn't know are kept as they are. Also read: lines of
 * the short form "name address [channel]" (classic), and ~/.bleconsole/hosts, whose lines are
 * "name address [public|random] [profile]" (LE).
 */
#ifndef BTCONSOLE_HOSTS_H
#define BTCONSOLE_HOSTS_H

#include <stddef.h>

#define HOST_IDENTITIES	8	/* identity= fields kept for a box */

struct host {
	char name[128];
	char classic[18];	/* "": not known */
	int channel;		/* -1: not known */
	char le[40];		/* an address, or (written by the macOS client) an ID; "": not known */
	int le_random;		/* -1: not said, 0: public, 1: random */
	char profile[40];
	char user[33];		/* user=: the user to log in as; "": not said */
	char identity[HOST_IDENTITIES][256];	/* identity=FILE or USER:FILE: a key file to offer first (ca_identity()) */
	int nidentity;
	int box;		/* box=btconsole: it is btconsole serve (it sent a link report), so it takes a key login */
	char key[33];		/* key=: this machine was given a key for it, by that name: never pair with it (givenkeys.h) */
	char last[8];		/* "rfcomm", "l2cap", "gatt" or "" */
	long rfcomm_ms, l2cap_ms;	/* 0: not known */
	char other[256];	/* key=value fields this client doesn't know, as they were */
};

void host_init(struct host *h, const char *name);

/*
 * NAME's entry: from PATH, with what it lacks filled in from OLD_PATH (the LE hosts file; NULL:
 * none). 1 if either had it, else 0.
 */
int hosts_lookup(const char *path, const char *old_path, const char *name, struct host *out);

/* Each entry of PATH, then those of OLD_PATH not in PATH; stops when fn returns nonzero. */
int hosts_each(const char *path, const char *old_path, int (*fn)(const struct host *h, void *ud), void *ud);

/* Write H as its line in PATH: in place of NAME's line, or added. 0, or -1 with errno. */
int hosts_save(const char *path, const struct host *h);

#endif
