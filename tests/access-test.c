// SPDX-License-Identifier: GPL-2.0-or-later
/* The access list (src/access.c): sessions as before, and forward=. Run by make check. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "access.h"
#include "link.h"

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

static int fwd_as(const char *peer, const char *user, int udp, int port)
{
	struct access_rule r;

	return access_forward(path, peer, user, udp, port, &r);
}

#define fwd(peer, udp, port)	fwd_as(peer, "remco", udp, port)

static int lookup(const char *peer, const char *user, struct access_rule *r)
{
	return access_lookup(path, peer, user, r);
}

static char *slurp(void)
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
	struct access_rule r;
	char buf[200];
	int fd = mkstemp(path);

	close(fd);
	unlink(path);

	/* no file: sessions as before, no forwards */
	CHECK(lookup("AA:BB:CC:DD:EE:01", NULL, &r) == 1 && !strcmp(r.users, "*"), "no file: a session");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 0, 22), "no file: no forward");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:01", "remco", 0, 22, &r) == 0 && strstr(r.why, "nothing is forwarded"),
	      "no file: says why (%s)", r.why);

	file("aa:bb:cc:dd:ee:01   remco        sc forward=22/tcp,51820/udp\n"
	     "AA:BB:CC:DD:EE:02   -            forward=443/tcp\n"
	     "AA:BB:CC:DD:EE:0A   remco        noconsole forward=443/tcp\n"
	     "AA:BB:CC:DD:EE:03   *\n"
	     "AA:BB:CC:DD:EE:04   *            forward=8080/tcp command=/bin/cat {pty}\n"
	     "*                   *,!root      forward=53/udp\n");
	CHECK(fwd("AA:BB:CC:DD:EE:01", 0, 22), "01: 22/tcp");
	CHECK(fwd("AA:BB:CC:DD:EE:01", 1, 51820), "01: 51820/udp");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 1, 22), "01: not 22/udp");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 0, 2), "01: not 2/tcp (a prefix of 22)");
	CHECK(!fwd("AA:BB:CC:DD:EE:01", 1, 5182), "01: not 5182/udp (a prefix of 51820)");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:01", "remco", 0, 22, &r) == 1 && r.sc && !r.mitm, "01: sc comes along");
	CHECK(!fwd_as("AA:BB:CC:DD:EE:01", "ops", 0, 22), "01: not for another user");
	CHECK(!fwd_as("AA:BB:CC:DD:EE:01", NULL, 0, 22), "01: not without a user");
	CHECK(lookup("AA:BB:CC:DD:EE:01", NULL, &r) == 1 && !strcmp(r.forced, "remco"), "01: its session as before");
	CHECK(!fwd("AA:BB:CC:DD:EE:02", 0, 443), "02: a - line's forward= grants nothing now");
	CHECK(lookup("AA:BB:CC:DD:EE:02", NULL, &r) == 0, "02: no console");
	CHECK(access_old_forwards(path) == 1, "02: flagged");
	CHECK(fwd("AA:BB:CC:DD:EE:0A", 0, 443), "0A: noconsole, but 443/tcp for remco");
	CHECK(lookup("AA:BB:CC:DD:EE:0A", NULL, &r) == 0 && strstr(r.why, "noconsole"), "0A: no console (%s)", r.why);
	CHECK(lookup("AA:BB:CC:DD:EE:0A", "remco", &r) == 0, "0A: no console for remco either");
	CHECK(!fwd("AA:BB:CC:DD:EE:03", 0, 22), "03: a line without forward= forwards nothing");
	CHECK(access_forward(path, "AA:BB:CC:DD:EE:03", "remco", 0, 22, &r) == 0 && strstr(r.why, "doesn't forward 22/tcp"),
	      "03: says why (%s)", r.why);
	CHECK(fwd("AA:BB:CC:DD:EE:04", 0, 8080), "04: forward= before command=");
	CHECK(lookup("AA:BB:CC:DD:EE:04", NULL, &r) == 1 && !strcmp(r.command, "/bin/cat {pty}"),
	      "04: command= keeps the rest of the line (%s)", r.command);
	CHECK(fwd("AA:BB:CC:DD:EE:99", 1, 53), "*: 53/udp for the others");
	CHECK(!fwd("AA:BB:CC:DD:EE:99", 0, 22), "*: not 22/tcp");
	CHECK(!fwd_as("AA:BB:CC:DD:EE:99", "root", 1, 53), "*: not for root");
	CHECK(access_describe(path, "AA:BB:CC:DD:EE:01", buf, sizeof(buf)) &&
	      !strcmp(buf, "remco sc forward=22/tcp,51820/udp"), "describe 01 (%s)", buf);
	CHECK(access_describe(path, "AA:BB:CC:DD:EE:02", buf, sizeof(buf)) &&
	      !strcmp(buf, "refused forward=443/tcp (ignored: give it a user and noconsole)"), "describe 02 (%s)", buf);

	/* a forward= that doesn't parse refuses everyone, sessions and forwards */
	static const char *bad[] = { "forward=22", "forward=22/sctp", "forward=0/tcp", "forward=65536/tcp",
				     "forward=22/tcp,", "forward=", "forward=-1/tcp", "forward=22/tcp forward=23/tcp",
				     "forward=x/tcp", "forward=22/tcp,,23/tcp" };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char text[200];

		snprintf(text, sizeof(text), "AA:BB:CC:DD:EE:05   *   %s\n*   *   forward=22/tcp\n", bad[i]);
		file(text);
		CHECK(!fwd("AA:BB:CC:DD:EE:09", 0, 22), "\"%s\": everyone's forwards refused", bad[i]);
		CHECK(lookup("AA:BB:CC:DD:EE:09", NULL, &r) == 0, "\"%s\": everyone's sessions refused", bad[i]);
	}
	CHECK(!access_valid_forward("22/tcp,51820/udp") && !access_valid_forward("65535/udp"), "valid lists");
	CHECK(access_valid_forward("22/tcp 23/tcp") < 0 && access_valid_forward("") < 0, "invalid lists");

	/* access_set writes forward= so that it reads back */
	file("*   *\n");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:06", "remco", "noconsole sc forward=22/tcp") == 0, "access_set");
	CHECK(fwd("AA:BB:CC:DD:EE:06", 0, 22) && !fwd("AA:BB:CC:DD:EE:07", 0, 22), "access_set: read back");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:08", "*", "forward=22") < 0, "access_set refuses a bad forward=");

	/* several lines per device: the first that allows the user is the user's line */
	file("AA:BB:CC:DD:EE:10   remco        key sc forward=22/tcp\n"
	     "AA:BB:CC:DD:EE:10   ops,backup   forward=873/tcp\n"
	     "AA:BB:CC:DD:EE:11   remco        noconsole forward=22/tcp\n"
	     "AA:BB:CC:DD:EE:11   ops\n"
	     "AA:BB:CC:DD:EE:12   -\n"
	     "*                   *,!root\n");
	CHECK(lookup("AA:BB:CC:DD:EE:10", "remco", &r) == 1 && r.key && r.sc && r.line == 1 && r.nlines == 2, "10: remco, key");
	CHECK(lookup("AA:BB:CC:DD:EE:10", "ops", &r) == 1 && !r.key && !r.sc && r.line == 2, "10: ops, a password");
	CHECK(lookup("AA:BB:CC:DD:EE:10", "kim", &r) == 0 && strstr(r.why, "kim isn't allowed"),
	      "10: kim: its own lines, not the * line (%s)", r.why);
	CHECK(lookup("AA:BB:CC:DD:EE:10", NULL, &r) == 1 && r.line == 1 && r.nlines == 2 && r.anyforward,
	      "10: no name: the first line, and that there are others");
	CHECK(fwd_as("AA:BB:CC:DD:EE:10", "backup", 0, 873) && !fwd_as("AA:BB:CC:DD:EE:10", "backup", 0, 22) &&
	      fwd_as("AA:BB:CC:DD:EE:10", "remco", 0, 22) && !fwd_as("AA:BB:CC:DD:EE:10", "remco", 0, 873), "10: forward= per user");
	CHECK(lookup("AA:BB:CC:DD:EE:11", NULL, &r) == 1 && r.line == 4, "11: no name: the first line with a console");
	CHECK(lookup("AA:BB:CC:DD:EE:11", "remco", &r) == 0, "11: remco: forwards only");
	CHECK(lookup("AA:BB:CC:DD:EE:12", NULL, &r) == 0 && r.line == 5, "12: refused");
	CHECK(lookup("AA:BB:CC:DD:EE:99", "kim", &r) == 1 && r.line == 6, "99: the * line");
	CHECK(lookup("AA:BB:CC:DD:EE:99", "root", &r) == 0, "99: not root");
	CHECK(access_describe(path, "AA:BB:CC:DD:EE:10", buf, sizeof(buf)) &&
	      !strcmp(buf, "remco sc key forward=22/tcp; ops,backup forward=873/tcp"), "describe 10 (%s)", buf);

	/*
	 * One question for every way into a console, and one for the forwards: the user's own line,
	 * with what it asks of the link. A device's first line doesn't speak for its other users.
	 */
	{
		struct link_info legacy = { 0, 1, 0, 0, 16, -1, -1, 0, "" }, sc = { 0, 1, 1, 0, 16, -1, -1, 0, "" }, best = { 1, 1, 1, 1, 16, -1, -1, 0, "" };

		CHECK(access_console(path, "AA:BB:CC:DD:EE:10", "remco", &legacy, &r) == -1 && strstr(r.why, "Secure Connections"),
		      "10: remco's line has sc: not over a legacy link (%s)", r.why);
		CHECK(access_console(path, "AA:BB:CC:DD:EE:10", "remco", &sc, &r) == 1 && r.line == 1, "10: remco over sc");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:10", "ops", &legacy, &r) == 1 && r.line == 2,
		      "10: ops' line asks nothing of the link, whatever the first line says");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:10", "kim", &best, &r) == 0, "10: kim has no line");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:11", "remco", &best, &r) == 0, "11: remco: forwards only, no console");
		CHECK(access_forwarder(path, "AA:BB:CC:DD:EE:11", "remco", &best, &r) == 1 && r.noconsole, "11: remco may forward");
		CHECK(access_forwarder(path, "AA:BB:CC:DD:EE:10", "remco", &legacy, &r) == -1, "10: remco's forwards: sc too");

		/* the pattern SECURITY.md gives: everyone but root, and root over a better pairing */
		file("AA:BB:CC:DD:EE:20   *,!root\n"
		     "AA:BB:CC:DD:EE:20   root         sc\n"
		     "AA:BB:CC:DD:EE:21   kim\n"
		     "AA:BB:CC:DD:EE:21   admin        nopasswd mitm\n");
		CHECK(lookup("AA:BB:CC:DD:EE:20", NULL, &r) == 1 && r.line == 1 && r.nlines == 2 && !r.sc,
		      "20: the first line asks nothing of the link");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:20", "root", &legacy, &r) == -1, "20: root, typed at the prompt, legacy link");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:20", "root", &sc, &r) == 1 && r.line == 2, "20: root over sc");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:20", "kim", &legacy, &r) == 1 && r.line == 1, "20: kim over anything");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:21", "admin", &sc, &r) == -1 && strstr(r.why, "authenticated"),
		      "21: admin has nopasswd and mitm: not over Just Works (%s)", r.why);
		CHECK(access_console(path, "AA:BB:CC:DD:EE:21", "admin", &best, &r) == 1 && r.nopasswd, "21: admin, authenticated");
		file("AA:BB:CC:DD:EE:10   remco        sc key forward=22/tcp\n"
		     "AA:BB:CC:DD:EE:10   ops,backup   forward=873/tcp\n"
		     "AA:BB:CC:DD:EE:11   remco        noconsole forward=22/tcp\n"
		     "AA:BB:CC:DD:EE:11   ops\n"
		     "AA:BB:CC:DD:EE:12   -\n"
		     "*                   *,!root\n");
	}

	/* a link with a given key: @NAME lines, and what its address counts for */
	{
		struct link_info own = { 1, 1, 1, 1, 16, -1, 1, 0, "laptop" }, all = { 1, 1, 1, 1, 16, -1, 1, 1, "office" };
		struct link_info pair = { 1, 1, 1, 1, 16, -1, 0, 0, "" };
		char o[ACCESS_WHO], a[ACCESS_WHO], p[ACCESS_WHO];

		access_who(o, "AA:BB:CC:DD:EE:50", &own);
		access_who(a, "AA:BB:CC:DD:EE:50", &all);
		access_who(p, "AA:BB:CC:DD:EE:50", &pair);
		CHECK(!strcmp(p, "AA:BB:CC:DD:EE:50") && !strcmp(o, "AA:BB:CC:DD:EE:50@laptop"), "who: %s %s", p, o);
		file("AA:BB:CC:DD:EE:50   root\n"
		     "@office              ops   given\n"
		     "@laptop              kim\n");
		CHECK(access_console(path, o, "root", &own, &r) == 1, "a key of its own: its address counts (%s)", r.why);
		CHECK(access_console(path, o, "kim", &own, &r) == 1 && r.line == 3, "and its key's name");
		CHECK(access_console(path, o, "ops", &own, &r) == 0, "but not another key's");
		CHECK(access_console(path, a, "root", &all, &r) == 0, "a key for any client: its address lets nobody in");
		CHECK(access_console(path, a, "ops", &all, &r) == 1 && r.given, "its key's name does");
		CHECK(access_console(path, p, "ops", &pair, &r) == 0 && access_console(path, p, "root", &pair, &r) == 1, "a pairing");
		file("AA:BB:CC:DD:EE:50   -\n@office   *\n");
		CHECK(access_console(path, a, "ops", &all, &r) == 0 && r.deny, "a - for the address refuses it still");
		file("@Office   *\n");
		CHECK(lookup(a, NULL, &r) == 0, "a key's name is as it is written");
		file("*   kim   given\n");
		CHECK(access_console(path, a, "kim", &all, &r) == 1, "given, over a given key's link");
		CHECK(access_console(path, p, "kim", &pair, &r) == -1 && strstr(r.why, "given key"), "and over a pairing's (%s)", r.why);
		CHECK(access_set(path, "@office", "ops", "given") == 0 && strstr(slurp(), "@office") && lookup(a, "ops", &r) == 1, "allow @office");
		CHECK(access_unset(path, "@office") == 1 && !strstr(slurp(), "@office"), "unlist @office");
		file("@   *\n@a*b *\n");
		CHECK(lookup("AA:BB:CC:DD:EE:51", NULL, &r) != 1, "not names");
	}

	/* a "-" for the device refuses it, beside other lines of its own and after a "*" line too */
	{
		struct link_info any = { 0, 1, 1, 1, 16, -1, -1, 0, "" };

		file("*                   *\n"
		     "AA:BB:CC:DD:EE:30   remco\n"
		     "AA:BB:CC:DD:EE:30   -\n"
		     "AA:BB:CC:DD:EE:31   -\n");
		CHECK(lookup("AA:BB:CC:DD:EE:30", NULL, &r) == 0 && r.deny, "30: a - beside a line that lets remco in");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:30", "remco", &any, &r) == 0, "30: remco too");
		CHECK(access_forwarder(path, "AA:BB:CC:DD:EE:30", "remco", &any, &r) == 0, "30: and no forwards");
		CHECK(lookup("AA:BB:CC:DD:EE:31", NULL, &r) == 0 && r.deny && r.line == 4, "31: a - after the * line");
		CHECK(lookup("AA:BB:CC:DD:EE:32", "kim", &r) == 1, "32: the * line, for a device with no line");
		/* a line for everyone beside a user's own: that user's line is the user's */
		file("AA:BB:CC:DD:EE:40   backup       noconsole forward=873/tcp\n"
		     "AA:BB:CC:DD:EE:40   *\n"
		     "AA:BB:CC:DD:EE:41   root         sc mitm\n"
		     "AA:BB:CC:DD:EE:41   admin        mitm\n");
		CHECK(lookup("AA:BB:CC:DD:EE:40", NULL, &r) == 1 && !r.prompt && r.nlines == 2, "40: the * line, and there are others");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:40", "backup", &any, &r) == 0, "40: backup has forwards only");
		CHECK(access_console(path, "AA:BB:CC:DD:EE:40", "kim", &any, &r) == 1, "40: kim, by the * line");
		/* before a name: is there anyone its lines would let in over this link? */
		{
			struct link_info jw = { 0, 1, 1, 0, 16, -1, -1, 0, "" };
			char why[160];

			CHECK(!access_console_any(path, "AA:BB:CC:DD:EE:41", &jw, why, sizeof(why)) && strstr(why, "authenticated"),
			      "41: no line takes a Just Works link (%s)", why);
			CHECK(access_console_any(path, "AA:BB:CC:DD:EE:41", &any, why, sizeof(why)), "41: an authenticated link");
			CHECK(access_console_any(path, "AA:BB:CC:DD:EE:40", &jw, why, sizeof(why)), "40: the * line takes any");
		}
		file("AA:BB:CC:DD:EE:10   remco        sc key forward=22/tcp\n"
		     "AA:BB:CC:DD:EE:10   ops,backup   forward=873/tcp\n"
		     "AA:BB:CC:DD:EE:11   remco        noconsole forward=22/tcp\n"
		     "AA:BB:CC:DD:EE:11   ops\n"
		     "AA:BB:CC:DD:EE:12   -\n"
		     "*                   *,!root\n");
	}

	/* before any login: is there anything to forward? */
	CHECK(access_forward_wanted(path, "AA:BB:CC:DD:EE:10", 1, buf, sizeof(buf)), "10: -L, there's a forward=");
	CHECK(!access_forward_wanted(path, "AA:BB:CC:DD:EE:99", 1, buf, sizeof(buf)) && strstr(buf, "no forward="),
	      "99: -L only, none (%s)", buf);
	CHECK(access_forward_wanted(path, "AA:BB:CC:DD:EE:99", 0, buf, sizeof(buf)), "99: -R");
	CHECK(!access_forward_wanted(path, "AA:BB:CC:DD:EE:12", 0, buf, sizeof(buf)), "12: refused, -R too");
	unlink(path);
	CHECK(!access_forward_wanted(path, "AA:BB:CC:DD:EE:12", 1, buf, sizeof(buf)) &&
	      access_forward_wanted(path, "AA:BB:CC:DD:EE:12", 0, buf, sizeof(buf)), "no file: -R, not -L");

	/* the options' rules */
	static const char *wrong[] = { "*   key", "-   key", "remco   key nopasswd", "-   noconsole",
				       "*   noconsole command=/bin/sh", "remco   nopasswd noconsole" };
	for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		char text[200];

		snprintf(text, sizeof(text), "AA:BB:CC:DD:EE:20   %s\n", wrong[i]);
		file(text);
		CHECK(lookup("AA:BB:CC:DD:EE:20", "remco", &r) == 0 && r.line == 0, "\"%s\" doesn't parse", wrong[i]);
	}
	file("AA:BB:CC:DD:EE:20   *,!root   key\n");
	CHECK(lookup("AA:BB:CC:DD:EE:20", "kim", &r) == 1 && r.key, "*,!root key: anyone but root, with a key");

	/* the name prompt (session.c): a single name, but other lines, still asks */
	file("AA:BB:CC:DD:EE:21   remco   key\nAA:BB:CC:DD:EE:21   ops\n");
	CHECK(lookup("AA:BB:CC:DD:EE:21", NULL, &r) == 1 && r.forced[0] && r.nlines == 2, "21: forced, but two lines");

	/* access_set: a line per user */
	file("# comment\n"
	     "AA:BB:CC:DD:EE:30   -\n"
	     "*                   *,!root\n");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "remco", "key") == 0, "set 30 remco");
	CHECK(!strcmp(slurp(), "# comment\nAA:BB:CC:DD:EE:30   remco        key\n*                   *,!root\n"),
	      "set 30 remco: replaces the - line\n%s", slurp());
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "ops", "") == 0, "set 30 ops");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "*,!root", "") == 0, "set 30 *,!root");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "kim", "sc") == 0, "set 30 kim");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "remco", "key sc") == 0, "set 30 remco again");
	CHECK(!strcmp(slurp(), "# comment\n"
			       "AA:BB:CC:DD:EE:30   remco        key sc\n"
			       "AA:BB:CC:DD:EE:30   ops\n"
			       "AA:BB:CC:DD:EE:30   kim          sc\n"
			       "AA:BB:CC:DD:EE:30   *,!root\n"
			       "*                   *,!root\n"),
	      "a line per user, the catch-all last, remco replaced in place\n%s", slurp());
	CHECK(access_set(path, "AA:BB:CC:DD:EE:31", "ops", "") == 0, "set 31");
	CHECK(strstr(slurp(), "AA:BB:CC:DD:EE:31   ops\n*                   *,!root\n"),
	      "a new device goes before *\n%s", slurp());
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "-", "") == 0, "deny 30");
	CHECK(!strcmp(slurp(), "# comment\n"
			       "AA:BB:CC:DD:EE:30   -\n"
			       "AA:BB:CC:DD:EE:31   ops\n"
			       "*                   *,!root\n"),
	      "deny: one - line for all of them\n%s", slurp());
	CHECK(access_unset(path, "AA:BB:CC:DD:EE:31") == 1 && access_unset(path, "AA:BB:CC:DD:EE:31") == 0, "unset 31");
	CHECK(access_set(path, "AA:BB:CC:DD:EE:30", "remco", "") == 0 && access_set(path, "AA:BB:CC:DD:EE:30", "ops", "") == 0 &&
	      access_unset(path, "aa:bb:cc:dd:ee:30") == 1 && !strcmp(slurp(), "# comment\n*                   *,!root\n"),
	      "unset: all of its lines\n%s", slurp());

	unlink(path);
	printf("%s access (%d checks)\n", fails ? "FAIL" : "ok   ", checks);
	return fails != 0;
}
