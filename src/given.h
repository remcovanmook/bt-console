/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The daemon and the keys it was given (docs/LINK-KEYS.md; the files are givenkeys.c's): it puts a key
 * for one device in place, takes it away when its file is gone, and makes a key for any client's
 * device when that connects. On the share and own backends; under bluetoothd it only says what is missing.
 */
#ifndef BTCONSOLE_GIVEN_H
#define BTCONSOLE_GIVEN_H

#include "daemon.h"

/* Once the backend is there, and before the listeners. */
void given_start(void);
/* The keys' directory again: SAY gets a line for each change. How many there were. */
int given_reload(say_fn say, void *ud);
/* A line for each key: "key NAME for=ADDRESS|any state=ok", or state= and what is wrong. */
void given_say(say_fn say, void *ud);

/* From links.c: a device connected over LE (TYPE: the kernel's address type), or its link ended. */
void given_link_up(const char *addr, int type);
void given_link_down(const char *addr);

/*
 * A device that connected with nothing but a key made from the one for any client: its link has to be
 * encrypted, which says that it has the secret. 1: it is, and the key is stored now, as a pairing's;
 * 0: it isn't, so the device is a stranger; -1: not such a device.
 */
int given_admit(const char *addr);
/* Such a device that hasn't shown yet that it has the key? */
int given_waiting(const char *addr);
/* Pairing mode opens: those devices' keys go, so that they can pair. */
void given_make_way(void);

/* End the links of every device that has the key NAME: how many. */
int given_drop(const char *name);

#endif
