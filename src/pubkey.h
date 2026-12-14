/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Is a key one of the user's, as sshd would say (pubkey.c)? */
#ifndef BTCONSOLE_PUBKEY_H
#define BTCONSOLE_PUBKEY_H

#include <sys/types.h>

#include "sshkey.h"

/*
 * K in USER's authorized_keys files: 1, with the line's options in O and "FILE:LINE" in WHERE;
 * 0: not, WHY says why (a file skipped for its modes, a line skipped for its options, or none).
 */
int pubkey_authorized(const char *user, const struct sshkey *k, struct authkey_opts *o, char *where, size_t wlen,
		      char *why, size_t ylen);

/*
 * One file, for a user UID whose home is HOME (the directories up to it are checked; NULL: only
 * the one the file is in): 1 (O, WHERE), 0: no file or not in it, -1: skipped (WHY).
 */
int pubkey_file(const char *path, uid_t uid, const char *home, const struct sshkey *k, struct authkey_opts *o,
		char *where, size_t wlen, char *why, size_t ylen);

#endif
