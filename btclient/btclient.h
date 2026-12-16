/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What btclient.c and own.c share. */
#ifndef BTCLIENT_H
#define BTCLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "../src/bt.h"

#ifndef BDADDR_LE_PUBLIC
#define BDADDR_BREDR		0x00
#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02
#endif

/* ---- btclient.c ---- */

int write_full(int fd, const void *buf, size_t len);
/* The strings, one after another, on stderr; the last argument is NULL. */
void say(const char *s, ...);
/* V in decimal at P; the length. */
size_t put_num(char *p, unsigned v);
/* AA:BB:CC:DD:EE:FF at P, from the six bytes as they are on the air; where it ends. No NUL. */
char *put_addr(char *p, const uint8_t a[6]);
/* A hex digit's value, or -1. */
int hex(char c);
/* AA:BB:CC:DD:EE:FF (or with dashes); 0 or -1. */
int parse_addr(const char *s, bdaddr_t *ba);
/* Adapter hciINDEX: is it there, and its address. 0, or -1. */
int own_adapter(int index, bdaddr_t *addr);

/* ---- own.c: the controller, where nothing else on this machine looks after it ---- */

#define DEFAULT_STORE	"/var/lib/btclient"
#define BLUEZ_STORE	"/var/lib/bluetooth"	/* bluetoothd's keys: read, never written */

enum {
	OWN_OURS,	/* set up here: the stored keys loaded, powered on */
	OWN_THEIRS,	/* bluetoothd or btconsole serve has it: nothing was touched */
	OWN_NOT_ROOT,	/* no access to the management socket: nothing was touched */
	OWN_FAILED,	/* said why */
};

/* Take adapter hciINDEX in hand if nobody has it; the keys are under STORE, as bluetoothd keeps them. */
int own_setup(int index, const char *store);
/*
 * After own_setup() said OWN_OURS: the keys the kernel got for PEER from us (the store, or own_pair()),
 * OWN_KEY_* bits; 0: none. A link on a bearer without one would be paired for on the spot, with
 * whatever answers.
 */
#define OWN_KEY_CLASSIC	1
#define OWN_KEY_LE	2
int own_knows(const bdaddr_t *peer);
/* After own_setup() said OWN_OURS: pair with PEER (TYPE: BDADDR_*) and keep the keys. 0, or -1 (said why). */
int own_pair(const bdaddr_t *peer, int type);
/*
 * After own_setup() said OWN_OURS: scan for btconsole boxes for a few seconds. With NAME NULL,
 * list them on stdout (0). Else find the box with that name, or with a part of it that only one
 * box has: 0 and its address and address type, or -1 (said why).
 */
int own_scan(const char *name, bdaddr_t *addr, int *type);

#endif
