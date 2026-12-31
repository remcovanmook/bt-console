/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Port forwarding (forward.c): btconsole -L on a laptop reaches ports on the box's localhost, as
 * the access list's forward= allows, and btconsole -R lets the box reach ports on the laptop's
 * (docs/FORWARDING.md). A control channel on a fixed PSM (or
 * RFCOMM channel); each forwarded connection on a data channel the box opens for it.
 */
#ifndef BTCONSOLE_FORWARD_H
#define BTCONSOLE_FORWARD_H

#include "daemon.h"

#define DEFAULT_FORWARD_PSM	0x1001
#define DEFAULT_FORWARD_CHANNEL	23	/* RFCOMM, for the macOS and Windows clients */
#define DEFAULT_FORWARD_LE_PSM	0xc5	/* LE, next to the console's channel (0xc3) */

/* A valid BR/EDR PSM for the control channel: odd, its upper byte even, 0x1001 or above. */
int forward_psm_valid(long long psm);

/* ---- the daemon ---- */

int forward_start(void);
/*
 * The box, in a console's session: where a control channel from PEER stands that logs in as USER.
 * Its login counts for the console of the same client too. FWD_NONE; FWD_PENDING (one is logging in); FWD_TOKEN (one
 * is logged in, and has a token for its console that nobody used yet); FWD_IN (logged in, with no
 * token to wait for: a client from before 0.7.2, or the token is spent).
 */
enum { FWD_NONE, FWD_REFUSED, FWD_PENDING, FWD_TOKEN, FWD_IN };
int forward_login_state(const char *peer, const char *user);
/*
 * The console of the client whose control channel logged in as USER: TOKEN is what the box gave
 * that channel ("token ..."), which only that client's process has. 1 once; the token is spent.
 */
int forward_token_use(const char *peer, const char *user, const char *token);
#define FORWARD_TOKEN_MS	5000	/* how long a console waits for its client to present the token */
/* How long the console waits: for the control channel's first line, when the client said its
 * forwards are coming (forward=1); and for its login, which the box gives LOGIN_MS (120 s). */
#define FORWARD_EXPECT_MS	10000
#define FORWARD_LOGIN_WAIT_MS	130000
void forward_stop(void);
void forward_reload(const struct options *old, say_fn say, void *ud);
void forward_status(say_fn say, void *ud);

/* ---- the client: btconsole -L ---- */

struct forward_spec {
	int local, remote;	/* ports */
	int udp;
};

/* LOCAL:REMOTE, LOCAL:REMOTE/udp, or PORT for both: 0, or -1. */
int forward_parse(const char *s, struct forward_spec *f);
/* -R BOX:LOCAL or PORT for both, TCP, BOX 1024 and up: 0, or -1. remote is the box's port. */
int forward_parse_reverse(const char *s, struct forward_spec *f);
/* What -R asks the box for, once the control channel is up (before forward_connect). */
void forward_reverse(const struct forward_spec *f, int n);
/* The BT_SECURITY_* level its channels ask for: MEDIUM unless this is called. */
void forward_security(int level);

/*
 * Listen on 127.0.0.1 for each of the N specs; a LOCAL of 0 becomes the port the kernel picked.
 * 0, or the exit status (it said why).
 */
int forward_listen(struct forward_spec *f, int n);
/*
 * Open the control channel to the box at ADDRESS, L2CAP PSM psm, from adapter SRC (an address;
 * NULL: the kernel picks), in the event loop (ev.h), to carry what the listeners take in. LE: 0
 * over classic; 1 over LE, ADDRESS a public address, 2 a random one (and psm an LE one). CONSOLE:
 * next to a console session, whose loop runs the event loop: messages end in CR LF, and losing the
 * box ends the forwards, not the process. 0, or the exit status.
 */
int forward_connect(const char *address, int le, const char *name, const char *src, unsigned psm, int console);
/*
 * Before forward_connect: log in on the control channel (the box asks it, since 0.7) as USER
 * (NULL: the local name; EXPLICIT: named by -l, USER@ or the hosts file), with IDENTITY's key
 * first (NULL: none), at the box with these addresses (classic, LE; "": not known). The ports are asked for once
 * logged in; a box before 0.7 is used as before.
 */
void forward_login(const char *user, int explicit, const char *identity, const char *classic, const char *le);
/*
 * Beside a console, before it takes the terminal: run until the login is done (a password asked
 * on the terminal, if no key works), at most MS, reading the console IO meanwhile
 * (console_prefetch()). 0: logged in (or no login); -1: not.
 */
struct console_io;
int forward_login_wait(long long ms, const struct console_io *io);
/* The token the box gave the login (a box from 0.7.2), for this client's console to present; or NULL. */
const char *forward_token(void);
/* btconsole -N, before forward_connect: where to try once if the control channel never comes up there (the
 * other transport). Arguments as forward_connect's. */
void forward_fallback(const char *address, int le, const char *src, unsigned psm);
/* Say what each listener forwards, on stderr; PORTS_TO_STDOUT: each local port on stdout too. */
void forward_announce(int ports_to_stdout);

/* btconsole -N, after forward_listen and forward_connect: run until killed or until the control
 * channel closes (the ports go to stdout once it's up); the exit status. */
int forward_run(void);

#endif
