// SPDX-License-Identifier: GPL-2.0-or-later
/* SSH public keys and signatures (sshkey.h). */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "sha256.h"
#include "sshkey.h"
#include "vendor/monocypher/monocypher-ed25519.h"
#include "vendor/uecc/uECC.h"

/* ---- base64 ---- */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t outlen)
{
	size_t o = 0, i;

	if (outlen < (n + 2) / 3 * 4 + 1)
		return 0;
	for (i = 0; i + 2 < n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];

		out[o++] = b64[v >> 18];
		out[o++] = b64[(v >> 12) & 63];
		out[o++] = b64[(v >> 6) & 63];
		out[o++] = b64[v & 63];
	}
	if (i < n) {
		uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0);

		out[o++] = b64[v >> 18];
		out[o++] = b64[(v >> 12) & 63];
		out[o++] = i + 1 < n ? b64[(v >> 6) & 63] : '=';
		out[o++] = '=';
	}
	out[o] = 0;
	return o;
}

static int b64_value(char c)
{
	const char *p = c ? strchr(b64, c) : NULL;

	return p ? (int)(p - b64) : -1;
}

int b64_decode(const char *in, size_t n, uint8_t *out, size_t outlen)
{
	size_t o = 0, i, pad = 0;
	uint32_t v = 0;
	int bits = 0;

	while (n && in[n - 1] == '=' && pad < 2) {
		n--;
		pad++;
	}
	for (i = 0; i < n; i++) {
		int d = b64_value(in[i]);

		if (d < 0)
			return -1;
		v = v << 6 | (uint32_t)d;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o >= outlen)
				return -1;
			out[o++] = (uint8_t)(v >> bits);
		}
	}
	if (bits >= 6 || (v & ((1u << bits) - 1)))	/* a dangling character, or bits left over */
		return -1;
	if (pad && (n + pad) % 4)
		return -1;
	return (int)o;
}

/* ---- the wire form ---- */

int sshbuf_u8(struct sshbuf *b, uint8_t *v)
{
	if (b->n < 1) {
		b->n = 0;
		return -1;
	}
	*v = b->p[0];
	b->p++;
	b->n--;
	return 0;
}

int sshbuf_u32(struct sshbuf *b, uint32_t *v)
{
	if (b->n < 4) {
		b->n = 0;
		return -1;
	}
	*v = (uint32_t)b->p[0] << 24 | (uint32_t)b->p[1] << 16 | (uint32_t)b->p[2] << 8 | b->p[3];
	b->p += 4;
	b->n -= 4;
	return 0;
}

int sshbuf_string(struct sshbuf *b, const uint8_t **p, size_t *n)
{
	uint32_t len;

	if (sshbuf_u32(b, &len) < 0 || len > b->n) {
		b->n = 0;
		return -1;
	}
	*p = b->p;
	*n = len;
	b->p += len;
	b->n -= len;
	return 0;
}

int sshbuf_cstring_is(struct sshbuf *b, const char *s)
{
	const uint8_t *p;
	size_t n;

	return sshbuf_string(b, &p, &n) == 0 && n == strlen(s) && !memcmp(p, s, n) ? 0 : -1;
}

size_t sshput_u8(uint8_t *out, size_t len, size_t max, uint8_t v)
{
	if (len >= max)
		return max + 1;
	out[len] = v;
	return len + 1;
}

size_t sshput_u32(uint8_t *out, size_t len, size_t max, uint32_t v)
{
	if (len > max || max - len < 4)
		return max + 1;
	out[len] = (uint8_t)(v >> 24);
	out[len + 1] = (uint8_t)(v >> 16);
	out[len + 2] = (uint8_t)(v >> 8);
	out[len + 3] = (uint8_t)v;
	return len + 4;
}

size_t sshput_string(uint8_t *out, size_t len, size_t max, const void *p, size_t n)
{
	len = sshput_u32(out, len, max, (uint32_t)n);
	if (len > max || max - len < n)
		return max + 1;
	if (n)
		memcpy(out + len, p, n);
	return len + n;
}

size_t sshput_cstring(uint8_t *out, size_t len, size_t max, const char *s)
{
	return sshput_string(out, len, max, s, strlen(s));
}

size_t sshput_mpint(uint8_t *out, size_t len, size_t max, const uint8_t *p, size_t n)
{
	int lead;

	while (n && !p[0]) {
		p++;
		n--;
	}
	lead = n && (p[0] & 0x80);	/* positive: a 0 in front of a high bit */
	len = sshput_u32(out, len, max, (uint32_t)(n + lead));
	if (lead)
		len = sshput_u8(out, len, max, 0);
	if (len > max || max - len < n)
		return max + 1;
	if (n)
		memcpy(out + len, p, n);
	return len + n;
}

/* An mpint of at most 32 bytes into 32, right-aligned. 0, -1. */
static int mpint32(struct sshbuf *b, uint8_t out[32])
{
	const uint8_t *p;
	size_t n;

	if (sshbuf_string(b, &p, &n) < 0 || (n && (p[0] & 0x80)))	/* negative */
		return -1;
	while (n && !p[0]) {
		p++;
		n--;
	}
	if (n > 32)
		return -1;
	memset(out, 0, 32);
	memcpy(out + 32 - n, p, n);
	return 0;
}

int ssh_ecdsa_rs(const uint8_t *p, size_t n, uint8_t rs[64])
{
	struct sshbuf b = { p, n };

	return mpint32(&b, rs) == 0 && mpint32(&b, rs + 32) == 0 && b.n == 0 ? 0 : -1;
}

/* ---- keys ---- */

static const struct {
	enum sshkey_type type;
	const char *name, *sig_name, *label;
} types[] = {
	{ SSHKEY_ED25519, "ssh-ed25519", "ssh-ed25519", "ED25519" },
	{ SSHKEY_P256, "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp256", "ECDSA" },
	{ SSHKEY_SK_ED25519, "sk-ssh-ed25519@openssh.com", "sk-ssh-ed25519@openssh.com", "ED25519-SK" },
	{ SSHKEY_SK_P256, "sk-ecdsa-sha2-nistp256@openssh.com", "sk-ecdsa-sha2-nistp256@openssh.com", "ECDSA-SK" },
};
#define NTYPES	(sizeof(types) / sizeof(types[0]))

static int type_index(enum sshkey_type t)
{
	size_t i;

	for (i = 0; i < NTYPES; i++)
		if (types[i].type == t)
			return (int)i;
	return -1;
}

static enum sshkey_type type_named(const uint8_t *p, size_t n)
{
	size_t i;

	for (i = 0; i < NTYPES; i++)
		if (strlen(types[i].name) == n && !memcmp(types[i].name, p, n))
			return types[i].type;
	return SSHKEY_NONE;
}

const char *sshkey_name(const struct sshkey *k)
{
	int i = type_index(k->type);

	return i < 0 ? "?" : types[i].name;
}

const char *sshkey_label(const struct sshkey *k)
{
	int i = type_index(k->type);

	return i < 0 ? "?" : types[i].label;
}

int sshkey_from_blob(const uint8_t *blob, size_t n, struct sshkey *k)
{
	struct sshbuf b = { blob, n };
	const uint8_t *p, *q;
	size_t pn, qn;

	memset(k, 0, sizeof(*k));
	if (n > sizeof(k->blob) || sshbuf_string(&b, &p, &pn) < 0)
		return -1;
	k->type = type_named(p, pn);
	switch (k->type) {
	case SSHKEY_ED25519:
	case SSHKEY_SK_ED25519:
		if (sshbuf_string(&b, &q, &qn) < 0 || qn != 32)
			return -1;
		memcpy(k->pub, q, 32);
		break;
	case SSHKEY_P256:
	case SSHKEY_SK_P256:
		if (sshbuf_cstring_is(&b, "nistp256") < 0 || sshbuf_string(&b, &q, &qn) < 0 || qn != 65 || q[0] != 4 ||
		    !uECC_valid_public_key(q + 1, uECC_secp256r1()))
			return -1;
		memcpy(k->pub, q, 65);
		break;
	default:
		return -1;
	}
	if (k->type == SSHKEY_SK_ED25519 || k->type == SSHKEY_SK_P256) {
		if (sshbuf_string(&b, &q, &qn) < 0 || qn >= sizeof(k->app) || memchr(q, 0, qn))
			return -1;
		memcpy(k->app, q, qn);
		k->app[qn] = 0;
	}
	if (b.n)
		return -1;
	memcpy(k->blob, blob, n);
	k->bloblen = n;
	return 0;
}

void sshkey_fingerprint(const struct sshkey *k, char *out, size_t len)
{
	uint8_t h[32];
	char e[48];
	size_t n;

	sha256(k->blob, k->bloblen, h);
	n = b64_encode(h, sizeof(h), e, sizeof(e));
	while (n && e[n - 1] == '=')
		e[--n] = 0;
	snprintf(out, len, "SHA256:%s", e);
}

int sshkey_equal(const struct sshkey *a, const struct sshkey *b)
{
	return a->type == b->type && a->bloblen == b->bloblen && !memcmp(a->blob, b->blob, a->bloblen);
}

/* ---- authorized_keys ---- */

static const char *const fine_options[] = {
	"restrict", "no-agent-forwarding", "no-port-forwarding", "no-x11-forwarding", "no-user-rc",
	"agent-forwarding", "port-forwarding", "x11-forwarding", "user-rc", "pty",
	"permitopen", "permitlisten", "environment", "tunnel",
};

/* One option, NAME (its length NL) as written; what it means for O. */
static void option(const char *name, size_t nl, struct authkey_opts *o)
{
	size_t i;

	if (nl == strlen("no-touch-required") && !strncasecmp(name, "no-touch-required", nl)) {
		o->no_touch_required = 1;
		return;
	}
	if (nl == strlen("verify-required") && !strncasecmp(name, "verify-required", nl)) {
		o->verify_required = 1;
		return;
	}
	for (i = 0; i < sizeof(fine_options) / sizeof(fine_options[0]); i++)
		if (nl == strlen(fine_options[i]) && !strncasecmp(name, fine_options[i], nl))
			return;
	/* command=, from=, cert-authority, principals=, expiry-time=, no-pty, and what we don't know */
	if (!o->unsupported[0])
		snprintf(o->unsupported, sizeof(o->unsupported), "%.*s", (int)(nl < 39 ? nl : 39), name);
}

int authkeys_line(const char *line, struct sshkey *k, struct authkey_opts *o)
{
	static uint8_t blob[SSHKEY_BLOB_MAX];
	const char *p = line, *t;
	enum sshkey_type named;
	int n;

	memset(o, 0, sizeof(*o));
	while (*p == ' ' || *p == '\t')
		p++;
	if (!*p || *p == '#' || *p == '\n' || *p == '\r')
		return 0;
	/* options, unless the line starts with a key type */
	t = p;
	while (*t && !isspace((unsigned char)*t))
		t++;
	if (type_named((const uint8_t *)p, (size_t)(t - p)) == SSHKEY_NONE && strncmp(p, "ssh-", 4) &&
	    strncmp(p, "ecdsa-", 6) && strncmp(p, "sk-", 3)) {
		for (;;) {
			const char *name = p;
			size_t nl;

			while (*p && *p != ',' && *p != '=' && !isspace((unsigned char)*p))
				p++;
			nl = (size_t)(p - name);
			if (!nl)
				return -1;
			if (*p == '=') {
				p++;
				if (*p == '"') {
					for (p++; *p && *p != '"'; p++)
						if (*p == '\\' && p[1])
							p++;
					if (*p != '"')
						return -1;
					p++;
				} else {
					while (*p && *p != ',' && !isspace((unsigned char)*p))
						p++;
				}
			}
			option(name, nl, o);
			if (*p == ',') {
				p++;
				continue;
			}
			break;
		}
		if (!isspace((unsigned char)*p))
			return -1;
		while (*p == ' ' || *p == '\t')
			p++;
	}
	t = p;
	while (*t && !isspace((unsigned char)*t))
		t++;
	named = type_named((const uint8_t *)p, (size_t)(t - p));
	if (named == SSHKEY_NONE)
		return 0;	/* RSA, DSA, P-384, certificates: not ours */
	p = t;
	while (*p == ' ' || *p == '\t')
		p++;
	t = p;
	while (*t && !isspace((unsigned char)*t))
		t++;
	n = b64_decode(p, (size_t)(t - p), blob, sizeof(blob));
	if (n <= 0 || sshkey_from_blob(blob, (size_t)n, k) < 0 || k->type != named)
		return -1;
	return 1;
}

/* ---- signatures ---- */

size_t sshsig_data(const char *ns, const uint8_t *msg, size_t n, uint8_t *out, size_t outlen)
{
	uint8_t h[64];
	size_t len;

	if (outlen < 6)
		return 0;
	crypto_sha512(h, msg, n);
	memcpy(out, "SSHSIG", 6);
	len = sshput_cstring(out, 6, outlen, ns);
	len = sshput_string(out, len, outlen, "", 0);
	len = sshput_cstring(out, len, outlen, "sha512");
	len = sshput_string(out, len, outlen, h, sizeof(h));
	return len > outlen ? 0 : len;
}

/* What a FIDO key signs: SHA-256 of the application, the flags, the counter, SHA-256 of DATA. */
static void sk_message(const struct sshkey *k, uint8_t flags, uint32_t counter, const uint8_t *data,
		       size_t datalen, uint8_t out[69])
{
	sha256(k->app, strlen(k->app), out);
	out[32] = flags;
	out[33] = (uint8_t)(counter >> 24);
	out[34] = (uint8_t)(counter >> 16);
	out[35] = (uint8_t)(counter >> 8);
	out[36] = (uint8_t)counter;
	sha256(data, datalen, out + 37);
}

int sshkey_verify(const struct sshkey *k, const uint8_t *sig, size_t siglen, const uint8_t *data,
		  size_t datalen, uint8_t *flags)
{
	struct sshbuf b = { sig, siglen };
	const uint8_t *s;
	size_t sn;
	uint8_t f = 0, msg[69], h[32], rs[64];
	uint32_t counter = 0;
	int i = type_index(k->type), sk = k->type == SSHKEY_SK_ED25519 || k->type == SSHKEY_SK_P256;

	if (flags)
		*flags = 0;
	if (i < 0 || sshbuf_cstring_is(&b, types[i].sig_name) < 0 || sshbuf_string(&b, &s, &sn) < 0)
		return 0;
	if (sk && (sshbuf_u8(&b, &f) < 0 || sshbuf_u32(&b, &counter) < 0))
		return 0;
	if (b.n)
		return 0;
	if (sk) {
		sk_message(k, f, counter, data, datalen, msg);
		data = msg;
		datalen = sizeof(msg);
	}
	switch (k->type) {
	case SSHKEY_ED25519:
	case SSHKEY_SK_ED25519:
		if (sn != 64 || crypto_ed25519_check(s, k->pub, data, datalen) != 0)
			return 0;
		break;
	case SSHKEY_P256:
	case SSHKEY_SK_P256:
		if (ssh_ecdsa_rs(s, sn, rs) < 0)
			return 0;
		sha256(data, datalen, h);
		if (!uECC_verify(k->pub + 1, h, sizeof(h), rs, uECC_secp256r1()))
			return 0;
		break;
	default:
		return 0;
	}
	if (flags)
		*flags = f;
	return 1;
}

/* ---- btconsole's login ---- */

size_t auth_signed_data(const char *purpose, const uint8_t nonce[AUTH_NONCE], const char *box, const char *user,
			uint8_t *out, size_t max)
{
	uint8_t msg[512];
	char addr[18];
	size_t len, i;

	for (i = 0; i < sizeof(addr) - 1 && box[i]; i++)
		addr[i] = (char)toupper((unsigned char)box[i]);
	addr[i] = 0;
	len = sshput_cstring(msg, 0, sizeof(msg), AUTH_VERSION);
	len = sshput_cstring(msg, len, sizeof(msg), purpose);
	len = sshput_string(msg, len, sizeof(msg), nonce, AUTH_NONCE);
	len = sshput_cstring(msg, len, sizeof(msg), addr);
	len = sshput_cstring(msg, len, sizeof(msg), user);
	if (len > sizeof(msg))
		return 0;
	return sshsig_data(SSHSIG_NAMESPACE, msg, len, out, max);
}

int auth_field(const char *msg, const char *name, char *out, size_t len)
{
	size_t nl = strlen(name);
	const char *p = msg;

	while (*p) {
		const char *end;

		p += strspn(p, " ");
		end = p + strcspn(p, " ");
		if ((size_t)(end - p) > nl && !strncmp(p, name, nl) && p[nl] == '=') {
			size_t vl = (size_t)(end - p) - nl - 1;

			if (vl >= len)
				return 0;
			memcpy(out, p + nl + 1, vl);
			out[vl] = 0;
			return 1;
		}
		p = end;
	}
	return 0;
}
