/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A BLE serial adapter's GATT layout: the table itself is ble-profiles.inc. Apart from ble.h so
 * that the Windows client (windows/bleconsole.c) can use the same table.
 */
#ifndef BTCONSOLE_BLE_PROFILES_H
#define BTCONSOLE_BLE_PROFILES_H

struct ble_profile {
	const char *name;	/* for --profile and the hosts file */
	const char *service;
	const char *write;	/* what we send goes here */
	const char *notify;	/* what the far end sends arrives here */
	unsigned flags;
	const char *what;
};

#define BLE_TELNET	1	/* the stream is Telnet with RFC 2217 (telnet.c), not plain bytes */
#define BLE_WRITE_RSP	2	/* write with a response, even where the device takes writes without */
#define BLE_CHUNK_20	4	/* at most 20 bytes a write, whatever MTU was agreed */

#endif
