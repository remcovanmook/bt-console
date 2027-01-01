/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Which adapters: all, hciN, or an address (btconsole serve's --adapter, the client's -i). */
#ifndef BTCONSOLE_ADAPTER_H
#define BTCONSOLE_ADAPTER_H

#include <stdint.h>

#include "bt.h"

struct adapter_sel {
	const char *name;	/* as given, or NULL: all adapters */
	int by_addr;
	uint16_t index;		/* hciN */
	bdaddr_t addr;
};

/* hciN or an address; -1 if it's neither. */
int parse_adapter(const char *s, struct adapter_sel *a);
/* The address of adapter hciINDEX, or -1 if there's none. */
int index_address(uint16_t index, bdaddr_t *ba);
/* Is hciINDEX one that a selects? */
/* Has it LE privacy on (an address that changes)? 1, 0, or -1: it can't be asked. */
int adapter_privacy(uint16_t index);
/* Is it powered up? */
int adapter_powered(uint16_t index);
int adapter_selected(const struct adapter_sel *a, uint16_t index);

#endif
