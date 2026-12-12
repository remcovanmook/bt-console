/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Port forwarding (forward.c): btconsole -L on a laptop reaches ports on the box's localhost, as
 * the access list's forward= allows (docs/FORWARDING.md). A control channel on a fixed PSM (or
 * RFCOMM channel); each forwarded connection on a data channel the box opens for it.
 */
#ifndef BTCONSOLE_FORWARD_H
#define BTCONSOLE_FORWARD_H

#include "daemon.h"

#define DEFAULT_FORWARD_PSM	0x1001
#define DEFAULT_FORWARD_CHANNEL	23	/* RFCOMM, for the macOS and Windows clients */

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

/*
 * Listen on 127.0.0.1 for each of the N specs, and carry what comes in to the box at ADDRESS, its
 * control channel on L2CAP PSM psm, from adapter SRC (an address; NULL: the kernel picks). Runs
 * until killed, or until the control channel closes; the exit status if it can't start.
 */
int forward_client(const char *address, const char *name, const char *src, unsigned psm,
		   const struct forward_spec *f, int n);

#endif
