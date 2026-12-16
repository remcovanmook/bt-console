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
/* A hex digit's value, or -1. */
int hex(char c);
/* AA:BB:CC:DD:EE:FF (or with dashes); 0 or -1. */
int parse_addr(const char *s, bdaddr_t *ba);
/* Adapter hciINDEX: is it there, and its address. 0, or -1. */
int own_adapter(int index, bdaddr_t *addr);

/* ---- own.c: the controller, where nothing else on this machine looks after it ---- */

#define DEFAULT_STORE	"/var/lib/bluetooth"

enum {
	OWN_OURS,	/* set up here: the stored keys loaded, powered on */
	OWN_THEIRS,	/* bluetoothd or btconsole serve has it: nothing was touched */
	OWN_NOT_ROOT,	/* no access to the management socket: nothing was touched */
	OWN_FAILED,	/* said why */
};

/* Take adapter hciINDEX in hand if nobody has it; the keys are under STORE, as bluetoothd keeps them. */
int own_setup(int index, const char *store);
/* After own_setup() said OWN_OURS: pair with PEER (TYPE: BDADDR_*) and keep the keys. 0, or -1 (said why). */
int own_pair(const bdaddr_t *peer, int type);

#endif
