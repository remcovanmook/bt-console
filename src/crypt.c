// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The /etc/shadow formats besides "$6$" (sha512crypt.c): "$5$", SHA-256-crypt (Drepper's
 * "Unix crypt using SHA-256 and SHA-512"), and "$1$", MD5-crypt (FreeBSD's, as glibc, musl and
 * busybox make it; OpenWrt's older default). For the forwarding login's password (passwd.c) where
 * PAM's unix_chkpwd isn't there; self-contained, as the static builds have no libcrypt.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypt.h"
#include "sha256.h"
#include "sha512crypt.h"

static const char b64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char *b64_24(char *o, unsigned b2, unsigned b1, unsigned b0, int n)
{
	unsigned w = b2 << 16 | b1 << 8 | b0;

	while (n--) {
		*o++ = b64[w & 0x3f];
		w >>= 6;
	}
	return o;
}

/* ---- SHA-256-crypt ---- */

#define ROUNDS_DEFAULT	5000
#define ROUNDS_MIN	1000
#define ROUNDS_MAX	999999999
#define SHA_SALT_MAX	16

static int sha256_crypt(const char *key, const char *setting, char *out, size_t outlen)
{
	static const uint8_t order[10][3] = {
		{ 0, 10, 20 }, { 21, 1, 11 }, { 12, 22, 2 }, { 3, 13, 23 }, { 24, 4, 14 },
		{ 15, 25, 5 }, { 6, 16, 26 }, { 27, 7, 17 }, { 18, 28, 8 }, { 9, 19, 29 },
	};
	struct sha256 c;
	uint8_t a[32], b[32], dp[32], ds[32], *p_seq, s_seq[SHA_SALT_MAX];
	const char *salt = setting + 3;
	size_t klen = strlen(key), slen, i;
	unsigned long rounds = ROUNDS_DEFAULT;
	int custom = 0, len;
	char *o;

	if (!strncmp(salt, "rounds=", 7)) {
		char *end;

		rounds = strtoul(salt + 7, &end, 10);
		if (end == salt + 7 || *end != '$') {
			errno = EINVAL;
			return -1;
		}
		rounds = rounds < ROUNDS_MIN ? ROUNDS_MIN : rounds > ROUNDS_MAX ? ROUNDS_MAX : rounds;
		custom = 1;
		salt = end + 1;
	}
	for (slen = 0; slen < SHA_SALT_MAX && salt[slen] && salt[slen] != '$'; slen++)
		;
	p_seq = malloc(klen + 1);
	if (!p_seq)
		return -1;

	sha256_init(&c);
	sha256_update(&c, key, klen);
	sha256_update(&c, salt, slen);
	sha256_update(&c, key, klen);
	sha256_final(&c, b);

	sha256_init(&c);
	sha256_update(&c, key, klen);
	sha256_update(&c, salt, slen);
	for (i = klen; i > 32; i -= 32)
		sha256_update(&c, b, 32);
	sha256_update(&c, b, i);
	for (i = klen; i > 0; i >>= 1)
		if (i & 1)
			sha256_update(&c, b, 32);
		else
			sha256_update(&c, key, klen);
	sha256_final(&c, a);

	sha256_init(&c);
	for (i = 0; i < klen; i++)
		sha256_update(&c, key, klen);
	sha256_final(&c, dp);
	for (i = 0; i < klen; i++)
		p_seq[i] = dp[i % 32];

	sha256_init(&c);
	for (i = 0; i < 16u + a[0]; i++)
		sha256_update(&c, salt, slen);
	sha256_final(&c, ds);
	memcpy(s_seq, ds, slen);

	for (i = 0; i < rounds; i++) {
		sha256_init(&c);
		if (i & 1)
			sha256_update(&c, p_seq, klen);
		else
			sha256_update(&c, a, 32);
		if (i % 3)
			sha256_update(&c, s_seq, slen);
		if (i % 7)
			sha256_update(&c, p_seq, klen);
		if (i & 1)
			sha256_update(&c, a, 32);
		else
			sha256_update(&c, p_seq, klen);
		sha256_final(&c, a);
	}

	len = custom ? snprintf(out, outlen, "$5$rounds=%lu$%.*s$", rounds, (int)slen, salt)
		     : snprintf(out, outlen, "$5$%.*s$", (int)slen, salt);
	if (len < 0 || (size_t)len + 43 + 1 > outlen) {
		errno = ERANGE;
		len = -1;
	} else {
		o = out + len;
		for (i = 0; i < 10; i++)
			o = b64_24(o, a[order[i][0]], a[order[i][1]], a[order[i][2]], 4);
		o = b64_24(o, 0, a[31], a[30], 3);
		*o = 0;
		len = 0;
	}
	explicit_bzero(a, sizeof(a));
	explicit_bzero(b, sizeof(b));
	explicit_bzero(dp, sizeof(dp));
	explicit_bzero(ds, sizeof(ds));
	explicit_bzero(s_seq, sizeof(s_seq));
	explicit_bzero(p_seq, klen);
	free(p_seq);
	return len;
}

/* ---- MD5 (RFC 1321) and MD5-crypt ---- */

struct md5 {
	uint32_t h[4];
	uint64_t len;
	uint8_t buf[64];
	size_t nbuf;
};

static const uint32_t md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const uint8_t md5_r[64] = {
	7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
	5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
	6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static void md5_block(struct md5 *c, const uint8_t *p)
{
	uint32_t w[16], a = c->h[0], b = c->h[1], d = c->h[3], cc = c->h[2], f, t;
	int i, g;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 |
		       (uint32_t)p[4 * i + 3] << 24;
	for (i = 0; i < 64; i++) {
		if (i < 16) {
			f = (b & cc) | (~b & d);
			g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & cc);
			g = (5 * i + 1) % 16;
		} else if (i < 48) {
			f = b ^ cc ^ d;
			g = (3 * i + 5) % 16;
		} else {
			f = cc ^ (b | ~d);
			g = (7 * i) % 16;
		}
		t = d;
		d = cc;
		cc = b;
		f = a + f + md5_k[i] + w[g];
		b = b + ((f << md5_r[i]) | (f >> (32 - md5_r[i])));
		a = t;
	}
	c->h[0] += a;
	c->h[1] += b;
	c->h[2] += cc;
	c->h[3] += d;
}

static void md5_init(struct md5 *c)
{
	c->h[0] = 0x67452301;
	c->h[1] = 0xefcdab89;
	c->h[2] = 0x98badcfe;
	c->h[3] = 0x10325476;
	c->len = c->nbuf = 0;
}

static void md5_update(struct md5 *c, const void *data, size_t n)
{
	const uint8_t *p = data;

	c->len += n;
	while (n) {
		size_t k = 64 - c->nbuf < n ? 64 - c->nbuf : n;

		memcpy(c->buf + c->nbuf, p, k);
		c->nbuf += k;
		p += k;
		n -= k;
		if (c->nbuf == 64) {
			md5_block(c, c->buf);
			c->nbuf = 0;
		}
	}
}

static void md5_final(struct md5 *c, uint8_t out[16])
{
	uint64_t bits = c->len * 8;
	uint8_t pad = 0x80, z = 0, l[8];
	int i;

	md5_update(c, &pad, 1);
	while (c->nbuf != 56)
		md5_update(c, &z, 1);
	for (i = 0; i < 8; i++)
		l[i] = (uint8_t)(bits >> (8 * i));
	md5_update(c, l, 8);
	for (i = 0; i < 16; i++)
		out[i] = (uint8_t)(c->h[i / 4] >> (8 * (i % 4)));
}

#define MD5_SALT_MAX	8

static int md5_crypt(const char *key, const char *setting, char *out, size_t outlen)
{
	const char *salt = setting + 3;
	size_t klen = strlen(key), slen, i;
	uint8_t f[16];
	struct md5 c;
	char *o;
	int len;

	for (slen = 0; slen < MD5_SALT_MAX && salt[slen] && salt[slen] != '$'; slen++)
		;
	md5_init(&c);
	md5_update(&c, key, klen);
	md5_update(&c, salt, slen);
	md5_update(&c, key, klen);
	md5_final(&c, f);

	md5_init(&c);
	md5_update(&c, key, klen);
	md5_update(&c, "$1$", 3);
	md5_update(&c, salt, slen);
	for (i = klen; i > 0; i -= i > 16 ? 16 : i)
		md5_update(&c, f, i > 16 ? 16 : i);
	memset(f, 0, sizeof(f));
	for (i = klen; i; i >>= 1)
		md5_update(&c, i & 1 ? (const void *)f : (const void *)key, 1);
	md5_final(&c, f);

	for (i = 0; i < 1000; i++) {
		md5_init(&c);
		if (i & 1)
			md5_update(&c, key, klen);
		else
			md5_update(&c, f, 16);
		if (i % 3)
			md5_update(&c, salt, slen);
		if (i % 7)
			md5_update(&c, key, klen);
		if (i & 1)
			md5_update(&c, f, 16);
		else
			md5_update(&c, key, klen);
		md5_final(&c, f);
	}

	len = snprintf(out, outlen, "$1$%.*s$", (int)slen, salt);
	if (len < 0 || (size_t)len + 22 + 1 > outlen) {
		errno = ERANGE;
		explicit_bzero(f, sizeof(f));
		return -1;
	}
	o = out + len;
	o = b64_24(o, f[0], f[6], f[12], 4);
	o = b64_24(o, f[1], f[7], f[13], 4);
	o = b64_24(o, f[2], f[8], f[14], 4);
	o = b64_24(o, f[3], f[9], f[15], 4);
	o = b64_24(o, f[4], f[10], f[5], 4);
	o = b64_24(o, 0, 0, f[11], 2);
	*o = 0;
	explicit_bzero(f, sizeof(f));
	return 0;
}

int crypt_any(const char *key, const char *setting, char *out, size_t outlen)
{
	if (!strncmp(setting, "$6$", 3))
		return sha512_crypt(key, setting, out, outlen);
	if (!strncmp(setting, "$5$", 3))
		return sha256_crypt(key, setting, out, outlen);
	if (!strncmp(setting, "$1$", 3))
		return md5_crypt(key, setting, out, outlen);
	errno = EINVAL;
	return -1;
}

int crypt_check(const char *key, const char *hash)
{
	char out[CRYPT_MAX];
	size_t i, n = strlen(hash);
	unsigned diff = 0;

	if (crypt_any(key, hash, out, sizeof(out)) < 0)
		return -1;
	if (strlen(out) != n)
		diff = 1;
	else
		for (i = 0; i < n; i++)
			diff |= (unsigned char)out[i] ^ (unsigned char)hash[i];
	explicit_bzero(out, sizeof(out));
	return diff ? 0 : 1;
}
