// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SHA-512 (FIPS 180-4) and SHA-512-crypt, the "$6$" format of /etc/shadow (Ulrich Drepper's
 * "Unix crypt using SHA-256 and SHA-512", https://www.akkadia.org/drepper/SHA-crypt.txt).
 * Self-contained, so btconsole needs no libcrypt: musl and glibc's crypt() and libxcrypt
 * produce and accept the same strings.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

#include "sha512crypt.h"

/* ---- SHA-512 ---- */

struct sha512 {
	uint64_t h[8];
	uint64_t len;		/* bytes; inputs here are far below 2^61 */
	uint8_t buf[128];
	size_t used;
};

static const uint64_t K[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
	0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
	0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
	0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
	0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
	0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
	0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
	0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
	0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
	0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
	0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void sha512_block(struct sha512 *c, const uint8_t *p)
{
	uint64_t w[80], a, b, d, e, f, g, h, cc, t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint64_t)p[8 * i] << 56 | (uint64_t)p[8 * i + 1] << 48 | (uint64_t)p[8 * i + 2] << 40 |
		       (uint64_t)p[8 * i + 3] << 32 | (uint64_t)p[8 * i + 4] << 24 | (uint64_t)p[8 * i + 5] << 16 |
		       (uint64_t)p[8 * i + 6] << 8 | p[8 * i + 7];
	for (; i < 80; i++)
		w[i] = (ROR(w[i - 2], 19) ^ ROR(w[i - 2], 61) ^ (w[i - 2] >> 6)) + w[i - 7] +
		       (ROR(w[i - 15], 1) ^ ROR(w[i - 15], 8) ^ (w[i - 15] >> 7)) + w[i - 16];
	a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
	for (i = 0; i < 80; i++) {
		t1 = h + (ROR(e, 14) ^ ROR(e, 18) ^ ROR(e, 41)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
		t2 = (ROR(a, 28) ^ ROR(a, 34) ^ ROR(a, 39)) + ((a & b) ^ (a & cc) ^ (b & cc));
		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha512_init(struct sha512 *c)
{
	static const uint64_t iv[8] = {
		0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
		0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
	};

	memcpy(c->h, iv, sizeof(iv));
	c->len = 0;
	c->used = 0;
}

static void sha512_add(struct sha512 *c, const void *data, size_t n)
{
	const uint8_t *p = data;

	c->len += n;
	while (n) {
		size_t k = 128 - c->used < n ? 128 - c->used : n;

		memcpy(c->buf + c->used, p, k);
		c->used += k;
		p += k;
		n -= k;
		if (c->used == 128) {
			sha512_block(c, c->buf);
			c->used = 0;
		}
	}
}

static void sha512_done(struct sha512 *c, uint8_t out[64])
{
	uint64_t bits = c->len * 8;
	int i;

	c->buf[c->used++] = 0x80;
	if (c->used > 112) {
		memset(c->buf + c->used, 0, 128 - c->used);
		sha512_block(c, c->buf);
		c->used = 0;
	}
	memset(c->buf + c->used, 0, 120 - c->used);
	for (i = 0; i < 8; i++)
		c->buf[120 + i] = bits >> (56 - 8 * i);
	sha512_block(c, c->buf);
	for (i = 0; i < 64; i++)
		out[i] = c->h[i / 8] >> (56 - 8 * (i % 8));
	memset(c, 0, sizeof(*c));
}

/* ---- SHA-512-crypt ---- */

#define ROUNDS_DEFAULT	5000
#define ROUNDS_MIN	1000
#define ROUNDS_MAX	999999999
#define SALT_MAX	16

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

int sha512_crypt(const char *key, const char *setting, char *out, size_t outlen)
{
	static const uint8_t order[21][3] = {
		{ 0, 21, 42 }, { 22, 43, 1 }, { 44, 2, 23 }, { 3, 24, 45 }, { 25, 46, 4 },
		{ 47, 5, 26 }, { 6, 27, 48 }, { 28, 49, 7 }, { 50, 8, 29 }, { 9, 30, 51 },
		{ 31, 52, 10 }, { 53, 11, 32 }, { 12, 33, 54 }, { 34, 55, 13 }, { 56, 14, 35 },
		{ 15, 36, 57 }, { 37, 58, 16 }, { 59, 17, 38 }, { 18, 39, 60 }, { 40, 61, 19 },
		{ 62, 20, 41 },
	};
	struct sha512 c;
	uint8_t a[64], b[64], dp[64], ds[64], *p_seq, s_seq[SALT_MAX];
	const char *salt;
	size_t klen = strlen(key), slen, i;
	unsigned long rounds = ROUNDS_DEFAULT;
	int custom = 0, len;
	char *o;

	if (strncmp(setting, "$6$", 3)) {
		errno = EINVAL;
		return -1;
	}
	salt = setting + 3;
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
	for (slen = 0; slen < SALT_MAX && salt[slen] && salt[slen] != '$'; slen++)
		;
	p_seq = malloc(klen + 1);
	if (!p_seq)
		return -1;

	/* B = SHA512(key salt key) */
	sha512_init(&c);
	sha512_add(&c, key, klen);
	sha512_add(&c, salt, slen);
	sha512_add(&c, key, klen);
	sha512_done(&c, b);

	/* A = SHA512(key salt B-for-each-key-byte, then key or B per bit of the key length) */
	sha512_init(&c);
	sha512_add(&c, key, klen);
	sha512_add(&c, salt, slen);
	for (i = klen; i > 64; i -= 64)
		sha512_add(&c, b, 64);
	sha512_add(&c, b, i);
	for (i = klen; i > 0; i >>= 1)
		if (i & 1)
			sha512_add(&c, b, 64);
		else
			sha512_add(&c, key, klen);
	sha512_done(&c, a);

	/* P: SHA512(key repeated klen times), stretched to klen bytes */
	sha512_init(&c);
	for (i = 0; i < klen; i++)
		sha512_add(&c, key, klen);
	sha512_done(&c, dp);
	for (i = 0; i < klen; i++)
		p_seq[i] = dp[i % 64];

	/* S: SHA512(salt repeated 16 + A[0] times), its first slen bytes */
	sha512_init(&c);
	for (i = 0; i < 16u + a[0]; i++)
		sha512_add(&c, salt, slen);
	sha512_done(&c, ds);
	memcpy(s_seq, ds, slen);

	for (i = 0; i < rounds; i++) {
		sha512_init(&c);
		if (i & 1)
			sha512_add(&c, p_seq, klen);
		else
			sha512_add(&c, a, 64);
		if (i % 3)
			sha512_add(&c, s_seq, slen);
		if (i % 7)
			sha512_add(&c, p_seq, klen);
		if (i & 1)
			sha512_add(&c, a, 64);
		else
			sha512_add(&c, p_seq, klen);
		sha512_done(&c, a);
	}

	len = custom ? snprintf(out, outlen, "$6$rounds=%lu$%.*s$", rounds, (int)slen, salt)
		     : snprintf(out, outlen, "$6$%.*s$", (int)slen, salt);
	if (len < 0 || (size_t)len + 86 + 1 > outlen) {
		errno = ERANGE;
		len = -1;
	} else {
		o = out + len;
		for (i = 0; i < 21; i++)
			o = b64_24(o, a[order[i][0]], a[order[i][1]], a[order[i][2]], 4);
		o = b64_24(o, 0, 0, a[63], 2);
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

int sha512_crypt_new(const char *key, unsigned long rounds, char *out, size_t outlen)
{
	uint8_t r[SALT_MAX];
	char setting[64];
	int i, n;

	if (getrandom(r, sizeof(r), 0) != (ssize_t)sizeof(r))
		return -1;
	n = snprintf(setting, sizeof(setting), "$6$rounds=%lu$", rounds);
	for (i = 0; i < SALT_MAX; i++)
		setting[n + i] = b64[r[i] & 0x3f];
	setting[n + SALT_MAX] = 0;
	return sha512_crypt(key, setting, out, outlen);
}

int sha512_crypt_check(const char *key, const char *hash)
{
	char out[SHA512_CRYPT_MAX];
	size_t i, n = strlen(hash);
	unsigned diff = 0;

	if (sha512_crypt(key, hash, out, sizeof(out)) < 0)
		return -1;
	if (strlen(out) != n)
		diff = 1;
	else
		for (i = 0; i < n; i++)
			diff |= (unsigned char)out[i] ^ (unsigned char)hash[i];
	explicit_bzero(out, sizeof(out));
	return diff ? 0 : 1;
}
