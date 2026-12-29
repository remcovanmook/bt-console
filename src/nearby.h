/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * An LE scan where no bluetoothd runs (nearby.c): through btconsole serve if it is running, or
 * through btshare as one of the programs on the adapter.
 */
#ifndef BTCONSOLE_NEARBY_H
#define BTCONSOLE_NEARBY_H

#include <stddef.h>
#include <stdint.h>

#include "ble.h"

/* A device that was heard: DATA is its advertisement (or scan response), as it was on air. 1: stop. */
typedef int (*nearby_fn)(void *ud, const char *address, int random, int rssi, const uint8_t *data, size_t len);

/*
 * Scan for SECONDS, or until FOUND says stop. ADAPTER: hciN, an address, or NULL for the one
 * btconsole serve uses, else the first. FROM gets the address of the adapter that scanned.
 * 0, or -1: it said why.
 */
int nearby_scan(const char *adapter, int seconds, nearby_fn found, void *ud, char from[18]);

/* What an advertisement says into *D: the name (cleaned for a terminal), and the profile its services are of. */
void nearby_read(const uint8_t *data, size_t len, struct ble_dev *d);

/*
 * One line of btconsole serve's answer to "scan": "found ADDRESS public|random RSSI HEX". Takes
 * LINE apart; DATA holds NEARBY_DATA bytes. 0, or -1 if it is no such line.
 */
#define NEARBY_DATA	255
int nearby_line(const char *line, char address[18], int *random, int *rssi, uint8_t *data, size_t *len);

#endif
