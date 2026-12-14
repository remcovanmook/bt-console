// SPDX-License-Identifier: GPL-2.0-or-later
/* The client's hosts file (src/hosts.c): both forms, the LE file's, and saving. Run by make check. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hosts.h"

static int fails, checks;
static char dir[] = "/tmp/hosts-test.XXXXXX";
static char path[256], old[256];

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void file(const char *p, const char *text)
{
	FILE *f = fopen(p, "w");

	fputs(text, f);
	fclose(f);
}

static char *slurp(const char *p)
{
	static char buf[4096];
	FILE *f = fopen(p, "r");
	size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;

	if (f)
		fclose(f);
	buf[n] = 0;
	return buf;
}

static int count_fn(const struct host *h, void *ud)
{
	(*(int *)ud)++;
	return 0;
}

int main(void)
{
	struct host h;
	char *s;
	int n;

	if (!mkdtemp(dir))
		return 1;
	snprintf(path, sizeof(path), "%s/.btconsole/hosts", dir);
	snprintf(old, sizeof(old), "%s/old-hosts", dir);

	/* nothing yet */
	CHECK(!hosts_lookup(path, old, "box", &h), "found in no file");

	/* the LE file alone */
	file(old, "# comment\nairc 11:22:33:44:55:66 random airconsole\nbox aa-bb-cc-dd-ee-ff public\nwin 01:02:03:04:05:06 nus\n");
	CHECK(hosts_lookup(path, old, "AIRC", &h), "airc in the LE file");
	CHECK(!strcmp(h.le, "11:22:33:44:55:66") && h.le_random == 1 && !strcmp(h.profile, "airconsole") && !h.classic[0],
	      "airc: le=%s random=%d profile=%s", h.le, h.le_random, h.profile);
	CHECK(hosts_lookup(path, old, "win", &h) && h.le_random == -1 && !strcmp(h.profile, "nus"), "Windows form");

	/* saving creates the file; the short form is read; the LE file fills in */
	host_init(&h, "box");
	snprintf(h.classic, sizeof(h.classic), "AA:BB:CC:DD:EE:FF");
	CHECK(hosts_save(path, &h) == 0, "save into a new file");
	s = slurp(path);
	CHECK(strstr(s, "box              classic=AA:BB:CC:DD:EE:FF\n") != NULL, "new line: %s", s);
	file(path, "# mine\nnano  AA:BB:CC:DD:EE:01 7   # the NanoPi\nbox classic=AA:BB:CC:DD:EE:FF  future=1 # keep\n");
	CHECK(hosts_lookup(path, old, "nano", &h) && !strcmp(h.classic, "AA:BB:CC:DD:EE:01") && h.channel == 7 && !h.le[0],
	      "short form");
	CHECK(hosts_lookup(path, old, "box", &h) && !strcmp(h.le, "AA:BB:CC:DD:EE:FF") && h.le_random == 0 &&
	      !strcmp(h.other, "future=1"), "merged: le=%s other=%s", h.le, h.other);

	/* saving rewrites the one line, keeps unknown keys and the comment */
	snprintf(h.last, sizeof(h.last), "l2cap");
	h.l2cap_ms = 310;
	CHECK(hosts_save(path, &h) == 0, "save");
	s = slurp(path);
	CHECK(strstr(s, "# mine\nnano  AA:BB:CC:DD:EE:01 7   # the NanoPi\n") == s, "others untouched: %s", s);
	CHECK(strstr(s, "box              classic=AA:BB:CC:DD:EE:FF le=AA:BB:CC:DD:EE:FF/public last=l2cap l2cap_ms=310 future=1    # keep\n"),
	      "rewritten: %s", s);
	/* a short-form line becomes the long form */
	CHECK(hosts_lookup(path, NULL, "nano", &h), "nano");
	h.rfcomm_ms = 1150;
	hosts_save(path, &h);
	CHECK(hosts_lookup(path, NULL, "nano", &h) && h.channel == 7 && h.rfcomm_ms == 1150, "nano again");
	CHECK(strstr(slurp(path), "nano             classic=AA:BB:CC:DD:EE:01 channel=7 rfcomm_ms=1150    # the NanoPi\n"),
	      "long form: %s", slurp(path));

	/* each: the new file, then the LE file's names it doesn't have */
	n = 0;
	hosts_each(path, old, count_fn, &n);
	CHECK(n == 4, "each: %d entries (nano, box, airc, win)", n);

	/* a macOS ID stays as it is */
	file(old, "mac 6F1C2B3A-0000-4000-8000-123456789ABC\n");
	CHECK(hosts_lookup(NULL, old, "mac", &h) && !strcmp(h.le, "6F1C2B3A-0000-4000-8000-123456789ABC"), "ID: %s", h.le);

	/* several identity=, kept in order through a save */
	file(path, "lab classic=AA:BB:CC:DD:EE:02 identity=~/.ssh/a identity=root:~/.ssh/b user=ops\n");
	CHECK(hosts_lookup(path, NULL, "lab", &h) && h.nidentity == 2 && !strcmp(h.identity[0], "~/.ssh/a") &&
	      !strcmp(h.identity[1], "root:~/.ssh/b"), "identities: %d", h.nidentity);
	h.rfcomm_ms = 900;
	CHECK(hosts_save(path, &h) == 0, "save lab");
	CHECK(strstr(slurp(path), " user=ops identity=~/.ssh/a identity=root:~/.ssh/b ") != NULL, "saved: %s", slurp(path));

	printf("hosts-test: %d checks, %d failed\n", checks, fails);
	if (!fails) {
		unlink(path);
		unlink(old);
		snprintf(path, sizeof(path), "%s/.btconsole", dir);
		rmdir(path);
		rmdir(dir);
	}
	return fails != 0;
}
