/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_DEVICES_H
#define BTCONSOLE_DEVICES_H

#include <stddef.h>

int devices_main(int argc, char **argv);
int dbus_find_paired(const char *who, char address[18], char *name, size_t namelen);
int dbus_paired_adapters(const char *address, char adapters[][18], int max);
int dbus_print_paired(void);
int pairing_main(int argc, char **argv);

#endif
