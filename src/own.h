/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The own backend (docs/DESIGN.md, "The two backends"): the daemon owns one controller through
 * the kernel's management socket. What its parts share: own.c (the controller,
 * keys, pairing), gattd.c (the GATT table and the ATT server), sdp.c (the SDP server).
 */
#ifndef BTCONSOLE_OWN_H
#define BTCONSOLE_OWN_H

#include <stdint.h>

#include "bt.h"
#include "daemon.h"

#define BDADDR_BREDR		0x00
#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02

/* ---- own.c ---- */

extern unsigned own_index;		/* hciN */
extern bdaddr_t own_addr;
extern char own_addr_str[18];
extern const char *own_name;		/* the adapter's name, bluetoothd's: its stored alias, or the host's */
extern unsigned own_class;		/* class of device */
extern int own_ll_privacy;

/* One value of a device's info file, or -1; set one. */
int own_info_get(const char *peer, const char *group, const char *key, char *out, size_t len);
/* An LE key that PEER was given (given.c): in its file (STORE), or until it is taken back (LE NULL). 0, or -1 and why. */
int own_set_key(const char *peer, int is_static, const uint8_t *le, int store, char *why, size_t len);
void own_info_set_num(const char *peer, const char *group, const char *key, unsigned long long v);
/* Are there keys for this device, from a classic pairing (type 0) or an LE one (1)? */
int own_has_keys(const char *peer, int type);
/* Advertise the service, or stop: after the service, the name or pairing mode changed. */
void own_advertise(void);

/* ---- gattd.c ---- */

void gatt_build(void);			/* GAP, GATT, Device Information */
int gatt_start(void);			/* the ATT channel on LE: 0, or -1 */
void gatt_stop(void);
/* The console's service (the Nordic UART Service), with the channel's PSM if psm: on or off. */
void gatt_service_on(unsigned psm);
void gatt_service_off(const char *why);
int gatt_service_is_on(void);
void gatt_status(say_fn say, void *ud);

/* ---- sdp.c ---- */

int sdp_start(void);			/* PSM 1: 0, or -1 */
void sdp_stop(void);
/* A record, (attribute id, value) pairs as a data element sequence: its handle, or 0. */
uint32_t sdp_add(const uint8_t *seq, size_t len);
void sdp_remove(uint32_t handle);

#endif
