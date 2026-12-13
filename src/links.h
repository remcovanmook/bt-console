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
/*
 * Take a device off the kernel's list of LE devices to connect to when they advertise
 * (bluetoothd's auto-connect); nothing if it was never seen over LE.
 */
void links_no_autoconnect(const char *addr);

/*
 * Ask each selected adapter's kernel for opt.le_int_min..le_int_max as its LE connection interval
 * (mgmt's default system configuration): a device that connects with one outside it is asked for
 * one inside it. Done for each adapter as it appears; this is for a reload. Nothing for 0.
 */
void links_le_interval(void);

#endif
