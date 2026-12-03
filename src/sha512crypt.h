/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_SHA512CRYPT_H
#define BTCONSOLE_SHA512CRYPT_H

#include <stddef.h>

/* "$6$rounds=999999999$" + 16 salt + "$" + 86 hash + NUL, with room to spare */
#define SHA512_CRYPT_MAX	128

/* crypt(3) for "$6$[rounds=N$]salt[$...]" settings. 0, or -1 (errno: EINVAL for another format). */
int sha512_crypt(const char *key, const char *setting, char *out, size_t outlen);

/* A new hash with a random 16-character salt. */
int sha512_crypt_new(const char *key, unsigned long rounds, char *out, size_t outlen);

/* 1 if KEY matches HASH, 0 if not, -1 if HASH isn't a "$6$" hash. Constant time in the compare. */
int sha512_crypt_check(const char *key, const char *hash);

#endif
