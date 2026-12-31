// SPDX-License-Identifier: GPL-2.0-or-later
/* What a classic link is encrypted with (src/link.c), and what the report and the access list make of it. */
#include <stdio.h>
#include <string.h>

#include "access.h"
#include "link.h"

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); bad++; } } while (0)

static uint8_t modes[CIPHER_HANDLES];

static void event(int code, int status, int handle, int mode)
{
	uint8_t p[] = { 4, code, 4, status, handle & 0xff, handle >> 8, mode };

	cipher_event(modes, p, sizeof(p));
}

/* A link with what each source says of it, as the box's report, parsed again. */
static struct link_info link_of(int le, int sc, int cipher, char *report, size_t len)
{
	struct link_info li = { .le = le, .encrypted = 1, .sc = sc, .mitm = 0, .keysize = 16, .cipher = cipher }, got;

	link_settle(&li);
	link_format(&li, report, len);
	link_parse(report, &got);
	return got;
}

int main(void)
{
	struct access_rule sc = { .sc = 1 };
	struct link_info li, ours = LINK_UNKNOWN;
	char r[200], what[128], why[512];
	uint8_t cut[] = { 4, 0x08, 4, 0, 1, 0 };

	event(0x08, 0, 1, 1);
	CHECK(modes[1] == CIPHER_E0 + 1, "E0");
	event(0x08, 0, 2, 2);
	CHECK(modes[2] == CIPHER_CCM + 1 && modes[1] == CIPHER_E0 + 1, "AES-CCM, another handle");
	event(0x08, 6, 1, 2);
	CHECK(modes[1] == CIPHER_E0 + 1, "a failed change changes nothing");
	event(0x08, 0, 2, 0);
	CHECK(!modes[2], "off");
	event(0x05, 0, 1, 0x13);
	CHECK(!modes[1], "gone: not the next link's");
	event(0x08, 0, 3, 2);
	event(0x03, 0, 3, 0);
	CHECK(!modes[3], "a new link with the handle");
	event(0x08, 0, 0x0eff, 1);
	CHECK(modes[0x0eff] == CIPHER_E0 + 1, "the highest handle");
	event(0x08, 0, 0x0fff, 1);	/* past the table: the address sanitizer's to see */
	cipher_event(modes, cut, sizeof(cut));
	CHECK(!modes[1], "cut short");

	/* the bug: a P-256 key from a pairing over LE, and a classic link with E0 */
	li = link_of(0, 1, CIPHER_E0, r, sizeof(r));
	CHECK(strstr(r, "encryption=legacy") && strstr(r, "cipher=e0"), "%s", r);
	CHECK(link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_WEAK && strstr(what, "E0"), "%s", what);
	CHECK(!access_link_ok(&sc, &li, why, sizeof(why)) && strstr(why, "E0"), "sc: %s", why);

	li = link_of(0, 1, CIPHER_CCM, r, sizeof(r));
	CHECK(strstr(r, "encryption=sc") && strstr(r, "cipher=aes-ccm"), "%s", r);
	CHECK(link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_GOOD, "%s", what);
	CHECK(access_link_ok(&sc, &li, why, sizeof(why)), "sc: %s", why);

	li = link_of(0, 1, -1, r, sizeof(r));
	CHECK(strstr(r, "encryption=yes") && !strstr(r, "cipher="), "%s", r);
	CHECK(link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_GOOD, "no warning for what isn't known: %s", what);
	CHECK(!access_link_ok(&sc, &li, why, sizeof(why)), "sc: a cipher that isn't known");

	li = link_of(0, 0, CIPHER_CCM, r, sizeof(r));
	CHECK(strstr(r, "encryption=legacy") && !access_link_ok(&sc, &li, why, sizeof(why)), "a P-192 key stays one: %s", r);

	li = link_of(1, 1, -1, r, sizeof(r));
	CHECK(strstr(r, "encryption=sc") && !strstr(r, "cipher=") && access_link_ok(&sc, &li, why, sizeof(why)), "LE: %s", r);

	/* a box from before says sc of a link that this client saw get E0 */
	link_parse("link=classic encryption=sc keysize=0 mitm=no", &li);
	ours.le = 0, ours.encrypted = 1, ours.cipher = CIPHER_E0;
	link_settle(&ours);
	link_merge(&ours, &li);
	CHECK(link_verdict(&ours, what, sizeof(what), why, sizeof(why)) == LINK_WEAK, "an old box: %s", what);

	/* and no adapter: nothing to watch, nothing known */
	CHECK(cipher_watching(77) < 0 && cipher_read(77) < 0, "no such adapter");
	cipher_unwatch(77);

	puts(bad ? "link-test: FAILED" : "link-test: ok");
	return bad != 0;
}
