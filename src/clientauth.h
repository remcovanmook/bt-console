/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The client's side of a key login (clientauth.c; the box's is auth.h): which keys to offer, in
 * what order, and the answer to each of the box's messages. For the console and the forwarding
 * channel, on Linux and Windows.
 */
#ifndef BTCONSOLE_CLIENTAUTH_H
#define BTCONSOLE_CLIENTAUTH_H

#include <stddef.h>

#include "sshagent.h"

struct client_auth {
	char user[33];
	int explicit;		/* user@box, -l or the hosts file's user=: not just the local name */
	char box[2][18];	/* the box's addresses, classic and LE, as we know them; "": not known */
	const char *purpose;	/* "console" or "forward" */
	struct ckey keys[AUTH_KEYS_MAX];
	int nkeys, cur;		/* cur: the one offered last */
	int done;		/* "none" sent, or logged in, or off */
	char hint[300];		/* why a key file was left out, for when no key works */
};

/*
 * Set up CA for USER (NULL: the local user's name) at BOX (or BOX2: its classic and LE addresses;
 * NULL or "": not known; a challenge for another address isn't signed), and the keys to offer: IDENTITY first
 * (-i, the hosts file's identity=; NULL: none), then the agent's, then ~/.ssh/id_ed25519 and
 * id_ecdsa (unencrypted, or through the agent).
 */
void ca_init(struct client_auth *ca, const char *user, int explicit, const char *box, const char *box2,
	     const char *purpose, const char *identity);

/* The first message ("user=... explicit=... key=..."), without "auth " in front. */
void ca_first(struct client_auth *ca, char *out, size_t len);

enum ca_result {
	CA_REPLY,	/* send OUT */
	CA_OK,		/* logged in (OUT: which key, for -v) */
	CA_OFF,		/* the box doesn't take keys here */
	CA_PASSWORD,	/* (forwarding) the box asks for the password */
	CA_WRONG,	/* (forwarding) the password was wrong: ask again */
	CA_REFUSED,	/* (forwarding) OUT says why */
	CA_IGNORE,	/* nothing to do */
};

/* The box's message MSG (without "auth "): what to do. */
enum ca_result ca_answer(struct client_auth *ca, const char *msg, char *out, size_t len);

/* The local user's name, for when none is given. */
const char *ca_local_user(void);

void ca_wipe(struct client_auth *ca);

#endif
