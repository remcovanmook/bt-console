/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_ENROL_H
#define BTCONSOLE_ENROL_H

int enrol_required(void);
int enrol_check(const char *address);
int enrol_add(const char *address, const char *name);
int enrol_remove(const char *address);
int enrol_session(int sk, const char *peer);
int passkey_main(int argc, char **argv);

/* devices.c; weak, so that what links enrol.c needs no D-Bus */
int bonded_devices(char addrs[][18], char names[][128], int max) __attribute__((weak));

#endif
