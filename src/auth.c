// SPDX-License-Identifier: GPL-2.0-or-later
/* The box's side of a key login (auth.h). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/random.h>

#include "access.h"
#include "auth.h"
#include "passwd.h"
#include "pubkey.h"
#include "util.h"

int auth_offer(struct auth *a, const char *msg, char *why, size_t len)
{
	static uint8_t blob[SSHKEY_BLOB_MAX];
	char user[64], v[8], b64[SSHKEY_BLOB_MAX * 4 / 3 + 8];
	int n;

	a->challenged = 0;
	a->haskey = 0;
	if (auth_field(msg, "user", user, sizeof(user))) {
		if (!access_valid_user(user)) {
			text_clean(user);	/* the peer's bytes, for the log */
			snprintf(why, len, "not a user name (\"%.32s\")", user);
			return -1;
		}
		if (a->user[0] && strcmp(a->user, user)) {
			snprintf(why, len, "a second user (%s, after %s)", user, a->user);
			return -1;
		}
		snprintf(a->user, sizeof(a->user), "%.32s", user);
	}
	if (!a->user[0]) {
		snprintf(why, len, "no user");
		return -1;
	}
	if (auth_field(msg, "explicit", v, sizeof(v)))
		a->explicit = !strcmp(v, "1");
	if (!auth_field(msg, "key", b64, sizeof(b64)))
		return 0;
	if (++a->offers > AUTH_KEYS_MAX) {
		snprintf(why, len, "more than %d keys", AUTH_KEYS_MAX);
		return -1;
	}
	n = b64_decode(b64, strlen(b64), blob, sizeof(blob));
	if (n <= 0 || sshkey_from_blob(blob, (size_t)n, &a->key) < 0) {
		snprintf(why, len, "a key btconsole doesn't take (Ed25519 and ECDSA P-256 only, and their -sk kinds)");
		return -1;
	}
	a->haskey = 1;
	return 1;
}

int auth_key_allowed(struct auth *a, char *why, size_t len)
{
	if (!a->haskey) {
		snprintf(why, len, "no key");
		return 0;
	}
	if (!pubkey_authorized(a->user, &a->key, &a->opts, a->where, sizeof(a->where), why, len))
		return 0;
	if (passwd_account(SHADOW_FILE, a->user, 0, NULL, 0, why, len) == 0)
		return 0;	/* locked or expired; a shadow file we can't read doesn't say so */
	return 1;
}

void auth_challenge(struct auth *a, const char *box, char *reply, size_t len)
{
	char hex[2 * AUTH_NONCE + 1];
	int i;

	if (getrandom(a->nonce, sizeof(a->nonce), 0) != (ssize_t)sizeof(a->nonce)) {
		/* never: getrandom() blocks until the pool is ready, and AUTH_NONCE is below 256 */
		memset(a->nonce, 0, sizeof(a->nonce));
		a->challenged = 0;
		snprintf(reply, len, "no");
		return;
	}
	for (i = 0; i < AUTH_NONCE; i++)
		snprintf(hex + 2 * i, 3, "%02x", a->nonce[i]);
	a->challenged = 1;
	a->deadline = now_ms() + AUTH_SIG_MS;
	snprintf(reply, len, "challenge nonce=%s addr=%s", hex, box);
}

int auth_check(struct auth *a, const char *purpose, const char *box, const char *sig_b64, char *why, size_t len)
{
	uint8_t sig[SSHKEY_BLOB_MAX], data[512], flags = 0;
	size_t dl;
	int n;

	if (!a->challenged) {
		snprintf(why, len, "a signature without a challenge");
		return 0;
	}
	a->challenged = 0;	/* one try per challenge */
	if (now_ms() > a->deadline) {
		snprintf(why, len, "the signature came after %d s", AUTH_SIG_MS / 1000);
		return 0;
	}
	n = b64_decode(sig_b64, strlen(sig_b64), sig, sizeof(sig));
	dl = auth_signed_data(purpose, a->nonce, box, a->user, data, sizeof(data));
	if (n <= 0 || !dl || !sshkey_verify(&a->key, sig, (size_t)n, data, dl, &flags)) {
		snprintf(why, len, "a bad signature");
		return 0;
	}
	if (a->key.type == SSHKEY_SK_ED25519 || a->key.type == SSHKEY_SK_P256) {
		if (!(flags & SK_USER_PRESENT) && !a->opts.no_touch_required) {
			snprintf(why, len, "the security key wasn't touched (and %s doesn't say no-touch-required)", a->where);
			return 0;
		}
		if (!(flags & SK_USER_VERIFIED) && a->opts.verify_required) {
			snprintf(why, len, "the security key didn't verify the user (%s says verify-required)", a->where);
			return 0;
		}
	}
	return 1;
}

void auth_describe(const struct auth *a, char *out, size_t len)
{
	char fp[80];

	sshkey_fingerprint(&a->key, fp, sizeof(fp));
	snprintf(out, len, "%s key %s", sshkey_label(&a->key), fp);
}
