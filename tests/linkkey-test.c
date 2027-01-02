// SPDX-License-Identifier: GPL-2.0-or-later
/* Keys given to both sides of a link (src/linkkey.c): the line, and the link keys made from it. */
#include <stdio.h>
#include <string.h>

#include "linkkey.h"

static int checks, bad;
#define CHECK(c, ...) do { checks++; if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); bad++; } } while (0)

/* the bytes 00 to 1f */
#define SECRET	"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
#define LINKKEY	"AAECAwQFBgcICQoLDA0ODw=="	/* 00 to 0f */
#define BOX	"AA:BB:CC:00:11:67"
#define CLIENT	"AA:BB:CC:00:22:AB"

static const char *why;

static int parse(const char *s, struct lk_key *k)
{
	why = "";
	return lk_parse(s, strlen(s), k, &why);
}

static struct lk_addr addr(const char *s)
{
	struct lk_addr a = { 0 };

	CHECK(lk_addr_parse(s, &a, &why) == 0, "%s: %s", s, why);
	return a;
}

/* The two link keys as hex, "LE CLASSIC", or why not */
static const char *keys(const struct lk_key *k, const char *box, const char *client)
{
	static char out[80];
	struct lk_addr b = addr(box), c = addr(client);
	uint8_t le[16], cl[16];
	int i;

	if (lk_link_keys(k, &b, &c, le, cl, &why) < 0)
		return why;
	for (i = 0; i < 16; i++) {
		snprintf(out + 2 * i, 3, "%02x", le[i]);
		snprintf(out + 33 + 2 * i, 3, "%02x", cl[i]);
	}
	out[32] = ' ';
	return out;
}

int main(void)
{
	static const char *const good[] = {
		"btconsole-key-v1 a " SECRET,
		"btconsole-key-v1 nanopi-7 " SECRET " box=" BOX,
		"btconsole-key-v1 lap.top_1 " SECRET " client=" CLIENT,
		"btconsole-key-v1 pair " SECRET " box=" BOX " client=C0:11:22:33:44:5F/static",
		"btconsole-key-v1 abcdefghijabcdefghijabcdefghij12 " SECRET " box=D0:11:22:33:44:5F/static client=C0:11:22:33:44:5F/static",
		"btconsole-link-key-v1 service " LINKKEY " box=" BOX " client=" CLIENT,
	};
	static const struct { const char *line, *why; } wrong[] = {
		{ "", "isn't one of btconsole's keys" },
		{ "ssh-ed25519 AAAA me", "isn't one of btconsole's keys" },
		{ "btconsole-key-v2 a " SECRET, "version" },
		{ "btconsole-key-v1", "isn't all there" },
		{ "btconsole-key-v1 a", "isn't all there" },
		{ "btconsole-key-v1 ../a " SECRET, "name" },
		{ "btconsole-key-v1 .a " SECRET, "name" },
		{ "btconsole-key-v1 -a " SECRET, "name" },
		{ "btconsole-key-v1 a/b " SECRET, "name" },
		{ "btconsole-key-v1 abcdefghijabcdefghijabcdefghij123 " SECRET, "name" },
		{ "btconsole-key-v1 a AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8", "damaged" },	/* no "=" */
		{ "btconsole-key-v1 a AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh9=", "damaged" },	/* bits left over */
		{ "btconsole-key-v1 a AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHg==", "damaged" },	/* 31 bytes */
		{ "btconsole-key-v1 a AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8g", "damaged" },	/* 33 */
		{ "btconsole-key-v1 a AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", "zeros" },
		{ "btconsole-key-v1 a " SECRET " until=2027", "field" },
		{ "btconsole-key-v1 a " SECRET " Box=" BOX, "field" },
		{ "btconsole-key-v1 a " SECRET " box=" BOX " box=" CLIENT, "two boxes" },
		{ "btconsole-key-v1 a " SECRET " box=", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=AA:BB:CC:00:11", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=AA:BB:CC:00:11:6", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=AA:BB:CC:00:11:677", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=AA-BB-CC-00-11-67", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=" BOX "/random", "written as" },
		{ "btconsole-key-v1 a " SECRET " box=" BOX "/static", "static random" },
		{ "btconsole-key-v1 a " SECRET " box=00:00:00:00:00:00", "real" },
		{ "btconsole-key-v1 a " SECRET " client=FF:FF:FF:FF:FF:FF", "real" },
		{ "btconsole-key-v1 a " SECRET " box=" BOX " client=" BOX, "same adapter" },
		{ "btconsole-key-v1 a " SECRET " box=" BOX " client=" CLIENT " x", "more on its line" },
		{ "btconsole-key-v1 a " SECRET "\nbtconsole-key-v1 b " SECRET, "one line" },
		{ "btconsole-link-key-v1 a " LINKKEY, "one box and one client" },
		{ "btconsole-link-key-v1 a " LINKKEY " box=" BOX, "one box and one client" },
		{ "btconsole-link-key-v1 a " SECRET " box=" BOX " client=" CLIENT, "damaged" },
		{ "btconsole-key-v1 a " LINKKEY " box=" BOX " client=" CLIENT, "damaged" },
		{ "btconsole-link-key-v1 a AAAAAAAAAAAAAAAAAAAAAA== box=" BOX " client=" CLIENT, "zeros" },
		{ "btconsole-master-key-v1 " SECRET, "master key" },
	};
	static const struct { const char *line, *why; } no_master[] = {
		{ "", "isn't a master key" },
		{ "btconsole-key-v1 a " SECRET, "isn't a master key" },
		{ "btconsole-master-key-v1", "isn't all there" },
		{ "btconsole-master-key-v1 " SECRET " x", "more on its line" },
		{ "btconsole-master-key-v1 " SECRET " a b c d e", "more on its line" },
		{ "btconsole-master-key-v1 " LINKKEY, "damaged" },
		{ "btconsole-master-key-v1 AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", "zeros" },
	};
	uint8_t master[LK_SECRET], none[LK_SECRET] = { 0 };
	struct lk_addr box;
	char line[LK_LINE_MAX], text[400];
	struct lk_key k, zero = { 0 };
	size_t i, n;

	for (i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
		CHECK(parse(good[i], &k) == 0, "%s: %s", good[i], why);
		n = lk_line(&k, line, &why);
		CHECK(n == strlen(good[i]) && !strcmp(line, good[i]), "written again: %s", line);
	}
	for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		memset(&k, 0x55, sizeof(k));
		CHECK(parse(wrong[i].line, &k) < 0 && strstr(why, wrong[i].why), "%s: \"%s\"", wrong[i].line, why);
		CHECK(!memcmp(&k, &zero, sizeof(k)), "nothing left of it: %s", wrong[i].line);
	}
	memset(text, ' ', sizeof(text));
	CHECK(lk_parse(text, sizeof(text), &k, &why) < 0 && strstr(why, "too long"), "%s", why);
	CHECK(lk_parse("btconsole-key-v1 a\0b", 20, &k, &why) < 0 && strstr(why, "one line"), "a NUL: %s", why);

	/* what an editor or a Windows machine makes of a line, and the other order */
	CHECK(parse("btconsole-key-v1  a\t" SECRET " client=aa:bb:cc:00:22:ab  box=" BOX " \r\n", &k) == 0, "%s", why);
	CHECK(lk_line(&k, line, &why) && !strcmp(line, "btconsole-key-v1 a " SECRET " box=" BOX " client=" CLIENT), "%s", line);

	/* nor is one written that wouldn't be read */
	strcpy(k.name, "a b");
	CHECK(!lk_line(&k, line, &why) && strstr(why, "name"), "a name with a space");

	/*
	 * The link keys, as OpenSSL makes them (and Python's hmac), with SALT the hex of
	 * "btconsole-key-v1" and INFO that of "le" or "classic", then 00aabbcc001167 00aabbcc0022ab:
	 *	openssl kdf -keylen 16 -kdfopt digest:SHA2-512 -kdfopt hexkey:000102...1f \
	 *		-kdfopt hexsalt:SALT -kdfopt hexinfo:INFO HKDF
	 */
	parse("btconsole-key-v1 any " SECRET, &k);
	CHECK(!strcmp(keys(&k, BOX, CLIENT), "f239b0778b1408d5ddf2b48c87075d9e b4472369b3475b3bb56bda1c0faae875"), "%s", keys(&k, BOX, CLIENT));
	CHECK(!strncmp(keys(&k, BOX, "C0:11:22:33:44:5F/static"), "7999162c807228639e9ebdd5424bb970", 32), "a static client");
	CHECK(!strncmp(keys(&k, CLIENT, BOX), "c1765f7bc355a0f3278383c3d279ae47", 32), "box and client the other way round: another key");
	CHECK(strncmp(keys(&k, BOX, "C0:11:22:33:44:5F"), "7999162c807228639e9ebdd5424bb970", 32), "the same address, but public: another key");
	CHECK(strstr(keys(&k, BOX, BOX), "same adapter"), "%s", why);

	/* the key's name and what it is for don't change them, but it is for nothing else */
	parse("btconsole-key-v1 pair " SECRET " box=" BOX " client=" CLIENT, &k);
	CHECK(!strncmp(keys(&k, BOX, CLIENT), "f239b077", 8), "%s", why);
	CHECK(strstr(keys(&k, CLIENT, BOX), "another box"), "%s", why);
	CHECK(strstr(keys(&k, BOX, "AA:BB:CC:00:22:AC"), "another client"), "%s", why);
	parse("btconsole-key-v1 st " SECRET " client=C0:11:22:33:44:5F/static", &k);
	CHECK(strstr(keys(&k, BOX, "C0:11:22:33:44:5F"), "another client"), "public isn't static: %s", why);

	/* a master key, the secret that it makes for a box, and the link key of that for one client */
	for (i = 0; i < sizeof(no_master) / sizeof(no_master[0]); i++) {
		memset(master, 0x55, sizeof(master));
		CHECK(lk_master_parse(no_master[i].line, strlen(no_master[i].line), master, &why) < 0 && strstr(why, no_master[i].why),
		      "%s: \"%s\"", no_master[i].line, why);
		CHECK(!memcmp(master, none, sizeof(master)), "nothing left of it: %s", no_master[i].line);
	}
	CHECK(lk_master_parse("btconsole-master-key-v1 " SECRET "\n", 24 + 44 + 1, master, &why) == 0, "%s", why);
	CHECK(lk_master_line(master, line, &why) == 68 && !strcmp(line, "btconsole-master-key-v1 " SECRET), "%s", line);
	box = addr(BOX);
	parse("btconsole-key-v1 service " SECRET " box=" BOX, &k);
	lk_box_secret(master, &box, k.secret);
	CHECK(lk_line(&k, line, &why) && !strcmp(line, "btconsole-key-v1 service 7zvPM/UwdRsFC+Tla9cqqFAv651l8wDg1wxX2uHb2nU= box=" BOX), "%s", line);
	CHECK(!strncmp(keys(&k, BOX, CLIENT), "83f84337150a72e7c0704fdadecf69dd", 32), "%s", keys(&k, BOX, CLIENT));
	CHECK(lk_to_link_key(&k, &why) < 0, "for any client it isn't one link key");
	k.client = addr(CLIENT);
	k.has_client = 1;
	CHECK(lk_to_link_key(&k, &why) == 0 && lk_line(&k, line, &why) &&
	      !strcmp(line, "btconsole-link-key-v1 service g/hDNxUKcufAcE/a3s9p3Q== box=" BOX " client=" CLIENT), "%s", line);
	CHECK(!strcmp(keys(&k, BOX, CLIENT), "83f84337150a72e7c0704fdadecf69dd 00000000000000000000000000000000"), "the same link key, none for classic: %s",
	      keys(&k, BOX, CLIENT));
	CHECK(strstr(keys(&k, BOX, "AA:BB:CC:00:22:AC"), "another client"), "%s", why);
	CHECK(strstr(keys(&k, "AA:BB:CC:00:11:68", CLIENT), "another box"), "%s", why);

	printf("linkkey-test: %d checks, %d failed\n", checks, bad);
	return bad != 0;
}
