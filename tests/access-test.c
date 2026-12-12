// SPDX-License-Identifier: GPL-2.0-or-later
/* The access list (src/access.c): sessions as before, and forward=. Run by make check. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "access.h"

static int fails, checks;
static char path[] = "/tmp/access-test.XXXXXX";

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void file(const char *text)
{
	FILE *f = fopen(path, "w");

	fputs(text, f);
	fclose(f);
}

static int fwd(const char *peer, int udp, int port)
{
	struct access_rule r;

	return access_forward(path, peer, udp, port, &r);
}

int main(void)
{
	struct access_rule r;
	char buf[200];
	int fd = mkstemp(path);

	close(fd);
	unlink(path);

	/* no file: sessions as before, no forwards */
	CHECK(access_lookup(path, "AA:BB:CC:DD:EE:01", &r) == 1 && !strcmp(r.users, "*"), "no file: a session");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 0, 22), "no file: no forward");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:01", 0, 22, &r) == 0 && strstr(r.why, "nothing is forwarded"),
	      "no file: says why (%s)", r.why);

	file("aa:bb:cc:dd:ee:01   remco        sc forward=22/tcp,51820/udp\n"
	     "AA:BB:CC:DD:EE:02   -            forward=443/tcp\n"
	     "AA:BB:CC:DD:EE:03   *\n"
	     "AA:BB:CC:DD:EE:04   *            forward=8080/tcp command=/bin/cat {pty}\n"
	     "*                   *,!root      forward=53/udp\n");
	CHECK(fwd("AA:BB:CC:DD:EE:01", 0, 22), "01: 22/tcp");
	CHECK(fwd("AA:BB:CC:DD:EE:01", 1, 51820), "01: 51820/udp");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 1, 22), "01: not 22/udp");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 0, 2), "01: not 2/tcp (a prefix of 22)");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 1, 5182), "01: not 5182/udp (a prefix of 51820)");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:01", 0, 22, &r) == 1 && r.sc && !r.mitm, "01: sc comes along");
	CHECK(access_lookup(path, "AA:BB:CC:DD:EE:01", &r) == 1 && !strcmp(r.forced, "remco"), "01: its session as before");
	CHECK(fwd("AA:BB:CC:DD:EE:02", 0, 443), "02: no console, but 443/tcp");
	CHECK(access_lookup(path, "AA:BB:CC:DD:EE:02", &r) == 0, "02: no console");
	CHECK(!fwd("AA:BB:CC:DD:EE:03", 0, 22), "03: a line without forward= forwards nothing");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:03", 0, 22, &r) == 0 && strstr(r.why, "doesn't forward 22/tcp"),
	      "03: says why (%s)", r.why);
	CHECK(fwd("AA:BB:CC:DD:EE:04", 0, 8080), "04: forward= before command=");
	CHECK(access_lookup(path, "AA:BB:CC:DD:EE:04", &r) == 1 && !strcmp(r.command, "/bin/cat {pty}"),
	      "04: command= keeps the rest of the line (%s)", r.command);
	CHECK(fwd("AA:BB:CC:DD:EE:99", 1, 53), "*: 53/udp for the others");
	CHECK(!fwd("AA:BB:CC:DD:EE:99", 0, 22), "*: not 22/tcp");
	CHECK(access_describe(path, "AA:BB:CC:DD:EE:01", buf, sizeof(buf)) &&
	      !strcmp(buf, "remco sc forward=22/tcp,51820/udp"), "describe 01 (%s)", buf);
	CHECK(access_describe(path, "AA:BB:CC:DD:EE:02", buf, sizeof(buf)) &&
	      !strcmp(buf, "no (refused) forward=443/tcp"), "describe 02 (%s)", buf);

	/* a forward= that doesn't parse refuses everyone, sessions and forwards */
	static const char *bad[] = { "forward=22", "forward=22/sctp", "forward=0/tcp", "forward=65536/tcp",
				     "forward=22/tcp,", "forward=", "forward=-1/tcp", "forward=22/tcp forward=23/tcp",
				     "forward=x/tcp", "forward=22/tcp,,23/tcp" };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char text[200];

		snprintf(text, sizeof(text), "AA:BB:CC:DD:EE:05   *   %s\n*   *   forward=22/tcp\n", bad[i]);
		file(text);
		CHECK(!fwd("AA:BB:CC:DD:EE:09", 0, 22), "\"%s\": everyone's forwards refused", bad[i]);
		CHECK(access_lookup(path, "AA:BB:CC:DD:EE:09", &r) == 0, "\"%s\": everyone's sessions refused", bad[i]);
	}
	CHECK(!access_valid_forward("22/tcp,51820/udp") && !access_valid_forward("65535/udp"), "valid lists");
	CHECK(access_valid_forward("22/tcp 23/tcp") < 0 && access_valid_forward("") < 0, "invalid lists");

	/* access_set writes forward= so that it reads back */
	file("*   *\n");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:06", "-", "sc forward=22/tcp") == 0, "access_set");
	CHECK(fwd("AA:BB:CC:DD:EE:06", 0, 22) && !fwd("AA:BB:CC:DD:EE:07", 0, 22), "access_set: read back");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:08", "*", "forward=22") < 0, "access_set refuses a bad forward=");

	unlink(path);
	printf("%s access (%d checks)\n", fails ? "FAIL" : "ok   ", checks);
	return fails != 0;
}
