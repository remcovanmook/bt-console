/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_ACCESS_H
#define BTCONSOLE_ACCESS_H

#include "link.h"

/*
 * The access list: which paired device gets which console, on top of pairing (access.c).
 * No file: every paired device gets the session as before.
 */
/* make SYSCONFDIR=... passes it, for the binary to look where make install puts the files */
#ifndef SYSCONFDIR
#define SYSCONFDIR	"/etc"
#endif
#ifndef CONF_DIR
#define CONF_DIR	SYSCONFDIR "/btconsole"
#endif
#define ACCESS_FILE	CONF_DIR "/access"

struct access_rule {
	int line;		/* where it came from; 0: there is no file */
	int deny;		/* users "-" */
	int prompt;		/* users other than "*": btconsole asks the name, login(1) the password */
	int sc, mitm;		/* the link must be Secure Connections / authenticated pairing */
	int nopasswd;		/* the one user, logged in without a password (login -f) */
	char users[256];	/* the users field as written ("*", "remco,ops", "*,!root", "-") */
	char forced[64];	/* one plain name: that user, no name prompt */
	char command[512];	/* command=: the session command for this device; "" if none */
	char forward[128];	/* forward=: the ports it may reach on localhost, "22/tcp,51820/udp"; "" if none */
	char why[320];		/* denied: why, for the log */
};

/* The rule for PEER (an address) in FILE. 1: let in (R says how), 0: refused (R->why says why). */
int access_lookup(const char *file, const char *peer, struct access_rule *r);

/*
 * May PEER reach PORT (UDP: 1, TCP: 0) on localhost (forward.c)? 1: yes, R holds its line (for sc
 * and mitm); 0: no, R->why says why. Unlike a session, no file or no forward= means no.
 */
int access_forward(const char *file, const char *peer, int udp, int port, struct access_rule *r);

/* A forward= list ("22/tcp,51820/udp"): 0 if it is one, -1 if not. */
int access_valid_forward(const char *list);

/* Whether USER may log in under rule R. */
int access_user_ok(const struct access_rule *r, const char *user);

/* Whether a link as LI says is good enough for R. 0: no, WHY says what it lacks. */
int access_link_ok(const struct access_rule *r, const struct link_info *li, char *why, size_t len);

/* A user name we hand to login(1): letters, digits, . _ - (not first), and a final $. */
int access_valid_user(const char *s);

/* btconsole devices: change the file. USERS "-" denies; OPTIONS as in the file ("sc", "command=...").
 * PEER "*": the line for every other device. 0, or -1 with errno / a message on stderr. */
int access_set(const char *file, const char *peer, const char *users, const char *options);
int access_unset(const char *file, const char *peer);	/* 1: removed, 0: had none */

/* The users field of PEER's line, for btconsole devices; NULL: none (or no file). */
const char *access_describe(const char *file, const char *peer, char *buf, size_t len);

#endif
