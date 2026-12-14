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
int forward_psm_valid(long psm);

/* ---- the daemon ---- */

int forward_start(void);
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
/* btconsole -N, before forward_connect: where to try once if the control channel never comes up there (the
 * other transport). Arguments as forward_connect's. */
void forward_fallback(const char *address, int le, const char *src, unsigned psm);
/* Say what each listener forwards, on stderr; PORTS_TO_STDOUT: each local port on stdout too. */
void forward_announce(int ports_to_stdout);

/* btconsole -N, after forward_listen and forward_connect: run until killed or until the control
 * channel closes (the ports go to stdout once it's up); the exit status. */
int forward_run(void);

#endif
