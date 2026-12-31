// SPDX-License-Identifier: GPL-2.0-or-later
/* Which adapters: all, hciN, or an address (adapter.h). */
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "adapter.h"

int parse_adapter(const char *s, struct adapter_sel *a)
{
	unsigned long n;
	char *end;

	memset(a, 0, sizeof(*a));
	a->name = s;
	if (str2ba(s, &a->addr) == 0) {
		a->by_addr = 1;
		return 0;
	}
	if (strncmp(s, "hci", 3))
		return -1;
	n = strtoul(s + 3, &end, 10);
	if (end == s + 3 || *end || n >= HCI_DEV_NONE)
		return -1;
	a->index = n;
	return 0;
}

int index_address(uint16_t index, bdaddr_t *ba)
{
	struct hci_dev_info di;
	int fd, r;

	memset(&di, 0, sizeof(di));
	di.dev_id = index;
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	r = ioctl(fd, HCIGETDEVINFO, &di);
	close(fd);
	if (r < 0)
		return -1;
	*ba = di.bdaddr;
	return 0;
}

int adapter_selected(const struct adapter_sel *a, uint16_t index)
{
	bdaddr_t ba;

	if (!a->name)
		return 1;
	if (!a->by_addr)
		return index == a->index;
	return index_address(index, &ba) == 0 && !bacmp(&ba, &a->addr);
}

int adapter_privacy(uint16_t index)
{
	struct { uint16_t op, index, len; } __attribute__((packed)) h = { htole16(0x0004), htole16(index), 0 };	/* Read Controller Info */
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI), tries, r = -1;
	uint8_t b[512];

	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h))
		for (tries = 0; tries < 50 && r < 0; tries++) {	/* other events come in between */
			struct pollfd p = { .fd = fd, .events = POLLIN };
			ssize_t n = poll(&p, 1, 1000) > 0 ? read(fd, b, sizeof(b)) : -1;

			if (n < 0)
				break;
			/* Command Complete for it: opcode, status, address (6), version, manufacturer (2), supported (4), current (4) */
			if (n < 6 + 3 + 17 || b[0] != 0x01 || b[1] || (b[2] | b[3] << 8) != index || b[6] != 0x04 || b[7])
				continue;
			if (b[8])
				break;
			r = (b[6 + 3 + 13 + 1] & 0x20) != 0;	/* bit 13: privacy */
		}
	close(fd);
	return r;
}

int adapter_powered(uint16_t index)
{
	struct hci_dev_info di;
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI), r;

	memset(&di, 0, sizeof(di));
	di.dev_id = index;
	r = fd < 0 ? -1 : ioctl(fd, HCIGETDEVINFO, &di);
	if (fd >= 0)
		close(fd);
	return r == 0 && (di.flags & 1);	/* HCI_UP */
}
