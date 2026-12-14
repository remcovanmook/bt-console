/* SPDX-License-Identifier: GPL-2.0-or-later */
/* crypt(3) for the /etc/shadow formats btconsole checks itself: "$6$", "$5$", "$1$" (crypt.c). */
#ifndef BTCONSOLE_CRYPT_H
#define BTCONSOLE_CRYPT_H

#include <stddef.h>

#define CRYPT_MAX	128

/* The hash of KEY with SETTING's format, salt and rounds. 0, or -1 (errno EINVAL: another format). */
int crypt_any(const char *key, const char *setting, char *out, size_t outlen);

/* 1 if KEY matches HASH, 0 if not, -1 if HASH isn't one of these formats. Constant time in the compare. */
int crypt_check(const char *key, const char *hash);

#endif
