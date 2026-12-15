// SPDX-License-Identifier: GPL-2.0-or-later
/* The clients' keys: ssh-agent and key files (sshagent.h). Linux, macOS and Windows. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "sha256.h"
#include "sshagent.h"
#include "vendor/monocypher/monocypher.h"
#include "vendor/monocypher/monocypher-ed25519.h"
#include "vendor/uecc/uECC.h"

/* ---- the agent: draft-miller-ssh-agent ---- */

#define AGENTC_REQUEST_IDENTITIES	11
#define AGENT_IDENTITIES_ANSWER		12
#define AGENTC_SIGN_REQUEST		13
#define AGENT_SIGN_RESPONSE		14
#define AGENT_MSG_MAX			(256 * 1024)

#ifdef _WIN32
typedef HANDLE agent_t;
#define AGENT_NONE	INVALID_HANDLE_VALUE

static agent_t agent_open(void)
{
	HANDLE h = CreateFileA("\\\\.\\pipe\\openssh-ssh-agent", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			       /* whatever serves the pipe may identify us, not act as us */
			       SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);

	return h;
}

static int agent_io(agent_t a, int out, void *buf, size_t n)
{
	DWORD done;
	uint8_t *p = buf;

	while (n) {
		BOOL ok = out ? WriteFile(a, p, (DWORD)n, &done, NULL) : ReadFile(a, p, (DWORD)n, &done, NULL);

		if (!ok || !done)
			return -1;
		p += done;
		n -= done;
	}
	return 0;
}

static void agent_close(agent_t a)
{
	CloseHandle(a);
}
#else
typedef int agent_t;
#define AGENT_NONE	(-1)

static agent_t agent_open(void)
{
	const char *path = getenv("SSH_AUTH_SOCK");
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	int fd;

	if (!path || !*path || strlen(path) >= sizeof(sa.sun_path))
		return -1;
	strcpy(sa.sun_path, path);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd >= 0)
		fcntl(fd, F_SETFD, FD_CLOEXEC);	/* no SOCK_CLOEXEC on macOS */
	if (fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static int agent_io(agent_t a, int out, void *buf, size_t n)
{
	uint8_t *p = buf;

	while (n) {
		ssize_t r = out ? send(a, p, n, MSG_NOSIGNAL) : read(a, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

static void agent_close(agent_t a)
{
	close(a);
}
#endif

/* One request (REQ, N bytes, its type first) and its answer, into a malloc()ed *ANS (*ALEN). */
static int agent_call(const uint8_t *req, size_t n, uint8_t **ans, size_t *alen)
{
	agent_t a = agent_open();
	uint8_t len[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
	uint32_t l;
	int ok;

	*ans = NULL;
	if (a == AGENT_NONE)
		return -1;
	ok = agent_io(a, 1, len, 4) == 0 && agent_io(a, 1, (void *)req, n) == 0 && agent_io(a, 0, len, 4) == 0;
	l = (uint32_t)len[0] << 24 | (uint32_t)len[1] << 16 | (uint32_t)len[2] << 8 | len[3];
	if (ok && l >= 1 && l <= AGENT_MSG_MAX && (*ans = malloc(l))) {
		ok = agent_io(a, 0, *ans, l) == 0;
		*alen = l;
	} else {
		ok = 0;
	}
	agent_close(a);
	if (!ok) {
		free(*ans);
		*ans = NULL;
		return -1;
	}
	return 0;
}

int agent_keys(struct ckey *k, int max)
{
	uint8_t req = AGENTC_REQUEST_IDENTITIES, *ans, t;
	struct sshbuf b;
	uint32_t count, i;
	size_t alen;
	int n = 0;

	if (agent_call(&req, 1, &ans, &alen) < 0)
		return 0;
	b.p = ans;
	b.n = alen;
	if (sshbuf_u8(&b, &t) < 0 || t != AGENT_IDENTITIES_ANSWER || sshbuf_u32(&b, &count) < 0)
		count = 0;
	for (i = 0; i < count && n < max; i++) {
		const uint8_t *blob, *comment;
		size_t bl, cl;

		if (sshbuf_string(&b, &blob, &bl) < 0 || sshbuf_string(&b, &comment, &cl) < 0)
			break;
		memset(&k[n], 0, sizeof(k[n]));
		if (sshkey_from_blob(blob, bl, &k[n].pub) < 0)
			continue;	/* RSA, certificates, ...: not ours */
		k[n].agent = 1;
		snprintf(k[n].from, sizeof(k[n].from), "ssh-agent (%.*s)", (int)(cl < 200 ? cl : 200), (const char *)comment);
		n++;
	}
	free(ans);
	return n;
}

static int agent_sign(const struct ckey *k, const uint8_t *data, size_t n, uint8_t *sig, size_t *siglen, char *why,
		      size_t len)
{
	size_t max = k->pub.bloblen + n + 32, rl, alen;
	uint8_t *req = malloc(max), *ans, t;
	const uint8_t *s;
	struct sshbuf b;
	size_t sl;

	if (!req)
		return -1;
	rl = sshput_u8(req, 0, max, AGENTC_SIGN_REQUEST);
	rl = sshput_string(req, rl, max, k->pub.blob, k->pub.bloblen);
	rl = sshput_string(req, rl, max, data, n);
	rl = sshput_u32(req, rl, max, 0);
	if (agent_call(req, rl, &ans, &alen) < 0) {
		free(req);
		snprintf(why, len, "the agent didn't answer");
		return -1;
	}
	free(req);
	b.p = ans;
	b.n = alen;
	if (sshbuf_u8(&b, &t) < 0 || t != AGENT_SIGN_RESPONSE || sshbuf_string(&b, &s, &sl) < 0 || sl > *siglen) {
		free(ans);
		snprintf(why, len, "the agent wouldn't sign (refused, or the key's confirmation was declined)");
		return -1;
	}
	memcpy(sig, s, sl);
	*siglen = sl;
	free(ans);
	return 0;
}

/* ---- key files ---- */

/* The base64 between a PEM-style BEGIN and END line, into OUT (malloc()ed); *ENCRYPTED for a Proc-Type one. */
static int unarmor(const char *text, const char *label, uint8_t **out, size_t *n, int *encrypted)
{
	char begin[64], end[64], *b64;
	const char *p, *e, *line;
	size_t bl = 0;
	int r;

	snprintf(begin, sizeof(begin), "-----BEGIN %s-----", label);
	snprintf(end, sizeof(end), "-----END %s-----", label);
	p = strstr(text, begin);
	if (!p)
		return -1;
	p += strlen(begin);
	e = strstr(p, end);
	if (!e)
		return -1;
	*encrypted = 0;
	b64 = malloc((size_t)(e - p) + 1);
	if (!b64)
		return -1;
	for (line = p; line < e;) {
		const char *nl = memchr(line, '\n', (size_t)(e - line));
		const char *stop = nl ? nl : e;

		if (memchr(line, ':', (size_t)(stop - line))) {
			if (!strncmp(line + strspn(line, "\r\n"), "Proc-Type:", 10) && strstr(line, "ENCRYPTED"))
				*encrypted = 1;
		} else {
			for (; line < stop; line++)
				if (*line != '\r' && *line != ' ' && *line != '\t')
					b64[bl++] = *line;
		}
		line = stop + 1;
	}
	*out = malloc(bl);
	r = *out ? b64_decode(b64, bl, *out, bl) : -1;
	free(b64);
	if (r < 0) {
		free(*out);
		*out = NULL;
		return -1;
	}
	*n = (size_t)r;
	return 0;
}

/* Our public key blob for an Ed25519 key or a P-256 point Q (65 bytes) into K. */
static int set_pub(struct ckey *k, int p256, const uint8_t *q)
{
	uint8_t blob[128];
	size_t bl;

	if (p256) {
		bl = sshput_cstring(blob, 0, sizeof(blob), "ecdsa-sha2-nistp256");
		bl = sshput_cstring(blob, bl, sizeof(blob), "nistp256");
		bl = sshput_string(blob, bl, sizeof(blob), q, 65);
	} else {
		bl = sshput_cstring(blob, 0, sizeof(blob), "ssh-ed25519");
		bl = sshput_string(blob, bl, sizeof(blob), q, 32);
	}
	return bl <= sizeof(blob) ? sshkey_from_blob(blob, bl, &k->pub) : -1;
}

/* OpenSSH's own format ("openssh-key-v1"). */
static int load_openssh(const uint8_t *d, size_t n, struct ckey *k, int *public_only, char *why, size_t len)
{
	static const char magic[] = "openssh-key-v1";
	struct sshbuf b = { d, n }, priv;
	const uint8_t *cipher, *kdf, *opts, *pub, *sec, *type, *x, *y;
	size_t cl, kl, ol, pl, sl, tl, xl, yl;
	uint32_t count, c1, c2;

	if (n < sizeof(magic) || memcmp(d, magic, sizeof(magic))) {
		snprintf(why, len, "not an OpenSSH key file");
		return 0;
	}
	b.p += sizeof(magic);
	b.n -= sizeof(magic);
	if (sshbuf_string(&b, &cipher, &cl) < 0 || sshbuf_string(&b, &kdf, &kl) < 0 || sshbuf_string(&b, &opts, &ol) < 0 ||
	    sshbuf_u32(&b, &count) < 0 || count != 1 || sshbuf_string(&b, &pub, &pl) < 0 || sshbuf_string(&b, &sec, &sl) < 0) {
		snprintf(why, len, "a broken OpenSSH key file");
		return 0;
	}
	if (sshkey_from_blob(pub, pl, &k->pub) < 0) {
		snprintf(why, len, "a key type btconsole doesn't take (Ed25519 and ECDSA P-256 only)");
		return 0;
	}
	if (cl != 4 || memcmp(cipher, "none", 4)) {
		*public_only = 1;	/* encrypted: the agent, if it has it */
		snprintf(why, len, "encrypted (ssh-add it, and btconsole uses it through the agent)");
		return 1;
	}
	if (k->pub.type == SSHKEY_SK_ED25519 || k->pub.type == SSHKEY_SK_P256) {
		*public_only = 1;
		snprintf(why, len, "a security key's (ssh-add it, and btconsole uses it through the agent)");
		return 1;
	}
	priv.p = sec;
	priv.n = sl;
	if (sshbuf_u32(&priv, &c1) < 0 || sshbuf_u32(&priv, &c2) < 0 || c1 != c2 || sshbuf_string(&priv, &type, &tl) < 0) {
		snprintf(why, len, "a broken OpenSSH key file");
		return 0;
	}
	if (k->pub.type == SSHKEY_ED25519) {
		if (sshbuf_string(&priv, &x, &xl) < 0 || xl != 32 || sshbuf_string(&priv, &y, &yl) < 0 || yl != 64 ||
		    memcmp(y + 32, k->pub.pub, 32)) {
			snprintf(why, len, "a broken Ed25519 key");
			return 0;
		}
		memcpy(k->secret, y, 64);
	} else {
		if (sshbuf_cstring_is(&priv, "nistp256") < 0 || sshbuf_string(&priv, &x, &xl) < 0 ||
		    sshbuf_string(&priv, &y, &yl) < 0) {
			snprintf(why, len, "a broken ECDSA key");
			return 0;
		}
		while (yl > 32 && !y[0]) {	/* the mpint's leading 0 */
			y++;
			yl--;
		}
		if (yl > 32) {
			snprintf(why, len, "a broken ECDSA key");
			return 0;
		}
		memset(k->secret, 0, 32);
		memcpy(k->secret + 32 - yl, y, yl);
	}
	return 1;
}

/* DER: the next element's tag and contents. */
static int der(struct sshbuf *b, uint8_t *tag, const uint8_t **p, size_t *n)
{
	uint8_t l;
	size_t len = 0;

	if (sshbuf_u8(b, tag) < 0 || sshbuf_u8(b, &l) < 0)
		return -1;
	if (l & 0x80) {
		int k = l & 0x7f;
		uint8_t c;

		if (k < 1 || k > 3)
			return -1;
		while (k--) {
			if (sshbuf_u8(b, &c) < 0)
				return -1;
			len = len << 8 | c;
		}
	} else {
		len = l;
	}
	if (len > b->n)
		return -1;
	*p = b->p;
	*n = len;
	b->p += len;
	b->n -= len;
	return 0;
}

/* PEM "EC PRIVATE KEY" (RFC 5915): P-256 only. */
static int load_sec1(const uint8_t *d, size_t n, struct ckey *k, char *why, size_t len)
{
	static const uint8_t p256_oid[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
	struct sshbuf b = { d, n }, seq, e;
	const uint8_t *p, *priv = NULL, *pub = NULL;
	size_t pn, privl = 0, publ = 0;
	uint8_t tag, q[65] = { 4 };
	int curve_ok = 0;

	if (der(&b, &tag, &p, &pn) < 0 || tag != 0x30)
		goto bad;
	seq.p = p;
	seq.n = pn;
	if (der(&seq, &tag, &p, &pn) < 0 || tag != 0x02 || pn != 1 || p[0] != 1)
		goto bad;
	if (der(&seq, &tag, &priv, &privl) < 0 || tag != 0x04 || privl > 32)
		goto bad;
	while (seq.n) {
		if (der(&seq, &tag, &p, &pn) < 0)
			goto bad;
		e.p = p;
		e.n = pn;
		if (tag == 0xa0 && der(&e, &tag, &p, &pn) == 0 && tag == 0x06)
			curve_ok = pn == sizeof(p256_oid) && !memcmp(p, p256_oid, pn);
		else if (tag == 0xa1 && der(&e, &tag, &p, &pn) == 0 && tag == 0x03 && pn == 66 && p[0] == 0 && p[1] == 4) {
			pub = p + 2;
			publ = 64;
		}
	}
	if (!curve_ok) {
		snprintf(why, len, "an EC key on a curve btconsole doesn't take (P-256 only)");
		return 0;
	}
	memset(k->secret, 0, 32);
	memcpy(k->secret + 32 - privl, priv, privl);
	if (pub)
		memcpy(q + 1, pub, publ);
	else if (!uECC_compute_public_key(k->secret, q + 1, uECC_secp256r1()))
		goto bad;
	if (set_pub(k, 1, q) < 0)
		goto bad;
	return 1;
bad:
	snprintf(why, len, "a broken EC key file");
	return 0;
}

int keyfile_load(const char *path, struct ckey *k, int *public_only, char *why, size_t len)
{
	char *text;
	uint8_t *d = NULL;
	size_t n, dl;
	int encrypted = 0, r = 0;
	FILE *f = fopen(path, "rb");

	memset(k, 0, sizeof(*k));
	*public_only = 0;
	snprintf(k->from, sizeof(k->from), "%s", path);
	if (!f)
		return -1;
	text = malloc(64 * 1024 + 1);
	n = text ? fread(text, 1, 64 * 1024, f) : 0;
	fclose(f);
	if (!text)
		return 0;
	text[n] = 0;
	if (unarmor(text, "OPENSSH PRIVATE KEY", &d, &dl, &encrypted) == 0) {
		r = load_openssh(d, dl, k, public_only, why, len);
	} else if (unarmor(text, "EC PRIVATE KEY", &d, &dl, &encrypted) == 0) {
		if (encrypted) {
			snprintf(why, len, "encrypted (ssh-add it, and btconsole uses it through the agent)");
			r = 0;
		} else {
			r = load_sec1(d, dl, k, why, len);
		}
	} else {
		struct authkey_opts o;
		char *nl = strchr(text, '\n');

		if (nl)
			*nl = 0;
		if (authkeys_line(text, &k->pub, &o) == 1) {	/* a .pub file: for the agent to sign */
			*public_only = 1;
			r = 1;
		} else {
			snprintf(why, len, "not a key btconsole takes (OpenSSH Ed25519 or ECDSA P-256, or PEM EC)");
		}
	}
	if (d) {
		crypto_wipe(d, dl);
		free(d);
	}
	crypto_wipe(text, n);
	free(text);
	if (r == 1 && *public_only)
		snprintf(k->from + strlen(k->from), sizeof(k->from) - strlen(k->from), " (through the agent)");
	return r;
}

/* ---- signing ---- */

static int rng(uint8_t *dest, unsigned size)
{
#ifdef _WIN32
	return BCryptGenRandom(NULL, dest, size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
	while (size) {		/* getentropy: 256 bytes at most a call */
		unsigned n = size > 256 ? 256 : size;

		if (getentropy(dest, n) < 0)
			return 0;
		dest += n;
		size -= n;
	}
	return 1;
#else
	while (size) {
		ssize_t r = getrandom(dest, size, 0);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return 0;
		dest += r;
		size -= (unsigned)r;
	}
	return 1;
#endif
}

int ckey_sign(const struct ckey *k, const uint8_t *data, size_t n, uint8_t *sig, size_t *siglen, char *why, size_t len)
{
	uint8_t s[64], h[32], inner[80];
	size_t sl, il;

	if (k->agent)
		return agent_sign(k, data, n, sig, siglen, why, len);
	sl = sshput_cstring(sig, 0, *siglen, sshkey_name(&k->pub));
	if (k->pub.type == SSHKEY_ED25519) {
		crypto_ed25519_sign(s, k->secret, data, n);
		sl = sshput_string(sig, sl, *siglen, s, 64);
	} else if (k->pub.type == SSHKEY_P256) {
		uECC_set_rng(rng);
		sha256(data, n, h);
		if (!uECC_sign(k->secret, h, sizeof(h), s, uECC_secp256r1())) {
			snprintf(why, len, "ECDSA signing failed");
			return -1;
		}
		il = sshput_mpint(inner, 0, sizeof(inner), s, 32);
		il = sshput_mpint(inner, il, sizeof(inner), s + 32, 32);
		sl = sshput_string(sig, sl, *siglen, inner, il);
	} else {
		snprintf(why, len, "this key signs through the agent only");
		return -1;
	}
	crypto_wipe(s, sizeof(s));
	if (sl > *siglen) {
		snprintf(why, len, "no room for the signature");
		return -1;
	}
	*siglen = sl;
	return 0;
}

void ckey_wipe(struct ckey *k)
{
	crypto_wipe(k->secret, sizeof(k->secret));
}
