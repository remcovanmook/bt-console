// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What an advertisement says, for a scan that doesn't go through bluetoothd (nearby.c). Apart
 * from it so that the unit test (tests/nearby-test.c) needs no adapter: the bytes come from
 * anyone in range.
 */
#include <stdio.h>
#include <string.h>

#include "nearby.h"
#include "util.h"

/* A service's UUID, as it is on air (the last byte first), 2 or 16 bytes. */
static void service(const uint8_t *p, size_t len, struct ble_dev *d)
{
	uint8_t u[16];
	char s[37];
	int i;

	if (d->profile)
		return;
	if (len == 2) {
		snprintf(s, sizeof(s), "%02x%02x", p[1], p[0]);
	} else {
		for (i = 0; i < 16; i++)
			u[i] = p[15 - i];
		uuid_str(u, s);
	}
	d->profile = ble_profile_for_service(s);
}

void nearby_read(const uint8_t *data, size_t len, struct ble_dev *d)
{
	size_t i, k;

	/* fields of length, type, value; the length counts the type */
	for (i = 0; i + 1 < len && data[i]; i += data[i] + 1u) {
		const uint8_t *v = data + i + 2;
		size_t vl = data[i] - 1u, unit;

		if (i + 1 + data[i] > len)
			break;
		switch (data[i + 1]) {
		case 0x02: case 0x03:	/* services, 16-bit: some, all */
		case 0x06: case 0x07:	/* 128-bit */
			unit = data[i + 1] < 0x04 ? 2 : 16;
			for (k = 0; k + unit <= vl; k += unit)
				service(v + k, unit, d);
			break;
		case 0x08: case 0x09:	/* its name: shortened, whole */
			if (!vl || (data[i + 1] == 0x08 && strlen(d->name) >= vl))
				break;	/* a shortened one doesn't replace the whole */
			if (vl > sizeof(d->name) - 1)
				vl = sizeof(d->name) - 1;
			memcpy(d->name, v, vl);
			d->name[vl] = 0;
			text_clean(d->name);
			break;
		}
	}
}

int nearby_line(const char *line, char address[18], int *random, int *rssi, uint8_t *data, size_t *len)
{
	char type[8];
	bdaddr_t ba;
	int at = 0;

	if (sscanf(line, "found %17s %7s %d %n", address, type, rssi, &at) != 3 || !at || str2ba(address, &ba) < 0)
		return -1;
	if (!strcmp(type, "random"))
		*random = 1;
	else if (!strcmp(type, "public"))
		*random = 0;
	else
		return -1;
	for (*len = 0, line += at; *line; line += 2) {
		int hi = bt_hex(line[0]), lo = hi < 0 ? -1 : bt_hex(line[1]);

		if (lo < 0 || *len == NEARBY_DATA)
			return -1;
		data[(*len)++] = (uint8_t)(hi << 4 | lo);
	}
	return 0;
}
