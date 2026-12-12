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

/* LOCAL:REMOTE, LOCAL:REMOTE/udp (or /tcp), or PORT for both: 0, or -1. */
int fwd_parse(const char *s, struct fwd_spec *f);

/* Listen on 127.0.0.1 for each and forward until the process ends; returns only on an error. */
int fwd_main(BTH_ADDR address, const char *name, int channel, struct fwd_listener *ls, int n);

#endif
