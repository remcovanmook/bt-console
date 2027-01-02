// SPDX-License-Identifier: GPL-2.0-or-later
/* Keys for a Bluetooth link that are given to both sides (linkkey.h, docs/LINK-KEYS.md). */
#include <stdio.h>
#include <string.h>

#include "linkkey.h"
#include "sshkey.h"
#include "vendor/monocypher/monocypher-ed25519.h"

#define TYPE		"btconsole-key-v1"	/* the line's first word, and HKDF's salt */
#define TYPE_LINK	"btconsole-link-key-v1"
#define TYPE_MASTER	"btconsole-master-key-v1"
#define SECRET_B64	44			/* LK_SECRET bytes in base64 */
#define LINK_KEY_B64	24			/* and LK_LINK_KEY bytes */
#define WORDS_MAX	5

static int no(const char **why, const char *text)
{
	*why = text;
	return -1;
}

static int is_alnum(char c)	/* not isalnum(): that goes by the locale */
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int lk_name_ok(const char *s)
{
	size_t i;

	if (!is_alnum(s[0]))
		return 0;
	for (i = 0; s[i]; i++)
		if (i >= LK_NAME_MAX || (!is_alnum(s[i]) && !strchr("._-", s[i])))
			return 0;
	return 1;
}

static int addr_ok(const struct lk_addr *a, const char **why)
{
	static const uint8_t zero[6], ones[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	if (!memcmp(a->addr, zero, 6) || !memcmp(a->addr, ones, 6))
		return no(why, "that isn't a real Bluetooth address");
	if (a->is_static && (a->addr[0] & 0xc0) != 0xc0)
		return no(why, "that isn't a static random address: one starts with C, D, E or F");
	return 0;
}

static int hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int lk_addr_parse(const char *s, struct lk_addr *a, const char **why)
{
	int i;

	for (i = 0; i < 6; i++, s += 3) {
		if (hex(s[0]) < 0 || hex(s[1]) < 0 || (i < 5 && s[2] != ':'))
			return no(why, "an address is written as AA:BB:CC:DD:EE:FF, or with /static after that");
		a->addr[i] = (uint8_t)(hex(s[0]) << 4 | hex(s[1]));
	}
	s--;	/* the last byte has no ':' after it */
	a->is_static = !strcmp(s, "/static");
	if (*s && !a->is_static)
		return no(why, "an address is written as AA:BB:CC:DD:EE:FF, or with /static after that");
	return addr_ok(a, why);
}

void lk_addr_str(const struct lk_addr *a, char out[25])
{
	snprintf(out, 25, "%02X:%02X:%02X:%02X:%02X:%02X%s", a->addr[0], a->addr[1], a->addr[2], a->addr[3], a->addr[4],
		 a->addr[5], a->is_static ? "/static" : "");
}

static int addr_same(const struct lk_addr *a, const struct lk_addr *b)
{
	return !a->is_static == !b->is_static && !memcmp(a->addr, b->addr, 6);
}

static int key_ok(const struct lk_key *k, const char **why)
{
	static const uint8_t zero[LK_SECRET];

	if (!lk_name_ok(k->name))
		return no(why, "its name isn't one: up to 32 letters, digits, '.', '_' and '-', the first a letter or digit");
	if (!crypto_verify32(k->secret, zero))
		return no(why, k->is_link_key ? "its link key is all zeros" : "its secret is all zeros");
	if (k->is_link_key && (!k->has_box || !k->has_client))
		return no(why, "a link key is for one box and one client, and it doesn't name both");
	if ((k->has_box && addr_ok(&k->box, why) < 0) || (k->has_client && addr_ok(&k->client, why) < 0))
		return -1;
	if (k->has_box && k->has_client && addr_same(&k->box, &k->client))
		return no(why, "its box and its client are the same adapter");
	return 0;
}

size_t lk_line(const struct lk_key *k, char out[LK_LINE_MAX], const char **why)
{
	size_t at;
	char a[25];

	if (key_ok(k, why) < 0)
		return 0;
	at = (size_t)snprintf(out, LK_LINE_MAX, "%s %s ", k->is_link_key ? TYPE_LINK : TYPE, k->name);
	at += b64_encode(k->secret, k->is_link_key ? LK_LINK_KEY : LK_SECRET, out + at, LK_LINE_MAX - at);
	if (k->has_box) {
		lk_addr_str(&k->box, a);
		at += (size_t)snprintf(out + at, LK_LINE_MAX - at, " box=%s", a);
	}
	if (k->has_client) {
		lk_addr_str(&k->client, a);
		at += (size_t)snprintf(out + at, LK_LINE_MAX - at, " client=%s", a);
	}
	return at;
}
_Static_assert(sizeof(TYPE_LINK) + 1 + LK_NAME_MAX + 1 + SECRET_B64 + 2 * (8 + 24) < LK_LINE_MAX, "LK_LINE_MAX holds any line");

/* BUF's words into W, each ended with a NUL: how many, or -1 for more than there can be. */
static int split(char *buf, char *w[WORDS_MAX])
{
	int n = 0;

	for (;;) {
		buf += strspn(buf, " \t");
		if (!*buf)
			return n;
		if (n == WORDS_MAX)
			return -1;
		w[n++] = buf;
		buf += strcspn(buf, " \t");
		if (*buf)
			*buf++ = 0;
	}
}

static int parse(char *buf, struct lk_key *k, const char **why)
{
	char *w[WORDS_MAX];
	int n = split(buf, w), i;

	k->is_link_key = n && !strcmp(w[0], TYPE_LINK);
	if (n && !strcmp(w[0], TYPE_MASTER))
		return no(why, "it is a master key, which stays where keys are made (btconsole devices key new --master)");
	if (!n || (!k->is_link_key && strcmp(w[0], TYPE)))
		return no(why, n && !strncmp(w[0], "btconsole-", 10) ? "it is of a kind or a version that this btconsole doesn't know" :
			  "it isn't one of btconsole's keys");
	if (n < 0)
		return no(why, "there is more on its line than a key has");
	if (n < 3)
		return no(why, "it isn't all there");
	if (strlen(w[1]) > LK_NAME_MAX)
		w[1][0] = 0;	/* no name: key_ok() says what one is */
	snprintf(k->name, sizeof(k->name), "%s", w[1]);
	if (k->is_link_key) {
		if (strlen(w[2]) != LINK_KEY_B64 || b64_decode(w[2], LINK_KEY_B64, k->secret, LK_LINK_KEY) != LK_LINK_KEY)
			return no(why, "its link key is damaged");
	} else if (strlen(w[2]) != SECRET_B64 || b64_decode(w[2], SECRET_B64, k->secret, LK_SECRET) != LK_SECRET)
		return no(why, "its secret is damaged");
	for (i = 3; i < n; i++) {
		int box = !strncmp(w[i], "box=", 4), client = !strncmp(w[i], "client=", 7);

		if (!box && !client)
			return no(why, "it has a field that this btconsole doesn't know");
		if (box ? k->has_box : k->has_client)
			return no(why, "it names two boxes, or two clients");
		if (lk_addr_parse(strchr(w[i], '=') + 1, box ? &k->box : &k->client, why) < 0)
			return -1;
		*(box ? &k->has_box : &k->has_client) = 1;
	}
	return key_ok(k, why);
}

/* LINE, without its end, into BUF: 0, or -1 with WHY. */
static int one_line(const char *line, size_t n, char buf[LK_LINE_MAX + 1], const char **why)
{
	if (n && line[n - 1] == '\n')
		n--;
	if (n && line[n - 1] == '\r')
		n--;
	if (n > LK_LINE_MAX)
		return no(why, "its line is too long for a key");
	if (n && (memchr(line, 0, n) || memchr(line, '\n', n)))
		return no(why, "it isn't one line of text");
	if (n)
		memcpy(buf, line, n);
	buf[n] = 0;
	return 0;
}

int lk_parse(const char *line, size_t n, struct lk_key *k, const char **why)
{
	char buf[LK_LINE_MAX + 1];
	int r;

	memset(k, 0, sizeof(*k));
	if (one_line(line, n, buf, why) < 0)
		return -1;
	r = parse(buf, k, why);
	crypto_wipe(buf, sizeof(buf));
	if (r < 0)
		crypto_wipe(k, sizeof(*k));
	return r;
}

static int master_ok(const uint8_t master[LK_SECRET], const char **why)
{
	static const uint8_t zero[LK_SECRET];

	return crypto_verify32(master, zero) ? 0 : no(why, "its secret is all zeros");
}

size_t lk_master_line(const uint8_t master[LK_SECRET], char out[LK_LINE_MAX], const char **why)
{
	size_t at;

	if (master_ok(master, why) < 0)
		return 0;
	at = (size_t)snprintf(out, LK_LINE_MAX, "%s ", TYPE_MASTER);
	return at + b64_encode(master, LK_SECRET, out + at, LK_LINE_MAX - at);
}

int lk_master_parse(const char *line, size_t n, uint8_t master[LK_SECRET], const char **why)
{
	char buf[LK_LINE_MAX + 1], *w[WORDS_MAX];
	int words, r = -1;

	memset(master, 0, LK_SECRET);
	if (one_line(line, n, buf, why) < 0)
		return -1;
	words = split(buf, w);
	if (!words || strcmp(w[0], TYPE_MASTER))	/* W[0] is there also with too many words */
		no(why, "it isn't a master key (btconsole devices key master makes one)");
	else if (words != 2)
		no(why, words == 1 ? "it isn't all there" : "there is more on its line than a master key has");
	else if (strlen(w[1]) != SECRET_B64 || b64_decode(w[1], SECRET_B64, master, LK_SECRET) != LK_SECRET)
		no(why, "its secret is damaged");
	else
		r = master_ok(master, why);
	crypto_wipe(buf, sizeof(buf));
	if (r < 0)
		crypto_wipe(master, LK_SECRET);
	return r;
}

/* An address in HKDF's info: its type, and the address in the order it is written in. */
static size_t info_addr(uint8_t *out, const struct lk_addr *a)
{
	out[0] = !!a->is_static;
	memcpy(out + 1, a->addr, 6);
	return 7;
}

void lk_box_secret(const uint8_t master[LK_SECRET], const struct lk_addr *box, uint8_t secret[LK_SECRET])
{
	uint8_t info[6 + 7] = { 'd', 'e', 'v', 'i', 'c', 'e' };
	size_t n = 6 + info_addr(info + 6, box);

	crypto_sha512_hkdf(secret, LK_SECRET, master, LK_SECRET, (const uint8_t *)TYPE, sizeof(TYPE) - 1, info, n);
}

/* What a link key is for: a label, the box's address, the client's, each with its type before it. */
static void link_key(const struct lk_key *k, const char *label, const struct lk_addr *box, const struct lk_addr *client, uint8_t out[16])
{
	uint8_t info[8 + 14];
	size_t n = strlen(label);

	memcpy(info, label, n);
	n += info_addr(info + n, box);
	n += info_addr(info + n, client);
	crypto_sha512_hkdf(out, 16, k->secret, LK_SECRET, (const uint8_t *)TYPE, sizeof(TYPE) - 1, info, n);
}

int lk_link_keys(const struct lk_key *k, const struct lk_addr *box, const struct lk_addr *client,
		 uint8_t le[16], uint8_t classic[16], const char **why)
{
	if (key_ok(k, why) < 0 || addr_ok(box, why) < 0 || addr_ok(client, why) < 0)
		return -1;
	if (k->has_box && !addr_same(&k->box, box))
		return no(why, "it is for another box");
	if (k->has_client && !addr_same(&k->client, client))
		return no(why, "it is for another client");
	if (addr_same(box, client))
		return no(why, "the box and the client are the same adapter");
	if (k->is_link_key) {
		memcpy(le, k->secret, LK_LINK_KEY);
		memset(classic, 0, 16);
		return 0;
	}
	link_key(k, "le", box, client, le);
	link_key(k, "classic", box, client, classic);
	return 0;
}

int lk_to_link_key(struct lk_key *k, const char **why)
{
	uint8_t le[16], classic[16];

	if (!k->has_box || !k->has_client)
		return no(why, "a link key is for one box and one client");
	if (lk_link_keys(k, &k->box, &k->client, le, classic, why) < 0)
		return -1;
	memset(k->secret, 0, sizeof(k->secret));
	memcpy(k->secret, le, LK_LINK_KEY);
	k->is_link_key = 1;
	crypto_wipe(le, sizeof(le));
	crypto_wipe(classic, sizeof(classic));
	return 0;
}
