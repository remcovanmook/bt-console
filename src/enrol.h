/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_ENROL_H
#define BTCONSOLE_ENROL_H

int enrol_required(void);
int enrol_check(const char *address);
int enrol_add(const char *address, const char *name);
int enrol_remove(const char *address);
int enrol_session(int sk, const char *peer);
int passkey_main(int argc, char **argv);

/*
 * Wrong secrets, counted by device where a session asks for one itself (the passkey, a console
 * password): a session is a process of its own and a device may open one after another, so the
 * count is kept in a file. KIND: "passkey" or "password". From the third wrong one the device
 * waits, 30 s and then twice as long each time, to ten minutes; a right one, or a quarter of an
 * hour without a wrong one, and the count is gone.
 */
/* PEER: the device's address, or "@NAME" for all that have the given key NAME for any client */
long tries_wait(const char *kind, const char *peer);	/* seconds still to wait; 0: none */
/* A wrong one, for USER ("-": nobody in particular). 0, or -1 with errno: the count can't be kept. */
int tries_wrong(const char *kind, const char *peer, const char *user);
/* A right one, by USER: the count goes if the wrong ones were all for that user. */
void tries_right(const char *kind, const char *peer, const char *user);

/* devices.c; weak, so that what links enrol.c needs no D-Bus */
int bonded_devices(char addrs[][18], char names[][128], int max) __attribute__((weak));

#endif
