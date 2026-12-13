/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * btconsole for Windows, Bluetooth LE (gatt.c): a serial service over Windows' GATT functions for
 * desktop programs (BluetoothGATT*), which reach only the devices Windows has added. One
 * connection at a time.
 */
#ifndef WIN_GATT_H
#define WIN_GATT_H

#include <windows.h>
#include <stddef.h>
#include <stdio.h>

/* A Bluetooth LE device Windows knows. */
struct ledev {
	char address[18];	/* AA:BB:CC:DD:EE:FF */
	char hex[13];		/* aabbccddeeff, as it appears in device paths */
	char name[256];
	char path[512];
	DWORD inst;		/* its device node */
};

/* What to look for, from the options. */
struct gatt_want {
	const char *profile;	/* a profile's name, or NULL: found by the device's services */
	GUID service, write, notify;
	int custom;		/* service, write and notify were given */
	int raw;		/* Airconsole: no Telnet */
	int encrypt;		/* ask for an encrypted link */
	int pace_ms;		/* wait after each packet sent */
	long baud;		/* Airconsole: the serial line's speed */
};

extern int gatt_verbose;

/* The LE devices Windows knows, up to MAX; -1 if it can't say. */
int gatt_devices(struct ledev *out, int max);
/* 1 connected, 0 not, -1 Windows doesn't say. */
int gatt_connected(const struct ledev *dev);
/* The name of the first profile whose service DEV has, or NULL. */
const char *gatt_device_profile(const struct ledev *dev);

int gatt_profile_exists(const char *name);
void gatt_print_profiles(FILE *f);
/* 4 or 8 hex digits for a Bluetooth SIG UUID, or the long form; 0 or -1. */
int gatt_parse_uuid(const char *s, GUID *out);

/*
 * Find the serial service on DEV (SAVED: the hosts file's profile, used when WANT names none) and
 * subscribe, which is what makes Windows connect. 0, or -1 having said why.
 */
int gatt_open(const struct ledev *dev, const struct gatt_want *want, const char *saved);
/* The profile gatt_open used: a profile's name, "custom" or "guessed". */
const char *gatt_profile(void);
int gatt_send(const void *buf, size_t n);
/* Bytes that arrived, up to LEN; waits up to MS for the first. */
size_t gatt_receive(void *buf, size_t len, DWORD ms);
/* Close the service (for wincon's hangup: the process ends after). */
void gatt_hangup(void);
/* Done with this connection, to open another. */
void gatt_close(void);

#endif
