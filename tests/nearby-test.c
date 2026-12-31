// SPDX-License-Identifier: GPL-2.0-or-later
/* What an advertisement says (src/nearby-read.c), and btconsole serve's lines about one. Run by make check. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nearby.h"

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct ble_dev rd(const void *p, size_t n)
{
	struct ble_dev d = { .rssi = 0 };
	uint8_t *copy = malloc(n ? n : 1);	/* its own size: a read past it is the sanitizer's to see */

	memcpy(copy, p, n);
	nearby_read(copy, n, &d);
	free(copy);
	return d;
}

int main(void)
{
	/* as btconsole serve advertises (share.c): its service, and the name in the scan response */
	static const uint8_t box[] = { 17, 0x07, 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5,
				       0x01, 0x00, 0x40, 0x6e, 7, 0x09, 'n', 'a', 'n', 'o', 'p', 'i' };
	static const uint8_t ffe0[] = { 2, 0x01, 0x06, 5, 0x03, 0x0a, 0x18, 0xe0, 0xff };
	static const uint8_t esc[] = { 5, 0x09, 'a', 0x1b, '[', 'b' };
	static const uint8_t cut[] = { 9, 0x09, 'a', 'b' }, shorter[] = { 3, 0x08, 'n', 'a' };
	uint8_t data[NEARBY_DATA], big[80];
	struct ble_dev d;
	char address[18], line[600];
	int random = -1, rssi = 0, i, k;
	size_t len;

	d = rd(box, sizeof(box));
	CHECK(d.profile && !strcmp(d.profile->name, BLE_SERVE_PROFILE), "the box's service");
	CHECK(!strcmp(d.name, "nanopi"), "its name: %s", d.name);
	nearby_read(shorter, sizeof(shorter), &d);
	CHECK(!strcmp(d.name, "nanopi"), "a shortened name replaced the whole one: %s", d.name);
	CHECK(d.profile != NULL, "the profile is kept over a report without services");
	d = rd(ffe0, sizeof(ffe0));
	CHECK(d.profile && d.profile == ble_profile_for_service("ffe0"), "a 16-bit service, the second of two");
	d = rd(esc, sizeof(esc));
	CHECK(!strcmp(d.name, "a?[b"), "an escape in a name: %s", d.name);
	d = rd(cut, sizeof(cut));
	CHECK(!d.name[0], "a field longer than the data");
	memset(big, 'x', sizeof(big));
	big[0] = 79;
	big[1] = 0x09;
	d = rd(big, sizeof(big));
	CHECK(strlen(d.name) == sizeof(d.name) - 1, "a long name is cut to %zu", strlen(d.name));
	rd("", 0);
	srand(1);
	for (i = 0; i < 100000; i++) {	/* anything at all: nothing read past its end */
		for (k = 0; k < 62; k++)
			big[k] = rand() % (k % 3 ? 256 : 20);
		rd(big, rand() % 63);
	}

	CHECK(nearby_line("found AA:BB:CC:DD:EE:0F random -61 020106", address, &random, &rssi, data, &len) == 0, "a line");
	CHECK(!strcmp(address, "AA:BB:CC:DD:EE:0F") && random == 1 && rssi == -61 && len == 3 && data[2] == 6, "its parts");
	CHECK(nearby_line("found AA:BB:CC:DD:EE:0F public 127 ", address, &random, &rssi, data, &len) == 0 && !random && !len,
	      "no data");
	CHECK(nearby_line("found AA:BB:CC:DD:EE:0F public -61 0", address, &random, &rssi, data, &len) < 0, "half a byte");
	CHECK(nearby_line("found AA:BB:CC:DD:EE:0F public -61 0g", address, &random, &rssi, data, &len) < 0, "not hex");
	CHECK(nearby_line("found AA:BB:CC:DD:EE:0F other -61 00", address, &random, &rssi, data, &len) < 0, "no address type");
	CHECK(nearby_line("found nonsense public -61 00", address, &random, &rssi, data, &len) < 0, "no address");
	CHECK(nearby_line("done", address, &random, &rssi, data, &len) < 0, "another line");
	k = snprintf(line, sizeof(line), "found AA:BB:CC:DD:EE:0F public -61 ");
	memset(line + k, '0', 512);
	line[k + 512] = 0;
	CHECK(nearby_line(line, address, &random, &rssi, data, &len) < 0, "more than fits");

	printf("nearby: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
