// SPDX-License-Identifier: GPL-2.0-or-later
/* The given keys' files and which side a machine is (src/givenkeys.c). Run by make check. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "givenkeys.h"

static int fails, checks;
static char top[] = "/tmp/givenkeys-test.XXXXXX", dir[64], store[64], said[2000];

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define SECRET	"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
#define BOX	"AA:BB:CC:00:11:67"
#define LAPTOP	"AA:BB:CC:00:22:AB"
#define OTHER	"AA:BB:CC:00:33:13"

static void say(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(void *ud, const char *fmt, ...)
{
	size_t n = strlen(said);
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(said + n, sizeof(said) - n, fmt, ap);
	va_end(ap);
}

static void put(const char *name, const char *text, mode_t mode)
{
	char path[200];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "w");
	fputs(text, f);
	fclose(f);
	chmod(path, mode);
}

static struct lk_addr at(const char *s)
{
	struct lk_addr a;
	const char *why;

	if (lk_addr_parse(s, &a, &why) < 0)
		exit(2);
	return a;
}

static struct lk_key key(const char *line)
{
	struct lk_key k;
	const char *why = "";

	if (lk_parse(line, strlen(line), &k, &why) < 0) {
		printf("%s: %s\n", line, why);
		exit(2);
	}
	return k;
}

static char *slurp(const char *path)
{
	static char buf[4096];
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;

	if (f)
		fclose(f);
	buf[n] = 0;
	return buf;
}

int main(void)
{
	struct lk_addr box = at(BOX), laptop = at(LAPTOP), other = at(OTHER), fixed = at("C0:11:22:33:44:55/static");
	struct lk_key both = key("btconsole-key-v1 both " SECRET " box=" BOX " client=" LAPTOP);
	struct lk_key anyclient = key("btconsole-key-v1 office " SECRET " box=" BOX);
	struct lk_key anybox = key("btconsole-key-v1 mine " SECRET " client=" LAPTOP);
	struct lk_key bench = key("btconsole-key-v1 bench " SECRET);
	struct link_info li = LINK_UNKNOWN;
	uint8_t a[16], b[16], c[16];
	char path[300], file[100], name[LK_NAME_MAX + 1], adapter[18], sum[17];
	int n, is_static;
	struct stat st;
	struct gk *g;

	if (!mkdtemp(top))
		return 2;
	snprintf(dir, sizeof(dir), "%s/keys.d", top);
	snprintf(store, sizeof(store), "%s/store", top);

	/* ---- which side ---- */
	CHECK(gk_role(&both, &box) == GK_BOX && gk_role(&both, &laptop) == GK_CLIENT && gk_role(&both, &other) == GK_NOT_OURS, "both");
	CHECK(gk_role(&anyclient, &box) == GK_BOX_ANY && gk_role(&anyclient, &laptop) == GK_KEPT, "any client");
	CHECK(gk_role(&anybox, &laptop) == GK_KEPT && gk_role(&anybox, &box) == GK_BOX, "any box");
	CHECK(gk_role(&bench, &box) == GK_BOX_ANY, "any and any");

	/* the two sides make the same link key, also from a key that doesn't say who they are */
	CHECK(gk_link_key(&both, GK_BOX, &box, &laptop, a) == 0 && gk_link_key(&both, GK_CLIENT, &laptop, &box, b) == 0 &&
	      !memcmp(a, b, 16), "the same at both ends");
	CHECK(gk_link_key(&anyclient, GK_BOX_ANY, &box, &laptop, c) == 0 && !memcmp(a, c, 16), "and for any client");
	CHECK(gk_link_key(&anyclient, GK_BOX_ANY, &box, &other, c) == 0 && memcmp(a, c, 16), "another client, another key");
	CHECK(gk_link_key(&both, GK_BOX, &box, &other, c) < 0, "not for a client it isn't for");
	CHECK(gk_link_key(&bench, GK_KEPT, &box, &other, c) < 0, "not for one that is only kept");

	/* ---- the directory ---- */
	g = gk_load(dir, &n, say, NULL);
	CHECK(!g && !n && !said[0], "no directory: no keys, and nothing to say (%s)", said);
	gk_file_name(file, sizeof(file), &both, 0);
	CHECK(!strcmp(file, "both.key") && gk_save(dir, file, &both) == 0, "saved as %s", file);
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "0600");
	CHECK(stat(dir, &st) == 0 && (st.st_mode & 0777) == 0700, "its directory 0700");
	gk_file_name(file, sizeof(file), &both, 1);
	CHECK(!strcmp(file, "both+AABBCC001167.key"), "bound: %s", file);

	put("a-comment.key", "# the office's\n\nbtconsole-key-v1 office " SECRET " box=" BOX "\n", 0600);
	put("open.key", "btconsole-key-v1 open " SECRET "\n", 0644);
	put("two.key", "btconsole-key-v1 one " SECRET "\nbtconsole-key-v1 two " SECRET "\n", 0600);
	put("bad.key", "btconsole-key-v1 bad AAAA\n", 0600);
	put("empty.key", "", 0600);
	put("notes.txt", "not a key", 0644);
	put(".hidden.key", "not a key", 0644);
	snprintf(path, sizeof(path), "%s/link.key", dir);
	CHECK(symlink("both.key", path) == 0, "symlink");
	g = gk_load(dir, &n, say, NULL);
	CHECK(n == 2 && !strcmp(g[0].k.name, "office") && !strcmp(g[1].k.name, "both"), "two good ones, in the files' order (%d)", n);
	CHECK(strstr(said, "open.key: ignored") && strstr(said, "chmod 600"), "one that others can read (%s)", said);
	CHECK(strstr(said, "two.key: ignored") && strstr(said, "bad.key: ignored") && strstr(said, "empty.key: ignored") &&
	      strstr(said, "link.key: ignored"), "two in one, a bad one, none, a link");
	CHECK(!strstr(said, "notes") && !strstr(said, "hidden") && !strstr(said, SECRET), "other files; never the secret");
	gk_free(g, n);
	chmod(dir, 0777);
	said[0] = 0;
	g = gk_load(dir, &n, say, NULL);
	CHECK(!g && !n && strstr(said, "nobody else may write"), "a directory that others can write in (%s)", said);
	chmod(dir, 0700);

	/* ---- the stored keys ---- */
	CHECK(!gk_paired(store, BOX, LAPTOP) && gk_stored(store, BOX, LAPTOP, c) < 0, "nothing yet");
	CHECK(gk_write_info(store, BOX, &laptop, a) == 0 && gk_stored(store, BOX, LAPTOP, c) == 0 && !memcmp(a, c, 16) &&
	      gk_paired(store, BOX, LAPTOP), "written and read");
	snprintf(path, sizeof(path), "%s/" BOX "/" LAPTOP "/info", store);
	CHECK(strstr(slurp(path), "[General]\nAddressType=public\n") && strstr(slurp(path), "Authenticated=3\nEncSize=16\nEDiv=0\nRand=0\n") &&
	      strstr(slurp(path), "[SlaveLongTermKey]"), "%s", slurp(path));
	CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "0600");
	{	/* what bluetoothd had there stays; its keys don't */
		FILE *f = fopen(path, "w");

		fputs("[General]\nName=Laptop\nAddressType=static\nTrusted=true\n\n[LinkKey]\nKey=00112233445566778899AABBCCDDEEFF\nType=4\n\n"
		      "[LongTermKey]\nKey=FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\n\n[ConnectionParameters]\nMinInterval=6", f);
		fclose(f);
	}
	CHECK(gk_write_info(store, BOX, &laptop, a) == 0, "merged");
	CHECK(strstr(slurp(path), "Name=Laptop") && strstr(slurp(path), "Trusted=true") && strstr(slurp(path), "MinInterval=6\n") &&
	      strstr(slurp(path), "AddressType=public") && !strstr(slurp(path), "static"), "%s", slurp(path));
	CHECK(!strstr(slurp(path), "[LinkKey]") && !strstr(slurp(path), "FFFFFFFF") && !strstr(slurp(path), "001122"), "%s", slurp(path));
	CHECK(gk_stored(store, BOX, LAPTOP, c) == 0 && !memcmp(a, c, 16), "and the key is this one");

	/* ---- is a stored key a given one? ---- */
	li.le = 1;
	gk_facts(&li, dir, store, BOX, LAPTOP);
	CHECK(li.given == 1 && !strcmp(li.key, "office") && li.anyclient, "%d %s %d", li.given, li.key, li.anyclient);
	snprintf(path, sizeof(path), "%s/a-comment.key", dir);
	unlink(path);
	gk_facts(&li, dir, store, BOX, LAPTOP);
	CHECK(li.given == 1 && !strcmp(li.key, "both") && !li.anyclient, "%d %s %d", li.given, li.key, li.anyclient);
	b[0] ^= 1;
	gk_write_info(store, BOX, &laptop, b);
	gk_facts(&li, dir, store, BOX, LAPTOP);
	CHECK(li.given == 0 && !li.key[0], "a pairing's key in its place isn't given");
	b[0] ^= 1;
	gk_write_info(store, BOX, &laptop, b);
	li.le = 0;
	gk_facts(&li, dir, store, BOX, LAPTOP);
	CHECK(li.given == 0, "nor is a classic link's");
	li.le = 1;
	gk_write_info(store, LAPTOP, &box, b);
	gk_facts(&li, dir, store, LAPTOP, BOX);
	CHECK(li.given == 1 && !li.anyclient, "the client's side");
	gk_file_name(file, sizeof(file), &anyclient, 0);
	gk_save(dir, file, &anyclient);
	CHECK(gk_link_key(&anyclient, GK_BOX_ANY, &box, &fixed, c) == 0 && gk_write_info(store, BOX, &fixed, c) == 0, "a static address");
	gk_facts(&li, dir, store, BOX, "C0:11:22:33:44:55");
	CHECK(li.given == 1 && li.anyclient && !strcmp(li.key, "office"), "a client with a static address");
	CHECK(gk_write_info(store, BOX, &laptop, NULL) == 0 && !gk_paired(store, BOX, LAPTOP), "taken out");
	CHECK(gk_write_info(store, BOX, &other, NULL) == 0, "one that isn't there");
	gk_sum(a, sum);
	CHECK(strlen(sum) == 16 && strcmp(sum, "0001020304050607"), "a sum: %s", sum);

	/* ---- the client's list ---- */
	snprintf(path, sizeof(path), "%s/given", top);
	CHECK(gk_boxes_write(path, dir, &box, 1) == 0 && stat(path, &st) < 0, "the box has no boxes: no list");
	CHECK(gk_boxes_write(path, dir, &laptop, 1) == 0 && stat(path, &st) == 0 && (st.st_mode & 0777) == 0644, "the client's, for anyone to read");
	CHECK(!strstr(slurp(path), SECRET) && strstr(slurp(path), BOX " both " LAPTOP), "%s", slurp(path));
	CHECK(gk_boxes_find(path, "aa:bb:cc:00:11:67", name, &is_static, adapter) && !strcmp(name, "both") && !is_static &&
	      !strcmp(adapter, LAPTOP), "found");
	CHECK(!gk_boxes_find(path, OTHER, name, &is_static, adapter), "another box isn't");
	CHECK(gk_random(&bench) == 0 && memcmp(bench.secret, both.secret, 32), "random");

	snprintf(path, sizeof(path), "rm -rf %s", top);
	if (system(path)) { }
	printf("givenkeys-test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
