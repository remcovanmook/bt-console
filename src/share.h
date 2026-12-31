/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The share backend (share.c): the daemon as one of the programs on an adapter shared through btshare. */
#ifndef BTCONSOLE_SHARE_H
#define BTCONSOLE_SHARE_H

#include "daemon.h"

int share_start(void);
void share_stop(void);
void share_reload(void);
void share_status(say_fn say, void *ud);
/* Pairing mode, as the own backend's. */
int share_pair_open(unsigned secs, int ble, char *why, size_t len);
void share_pair_stop(void);
long long share_pair_left(void);
int share_remove(const char *peer);
/* Has PEER a key here: a long-term key (le), or a link key? And where its key file is. */
int share_has_keys(const char *peer, int le);
/* May it in as a paired device: it has a key, and one that this daemon's pairing mode let in. */
int share_bonded(const char *peer, int le);
const char *share_storage(const char *peer);
/*
 * An LE key that PEER was given (given.c): in btshare's directory (STORE), or until it is taken back (LE NULL)
 * or the daemon ends. 0, or -1 and why.
 */
int share_set_key(const char *peer, int is_static, const uint8_t *le, int store, char *why, size_t len);
/* The same from a program that isn't the daemon, where none runs: joins ADAPTER, stores, and leaves. LE NULL: the key goes. */
int share_store_alone(const char *adapter, const char *peer, int is_static, const uint8_t le[16], char *why, size_t len);
/* The console's advertisement, GATT service and Serial Port record. */
void share_advertise(void);
void share_service_on(unsigned with_psm);
void share_service_off(const char *why);
int share_service_is_on(void);
void share_record(unsigned channel);
int share_record_is_on(void);
/* From links.c and the peer table. */
void share_link_up(const char *addr, enum bearer b, int type);
void share_link_down(const char *addr, enum bearer b);
void share_name(const char *addr, const char *name);
void share_disconnect(int index, const char *addr, enum bearer b);
/*
 * An LE scan for a client of the control socket: FOUND gets each device heard, until the scan is
 * stopped, and again every second or so. GONE, when the adapter goes away or is switched off
 * meanwhile (it may stop the scan). ADAPTER: the one it wants (hciN or an address; NULL: any).
 * NULL and why if it can't.
 */
struct bts_item;
struct bts_found;
struct bts_item *share_scan_start(const char *adapter, void (*found)(struct bts_item *item, const struct bts_found *f, void *ud),
				  void (*gone)(void *ud), void *ud, char *why, size_t len);
void share_scan_stop(struct bts_item *scan);

#endif
