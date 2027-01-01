/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_DEVICES_H
#define BTCONSOLE_DEVICES_H

#include <stddef.h>

int devices_main(int argc, char **argv);
int dbus_find_paired(const char *who, char address[18], char *name, size_t namelen);
int dbus_paired_adapters(const char *address, char adapters[][18], int max);
int dbus_print_paired(void);
/* bluetoothd's RemoveDevice for ADDRESS on the adapter with address LOCAL: 0, or -1. */
int dbus_remove(const char *address, const char *local);
/* Is bluetoothd absent (org.bluez has no owner on the system bus, or there is no bus)? */
int no_bluetoothd(void);
/* The daemon's answer to "devices" (control.c), without bluetoothd: the devices in the key files. */
void devices_say(void (*say)(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3))), void *ud);
int pairing_main(int argc, char **argv);

#endif
