// SPDX-License-Identifier: GPL-2.0-or-later
/* Which adapters: all, hciN, or an address (adapter.h). */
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