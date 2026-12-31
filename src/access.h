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
	int given;		/* its key must be one that was given, not made in a pairing */
	int nopasswd;		/* the one user, logged in without a password (login -f) */
	int key;		/* key: its users log in with a key only, never a password */
	int noconsole;		/* noconsole: forwards only */
	int nlines;		/* the device's lines that let someone in (it and the others) */
	int anyforward;		/* one of them has forward= */
	char users[256];	/* the users field as written ("*", "remco,ops", "*,!root", "-") */
	char forced[64];	/* one plain name: that user, no name prompt */
	char command[512];	/* command=: the session command for this device; "" if none */
	char forward[128];	/* forward=: the ports it may reach on localhost, "22/tcp,51820/udp"; "" if none */
	char why[320];		/* denied: why, for the log */
};

/*
 * Who a device is to the list, for each PEER below: its address ("AA:BB:CC:DD:EE:FF"); over a link with a
 * given key (LI) also that key's name: "ADDRESS@NAME". With a key for any client the address proves
 * nothing, as everyone who has the key can take any address: then "ADDRESS@NAME*", and a line for the
 * address counts only when it refuses.
 */
#define ACCESS_WHO	56
void access_who(char out[ACCESS_WHO], const char *address, const struct link_info *li);

/*
 * The console line for PEER in FILE, and USER, the user it logs in as; NULL: not known
 * yet (the device's first line with a console). 1: let in (R says how; R->nlines > 1: the device
 * has other lines, so ask the name and look again with it), 0: refused (R->why says why).
 */
int access_lookup(const char *file, const char *peer, const char *user, struct access_rule *r);

/*
 * May PEER, logged in as USER (forward.c), reach PORT (UDP: 1, TCP: 0) on localhost? 1: yes, R
 * holds the user's line (for sc and mitm); 0: no, R->why says why. Unlike a session, no file or
 * no forward= means no.
 */
int access_forward(const char *file, const char *peer, const char *user, int udp, int port, struct access_rule *r);

/*
 * Is there anything PEER could forward, before anyone logs in? LOCAL_ONLY: it wants -L and
 * nothing else, which needs a forward= on one of its lines; -R needs a line that lets someone in.
 * 1: yes; 0: no, WHY says why.
 */
int access_forward_wanted(const char *file, const char *peer, int local_only, char *why, size_t len);

/*
 * USER's line for PEER, whatever it gives (a console, forwards or both; for the forwarding login).
 * 1, in R; 0: no line allows USER (R->why).
 */
int access_user_line(const char *file, const char *peer, const char *user, struct access_rule *r);

/* The "-" lines with a forward= in FILE: they granted forwards before 0.7, nothing now. */
int access_old_forwards(const char *file);

/* A forward= list ("22/tcp,51820/udp"): 0 if it is one, -1 if not. */
int access_valid_forward(const char *list);

/* Whether USER may log in under rule R. */
int access_user_ok(const struct access_rule *r, const char *user);

/* Whether a link as LI says is good enough for R. 0: no, WHY says what it lacks. */
int access_link_ok(const struct access_rule *r, const struct link_info *li, char *why, size_t len);

/*
 * May USER log in on PEER's console over a link as LI says? The one question every way into a
 * console asks (the name prompt, a key, the forwards' token, a user the client names): the user's
 * own line, and what that line asks of the link. 1: yes, R is the line; 0: no line lets USER in;
 * -1: the line does, but not over this link. R->why says why not.
 */
int access_console(const char *file, const char *peer, const char *user, const struct link_info *li,
		   struct access_rule *r);

/*
 * Before a name is known: is there a user at all that PEER's lines would give a console over a link
 * as LI says? 0: none of its lines takes this link (WHY says what the first of them lacks), so there
 * is nobody to ask a name of.
 */
int access_console_any(const char *file, const char *peer, const struct link_info *li, char *why, size_t len);

/* The same for the forwarding login, where a line without a console counts too (access_user_line()). */
int access_forwarder(const char *file, const char *peer, const char *user, const struct link_info *li,
		     struct access_rule *r);

/* A user name we hand to login(1): letters, digits, . _ - (not first), and a final $. */
int access_valid_user(const char *s);

/*
 * btconsole devices: change the file. Sets PEER's line for exactly USERS (added, or replacing the
 * one with that users field); USERS "-" replaces all its lines. OPTIONS as in the file ("sc",
 * "command=..."). PEER "*": the lines for every other device. 0, or -1 with errno / a message on
 * stderr. Here and in access_unset() PEER can also be "@NAME": the lines for a given key.
 */
int access_set(const char *file, const char *peer, const char *users, const char *options);
int access_unset(const char *file, const char *peer);	/* all its lines; 1: removed, 0: had none */

/* PEER's lines, for btconsole devices ("remco key sc; ops"); NULL: no file. */
const char *access_describe(const char *file, const char *peer, char *buf, size_t len);

#endif
