// SPDX-License-Identifier: GPL-2.0-or-later
/* btconsole -L for Windows (forward.c): port forwarding over RFCOMM. */
#ifndef WIN_FORWARD_H
#define WIN_FORWARD_H

#include <winsock2.h>
#include <ws2bth.h>

#include "wincon.h"

#define DEFAULT_FORWARD_CHANNEL 23	/* btconsole serve --forward-channel */
#define FWD_MAX_SPECS 16

struct fwd_spec {
	int local, remote, udp;
};

struct fwd_listener {
	struct fwd_spec spec;
	SOCKET sock;
};

/* LOCAL:REMOTE, LOCAL:REMOTE/udp (or /tcp), or PORT for both (LOCAL 0: the system picks): 0, or -1. */
int fwd_parse(const char *s, struct fwd_spec *f);

/* -R BOX:LOCAL (or /tcp), or PORT for both, BOX 1024 and up; f->remote is the box's port: 0, or -1. */
int fwd_parse_reverse(const char *s, struct fwd_spec *f);

/* What -R asks the box for, once the control channel is up (call before fwd_start). */
void fwd_reverse(const struct fwd_spec *f, int n);

/* Listen on 127.0.0.1 for each; a LOCAL of 0 becomes the port taken. 0, or 1 (said why). */
int fwd_listen(struct fwd_listener *ls, int n);

/* The forwards log in (docs/FORWARDING.md "Logging in") as USER (NULL: the local user's name; EXPLICIT:
 * given, not just that name), with IDENTITY's key first (NULL: none), at the box CLASSIC. Before fwd_start
 * or fwd_main: they log in first, a password asked on the console if no key works. */
void fwd_login(const char *user, int explicit, const char *identity, const char *classic);
/* The token the box gave the login (a box from 0.7.2), for this client's console to present; or NULL. */
const char *fwd_token(void);

/* The control channel to the box at ADDRESS, RFCOMM CHANNEL, and the listeners' threads. CONSOLE: beside a
 * console, which goes on when the forwards stop. 0, or 1 (said why). With -R, a control channel that can't
 * be opened ends btconsole with exit 1, console or not. */
int fwd_start(BTH_ADDR address, const char *name, int channel, int console);

/* "127.0.0.1:PORT -> NAME port REMOTE/PROTO" on stderr for each; with PORTS_TO_STDOUT the ports on stdout too. */
void fwd_announce(const char *name, int ports_to_stdout);

/* btconsole -N: fwd_listen, fwd_start and forward until the process ends; returns only on an error. */
int fwd_main(BTH_ADDR address, const char *name, int channel, struct fwd_listener *ls, int n);

#endif
