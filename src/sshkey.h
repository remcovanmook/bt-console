/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * SSH public keys and signatures as OpenSSH makes them, for logging in with a key (pubkey.c on the
 * box, sshagent.c in the clients): Ed25519 and ECDSA P-256, and their FIDO variants
 * (sk-ssh-ed25519@openssh.com, sk-ecdsa-sha2-nistp256@openssh.com). What is signed is an SSHSIG
 * blob (as ssh-keygen -Y sign makes) in the "btconsole" namespace, so a signature made for
 * btconsole can't be used to log in with ssh, nor the other way round.
 */
#ifndef BTCONSOLE_SSHKEY_H
#define BTCONSOLE_SSHKEY_H

#include <stddef.h>
#include <stdint.h>

enum sshkey_type { SSHKEY_NONE, SSHKEY_ED25519, SSHKEY_P256, SSHKEY_SK_ED25519, SSHKEY_SK_P256 };

#define SSHKEY_BLOB_MAX	512

struct sshkey {
	enum sshkey_type type;
	uint8_t pub[65];	/* Ed25519: the 32-byte key; P-256: 0x04, x, y */
	char app[128];		/* the FIDO keys': their application ("ssh:" as a rule) */
	uint8_t blob[SSHKEY_BLOB_MAX];	/* the key in SSH's wire form, as it came */
	size_t bloblen;
};

/* Base64, as in authorized_keys. The length written, or 0 if OUT is too small. */
size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t outlen);
/* The length decoded, or -1: not base64, or OUT too small. Whitespace isn't allowed. */
int b64_decode(const char *in, size_t n, uint8_t *out, size_t outlen);

/* A key from its wire form: 0, or -1 (a type we don't do, or not a key). */
int sshkey_from_blob(const uint8_t *blob, size_t n, struct sshkey *k);
/* "ssh-ed25519", ... as in authorized_keys */
const char *sshkey_name(const struct sshkey *k);
/* "ED25519", "ECDSA", "ED25519-SK", "ECDSA-SK", as ssh-keygen -l says */
const char *sshkey_label(const struct sshkey *k);
/* "SHA256:...", as ssh-keygen -l prints it */
void sshkey_fingerprint(const struct sshkey *k, char *out, size_t len);
int sshkey_equal(const struct sshkey *a, const struct sshkey *b);

/* The options of an authorized_keys line, as far as they matter here. */
struct authkey_opts {
	int no_touch_required, verify_required;
	char unsupported[40];	/* "": none; else the first option we can't honour (the line doesn't count) */
};

/*
 * A line of authorized_keys: 1 and the key in K if it holds one of the types we do (options in O);
 * 0 for a blank line, a comment or another key type; -1 if it doesn't parse.
 */
int authkeys_line(const char *line, struct sshkey *k, struct authkey_opts *o);

#define SSHSIG_NAMESPACE	"btconsole"

/* What an SSHSIG signature over MSG in namespace NS signs: its length in OUT, or 0 if it won't fit. */
size_t sshsig_data(const char *ns, const uint8_t *msg, size_t n, uint8_t *out, size_t outlen);

/* The FIDO flags in a signature. */
#define SK_USER_PRESENT		0x01
#define SK_USER_VERIFIED	0x04

/*
 * Does SIG (SSH's signature form: string algorithm, string signature, and for the FIDO keys their
 * flags and counter) by K sign DATA? 1 yes, 0 no. FLAGS gets a FIDO signature's flags (0 for the
 * others).
 */
int sshkey_verify(const struct sshkey *k, const uint8_t *sig, size_t siglen, const uint8_t *data,
		  size_t datalen, uint8_t *flags);

/* ---- SSH's wire form ---- */

struct sshbuf {
	const uint8_t *p;
	size_t n;
};

/* Each 0, or -1 when the buffer runs out (it then stays empty). */
int sshbuf_u8(struct sshbuf *b, uint8_t *v);
int sshbuf_u32(struct sshbuf *b, uint32_t *v);
int sshbuf_string(struct sshbuf *b, const uint8_t **p, size_t *n);
/* A string equal to S */
int sshbuf_cstring_is(struct sshbuf *b, const char *s);

/* Writing: OUT with room for MAX. Each returns the new length, or MAX + 1 once it won't fit. */
size_t sshput_u8(uint8_t *out, size_t len, size_t max, uint8_t v);
size_t sshput_u32(uint8_t *out, size_t len, size_t max, uint32_t v);
size_t sshput_string(uint8_t *out, size_t len, size_t max, const void *p, size_t n);
size_t sshput_cstring(uint8_t *out, size_t len, size_t max, const char *s);
/* An mpint of the unsigned big-endian number P (N bytes) */
size_t sshput_mpint(uint8_t *out, size_t len, size_t max, const uint8_t *p, size_t n);

/* An ECDSA signature's r and s from SSH's form (string(mpint r, mpint s)) into RS (32 + 32). 0, -1. */
int ssh_ecdsa_rs(const uint8_t *p, size_t n, uint8_t rs[64]);

/* ---- btconsole's login (auth.c, the clients) ---- */

#define AUTH_OSC	"\033]btconsole;auth "	/* the console's messages: this, the message, BEL */
/*
 * After the client's first message (and the kernel log's marker), before the wake-up CR: a box
 * before 0.7 hands them to its getty as a typed user name; this kills that line (VKILL, ^U), so the
 * CR gets a fresh login prompt. A box from 0.7 on drops it with the rest up to the CR.
 */
#define AUTH_KILL	"\025"
#define AUTH_VERSION	"btconsole-auth-v1"
#define AUTH_NONCE	32
#define AUTH_KEYS_MAX	6		/* keys a client offers for one login */
#define AUTH_SIG_MS	60000		/* for the signature, after a challenge: an agent's confirm, a FIDO touch */

/*
 * What a client signs for a login, as an SSHSIG in namespace "btconsole" (sshsig_data()):
 * string AUTH_VERSION, string PURPOSE ("console" or "forward"), string nonce, string the box's
 * address (as "AA:BB:CC:DD:EE:FF"), string the user. Its length, or 0 if MAX is too small.
 */
size_t auth_signed_data(const char *purpose, const uint8_t nonce[AUTH_NONCE], const char *box, const char *user,
			uint8_t *out, size_t max);

/* NAME=VALUE in a message of space-separated fields: 1 and VALUE in OUT; 0: not there (or too long). */
int auth_field(const char *msg, const char *name, char *out, size_t len);

#endif
