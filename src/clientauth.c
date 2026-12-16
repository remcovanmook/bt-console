// SPDX-License-Identifier: GPL-2.0-or-later
/* The client's side of a key login (clientauth.h). */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

#include "clientauth.h"

/* An isxdigit() character's value (sscanf would do, and bring floating point with it). */
static int hexval(char c)
{
	return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

const char *ca_local_user(void)
{
	static char name[64];
#ifdef _WIN32
	DWORD n = sizeof(name);
	char *at;

	if (!GetUserNameA(name, &n))
		snprintf(name, sizeof(name), "%s", getenv("USERNAME") ? getenv("USERNAME") : "");
	at = strchr(name, '@');	/* a Microsoft account's user@domain */
	if (at)
		*at = 0;
	for (char *p = name; *p; p++)
		*p = (char)tolower((unsigned char)*p);	/* Windows names are any case; a box's are lower case */
#else
	struct passwd *pw = getpwuid(getuid());
	const char *u = pw ? pw->pw_name : getenv("USER");

	snprintf(name, sizeof(name), "%s", u ? u : "");
#endif
	{
		/*
		 * A name the box would take (its access_valid_user()), or none: a Windows name may have
		 * a space in it, which ends the field on the wire, and the box would log in, and check
		 * a password for, the user that the first word names.
		 */
		size_t i, n = strlen(name);
		int ok = n && n <= 32 && name[0] != '-';

		for (i = 0; ok && i < n; i++)
			ok = isalnum((unsigned char)name[i]) || name[i] == '.' || name[i] == '_' || name[i] == '-' ||
			     (name[i] == '$' && i == n - 1);
		if (!ok)
			name[0] = 0;	/* the user is named with -l, or the box asks */
	}
	return name;
}

/* The length of V's "USER:" (without the ':'); 0: none, V is a file. */
static size_t identity_user(const char *v)
{
	const char *c = strchr(v, ':');

	if (!c || c == v)
		return 0;
	if (c - v == 1 && isalpha((unsigned char)v[0]) && (c[1] == '\\' || c[1] == '/'))
		return 0;	/* C:\... */
	if (strcspn(v, "/\\~") < (size_t)(c - v))
		return 0;	/* a ':' further along a path */
	return (size_t)(c - v);
}

const char *ca_identity(const char *const *ids, int n, const char *user)
{
	const char *any = NULL;
	size_t u;
	int i;

	if (!user || !*user)
		user = ca_local_user();
	for (i = 0; i < n; i++) {
		u = identity_user(ids[i]);
		if (!u) {
			if (!any)
				any = ids[i];
		} else if (strlen(user) == u && !strncmp(ids[i], user, u)) {
			return ids[i] + u + 1;
		}
	}
	return any;
}

static int have_key(const struct client_auth *ca, const struct sshkey *k)
{
	int i;

	for (i = 0; i < ca->nkeys; i++)
		if (sshkey_equal(&ca->keys[i].pub, k))
			return 1;
	return 0;
}

/* A key from FILE, if it can sign: its own secret, or the agent has it. */
static void add_file(struct client_auth *ca, const char *path, const struct ckey *agent, int nagent)
{
	struct ckey k;
	char why[200];
	int pub_only, i, r;

	if (ca->nkeys >= AUTH_KEYS_MAX)
		return;
	r = keyfile_load(path, &k, &pub_only, why, sizeof(why));
	if (r != 1) {
		if (r == 0 && !ca->hint[0])
			snprintf(ca->hint, sizeof(ca->hint), "%s: %s", path, why);
		return;
	}
	if (have_key(ca, &k.pub)) {
		ckey_wipe(&k);
		return;
	}
	if (pub_only) {
		for (i = 0; i < nagent && !sshkey_equal(&agent[i].pub, &k.pub); i++)
			;
		if (i == nagent) {
			if (!ca->hint[0])
				snprintf(ca->hint, sizeof(ca->hint), "%s: %s", path, why);
			return;
		}
		k = agent[i];
	}
	ca->keys[ca->nkeys++] = k;
}

void ca_init(struct client_auth *ca, const char *user, int explicit, const char *box, const char *box2,
	     const char *purpose, const char *identity)
{
	static const char *const defaults[] = { "id_ed25519", "id_ecdsa" };
	struct ckey agent[16];
	char path[600];
	const char *home;
	int nagent, i;
	size_t d;

	memset(ca, 0, sizeof(*ca));
	snprintf(ca->user, sizeof(ca->user), "%s", user && *user ? user : ca_local_user());
	ca->explicit = explicit && user && *user;
	for (i = 0; box && box[i] && i < 17; i++)
		ca->box[0][i] = (char)toupper((unsigned char)box[i]);
	for (i = 0; box2 && box2[i] && i < 17; i++)
		ca->box[1][i] = (char)toupper((unsigned char)box2[i]);
	ca->purpose = purpose;
	ca->cur = -1;
	nagent = agent_keys(agent, 16);
	if (identity && *identity)
		add_file(ca, identity, agent, nagent);
	for (i = 0; i < nagent && ca->nkeys < AUTH_KEYS_MAX; i++)
		if (!have_key(ca, &agent[i].pub))
			ca->keys[ca->nkeys++] = agent[i];
#ifdef _WIN32
	home = getenv("USERPROFILE");
#else
	home = getenv("HOME");
#endif
	for (d = 0; home && d < sizeof(defaults) / sizeof(defaults[0]); d++) {
#ifdef _WIN32
		snprintf(path, sizeof(path), "%s\\.ssh\\%s", home, defaults[d]);
#else
		snprintf(path, sizeof(path), "%s/.ssh/%s", home, defaults[d]);
#endif
		add_file(ca, path, agent, nagent);
	}
}

/* "key=BASE64" of key I into OUT (after what's there). */
static void put_key(const struct client_auth *ca, int i, char *out, size_t len)
{
	size_t at = strlen(out);

	if (at + 5 >= len)
		return;
	snprintf(out + at, len - at, "key=");
	at += 4;
	if (!b64_encode(ca->keys[i].pub.blob, ca->keys[i].pub.bloblen, out + at, len - at))
		out[at - 4] = 0;
}

void ca_first(struct client_auth *ca, char *out, size_t len)
{
	if (ca->user[0])
		snprintf(out, len, "user=%s explicit=%d%s", ca->user, ca->explicit, ca->nkeys ? " " : "");
	else
		snprintf(out, len, "explicit=0%s", ca->nkeys ? " " : "");	/* no name the box would take: it asks */
	if (ca->nkeys) {
		ca->cur = 0;
		put_key(ca, 0, out, len);
	} else {
		ca->done = 1;	/* nothing to offer: the box goes on without */
	}
}

/* The next key, or none. */
static enum ca_result next(struct client_auth *ca, char *out, size_t len)
{
	if (++ca->cur < ca->nkeys) {
		out[0] = 0;
		put_key(ca, ca->cur, out, len);
		return CA_REPLY;
	}
	ca->done = 1;
	snprintf(out, len, "none");
	return CA_REPLY;
}

enum ca_result ca_answer(struct client_auth *ca, const char *msg, char *out, size_t len)
{
	char nonce_hex[80], addr[32], why[200], fp[80];
	uint8_t nonce[AUTH_NONCE], data[512], sig[SSHKEY_BLOB_MAX];
	size_t dl, sl = sizeof(sig), i;

	out[0] = 0;
	if (!strncmp(msg, "challenge ", 10)) {
		if (ca->done)
			return CA_IGNORE;	/* none said already: nothing more to sign */
		if (ca->cur < 0 || !auth_field(msg, "nonce", nonce_hex, sizeof(nonce_hex)) ||
		    strlen(nonce_hex) != 2 * AUTH_NONCE || !auth_field(msg, "addr", addr, sizeof(addr)))
			return next(ca, out, len);
		for (i = 0; i < AUTH_NONCE; i++) {
			const char *h = nonce_hex + 2 * i;

			if (!isxdigit((unsigned char)h[0]) || !isxdigit((unsigned char)h[1]))
				return next(ca, out, len);
			nonce[i] = (uint8_t)(hexval(h[0]) << 4 | hexval(h[1]));
		}
		for (i = 0; addr[i]; i++)
			addr[i] = (char)toupper((unsigned char)addr[i]);
		if ((ca->box[0][0] || ca->box[1][0]) && strcmp(addr, ca->box[0]) && strcmp(addr, ca->box[1])) {
			/* another box's challenge, relayed: signing it would log someone in there */
			ca->done = 1;
			snprintf(out, len, "none");
			return CA_REPLY;
		}
		dl = auth_signed_data(ca->purpose, nonce, addr, ca->user, data, sizeof(data));
		if (!dl || ckey_sign(&ca->keys[ca->cur], data, dl, sig, &sl, why, sizeof(why)) < 0)
			return next(ca, out, len);
		snprintf(out, len, "sig=");
		if (!b64_encode(sig, sl, out + 4, len - 4))
			return next(ca, out, len);
		return CA_REPLY;
	}
	if (!strcmp(msg, "no")) {
		if (ca->done || ca->cur < 0)
			return CA_IGNORE;
		return next(ca, out, len);
	}
	if (!strcmp(msg, "ok") || !strcmp(msg, "ok via=forward")) {
		ca->done = 1;
		if (msg[2]) {
			snprintf(out, len, "the forwarding channel's login");
		} else if (ca->cur >= 0 && ca->cur < ca->nkeys) {
			sshkey_fingerprint(&ca->keys[ca->cur].pub, fp, sizeof(fp));
			snprintf(out, len, "%s key %s, from %s", sshkey_label(&ca->keys[ca->cur].pub), fp, ca->keys[ca->cur].from);
		} else {
			snprintf(out, len, "a password");
		}
		return CA_OK;
	}
	if (!strcmp(msg, "off")) {
		ca->done = 1;
		return CA_OFF;
	}
	if (!strcmp(msg, "password")) {
		ca->done = 1;
		return CA_PASSWORD;
	}
	if (!strncmp(msg, "no ", 3)) {
		snprintf(out, len, "%s", msg + 3);
		return CA_WRONG;
	}
	if (!strncmp(msg, "refused", 7)) {
		ca->done = 1;
		snprintf(out, len, "%s", msg[7] ? msg + 8 : "refused");
		return CA_REFUSED;
	}
	return CA_IGNORE;
}

void ca_box(struct client_auth *ca, const char *addr)
{
	size_t i;

	if (!addr || ca->box[0][0] || ca->box[1][0])
		return;
	for (i = 0; addr[i] && i < 17; i++)
		ca->box[0][i] = (char)toupper((unsigned char)addr[i]);
	ca->box[0][i] = 0;
}

void ca_wipe(struct client_auth *ca)
{
	int i;

	for (i = 0; i < ca->nkeys; i++)
		ckey_wipe(&ca->keys[i]);
}
