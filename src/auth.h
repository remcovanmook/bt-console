/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The box's side of a key login (auth.c), for the console (session.c) and the forwarding channel
 * (forward.c). The client initiates; see docs/DESIGN.md, "Logging in with a key".
 *
 *   client: auth user=NAME explicit=0|1 key=BLOB	(console; forwarding adds want=L|R|LR;
 *						 forward=1: the console's forwards log in too)
 *   box:    auth challenge nonce=HEX addr=BOX		the key would do: sign
 *           auth no					it wouldn't: the next key, if any
 *           auth off					keys aren't considered here
 *   client: auth sig=SIG				SIG over auth_signed_data()
 *           auth key=BLOB				the next key
 *           auth none					no more keys
 *   box:    auth ok					logged in
 *   client: auth via=TOKEN				the console, after "none": the token its forwarding
 *						channel was given when it logged in as this user
 *   box:    auth ok via=forward			the console: that channel's login counts here
 *						(no second password)
 *
 * On the forwarding control channel the same lines, and from a client that says rev=2 in its first:
 *   box:    link REPORT				how the link is protected (link.h), with the box's
 *						address, before any answer to a key or a password
 *   box:    token TOKEN				before "auth ok": for this client's console
 */
#ifndef BTCONSOLE_AUTH_H
#define BTCONSOLE_AUTH_H

#include <stddef.h>
#include <stdint.h>

#include "sshkey.h"

struct auth {
	char user[33];
	int explicit;		/* the user named it (user@box, -l): no name prompt after */
	int haskey;		/* the last offer had a key */
	int offers;		/* keys offered so far */
	int challenged;		/* a challenge is out for KEY */
	long long deadline;		/* when it runs out (ms) */
	struct sshkey key;
	struct authkey_opts opts;
	char where[300];	/* the key's authorized_keys line, "FILE:LINE" */
	uint8_t nonce[AUTH_NONCE];
};

/*
 * A client's offer: "user=... explicit=... key=..." (user only in the first; key= missing: none
 * to offer). 1: a key, 0: no key, -1: not a valid offer (WHY); a change of user is one.
 */
int auth_offer(struct auth *a, const char *msg, char *why, size_t len);

/* May A's key log in as A's user: in the user's authorized_keys, the account not locked? 1, or 0 (WHY). */
int auth_key_allowed(struct auth *a, char *why, size_t len);

/* A challenge for A's key into REPLY ("challenge nonce=... addr=BOX"), good for AUTH_SIG_MS. */
void auth_challenge(struct auth *a, const char *box, char *reply, size_t len);

/* The client's "sig=" value, for PURPOSE: 1, logged in; 0: not (WHY). */
int auth_check(struct auth *a, const char *purpose, const char *box, const char *sig_b64, char *why, size_t len);

/* "ED25519 key SHA256:..." for the log. */
void auth_describe(const struct auth *a, char *out, size_t len);

#endif
