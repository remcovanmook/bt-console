/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The box's password check, for the forwarding login (passwd.c). */
#ifndef BTCONSOLE_PASSWD_H
#define BTCONSOLE_PASSWD_H

#include <stddef.h>
#include <sys/types.h>

#define SHADOW_FILE		"/etc/shadow"
#define PASSWD_FAIL_DELAY	3	/* seconds, after a wrong password */

/*
 * Is USER's account usable, as SHADOW says? FOR_PASSWORD: to log in with its password (which must
 * be set, and not have expired); else with a key. 1 (and, for a password, its hash in HASH);
 * 0: no, WHY says why; -1: SHADOW can't be read.
 */
int passwd_account(const char *shadow, const char *user, int for_password, char *hash, size_t hlen, char *why,
		   size_t len);

/* PW against SHADOW's hash for USER, by crypt.c: 1, 0 (WHY), -1 (can't check: WHY). */
int passwd_shadow_check(const char *shadow, const char *user, const char *pw, char *why, size_t len);

/* PW for USER, by unix_chkpwd if there is one, else /etc/shadow: 1, 0 (WHY), -1 (WHY). Blocks. */
int passwd_check(const char *user, const char *pw, char *why, size_t len);

/*
 * The same in a child process, for the event loop: what it says comes on *FD, once, as one byte
 * ('1' yes, '0' no, '-' can't check) and then why; a "no" comes PASSWD_FAIL_DELAY seconds late.
 * The child's pid, or -1.
 */
pid_t passwd_check_async(const char *user, const char *pw, int *fd);

#endif
