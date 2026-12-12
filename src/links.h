/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The kernel's links, for the peer table (links.c). */
#ifndef BTCONSOLE_LINKS_H
#define BTCONSOLE_LINKS_H

#include "peers.h"

/* Follow the kernel's links on the selected adapters; 0, or -1 without CAP_NET_ADMIN. */
int links_start(void);
void links_stop(void);
/* Disconnect a device's link (peers_env.disconnect). */
void links_disconnect(int index, const char *addr, enum bearer b);

#endif
