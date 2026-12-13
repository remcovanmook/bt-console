// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The kernel's links, for the peer table: Device Connected and Disconnected from the management
 * socket, the links already up at startup, and disconnecting one. The kernel sends its events to
 * every management socket, so this works next to bluetoothd as well as on our own.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bt.h"
#include "daemon.h"
#include "ev.h"
#include "links.h"
#include "peers.h"
#include "util.h"

#define MGMT_OP_READ_INDEX_LIST		0x0003
#define MGMT_OP_DISCONNECT		0x0014
#define MGMT_OP_GET_CONNECTIONS		0x0015
#define MGMT_OP_REMOVE_DEVICE		0x0034
#define MGMT_EV_CMD_COMPLETE		0x0001
#define MGMT_EV_INDEX_ADDED		0x0004
#define MGMT_EV_INDEX_REMOVED		0x0005
#define MGMT_EV_DEVICE_CONNECTED	0x000b
#define MGMT_EV_AUTH_FAILED		0x0011
#define MGMT_EV_DEVICE_DISCONNECTED	0x000c
#define MGMT_DEV_INITIATED		(1 << 3)	/* Device Connected flags: we connected */
#define MGMT_STATUS_NOT_CONNECTED	0x02

struct mgmt_hdr {
	uint16_t opcode, index, len;
} __attribute__((packed));

static int fd = -1;

/* The LE address type of each device seen, for disconnecting it: 1 public, 2 random. */
#define TYPES	64
static struct { char addr[18]; int index; uint8_t type; } seen[TYPES];
static int n_seen;

static void remember(const char *addr, int index, uint8_t type)
{
	int i;

	for (i = 0; i < n_seen; i++)
		if (!strcasecmp(seen[i].addr, addr))
			break;
	if (i == n_seen) {
		if (n_seen == TYPES)
			i = 0;	/* the oldest goes */
		else
			n_seen++;
	}
	snprintf(seen[i].addr, sizeof(seen[i].addr), "%s", addr);
	seen[i].index = index;
	seen[i].type = type;
}

static void send_cmd(uint16_t op, uint16_t index, const void *data, uint16_t len)
{
	uint8_t buf[sizeof(struct mgmt_hdr) + 16];
	struct mgmt_hdr h = { htole16(op), htole16(index), htole16(len) };

	if (fd < 0 || len > 16)
		return;
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), data, len);
	if (write(fd, buf, sizeof(h) + len) < 0)
		logmsg("mgmt: command 0x%04x: %s", op, strerror(errno));
}

void links_disconnect(int index, const char *addr, enum bearer b)
{
	uint8_t cp[7];
	bdaddr_t ba;
	int i;

	for (i = 0; i < n_seen; i++)
		if (!strcasecmp(seen[i].addr, addr))
			break;
	if (index < 0 && i < n_seen)
		index = seen[i].index;
	if (index < 0 || str2ba(addr, &ba) < 0) {
		logmsg("%s: can't drop its %s link: on which adapter isn't known", addr, b == BEARER_LE ? "LE" : "classic");
		return;
	}
	memcpy(cp, &ba, 6);
	cp[6] = b == BEARER_CLASSIC ? 0 : i < n_seen ? seen[i].type : 1;
	send_cmd(MGMT_OP_DISCONNECT, index, cp, sizeof(cp));
}

void links_no_autoconnect(const char *addr)
{
	uint8_t cp[7];
	bdaddr_t ba;
	int i;

	for (i = 0; i < n_seen; i++)
		if (!strcasecmp(seen[i].addr, addr))
			break;
	if (i == n_seen || !seen[i].type || str2ba(addr, &ba) < 0)
		return;	/* never seen over LE */
	memcpy(cp, &ba, 6);
	cp[6] = seen[i].type;
	send_cmd(MGMT_OP_REMOVE_DEVICE, seen[i].index, cp, sizeof(cp));
}

/* An address, its type and the bearer, from mgmt's 7 bytes. */
static void addr_of(const uint8_t *p, char addr[18], enum bearer *b)
{
	bdaddr_t ba;

	memcpy(&ba, p, 6);
	ba2str(&ba, addr);
	*b = p[6] == 0 ? BEARER_CLASSIC : BEARER_LE;
}

static void on_mgmt(int sock, short revents, void *ud)
{
	uint8_t buf[1024];
	ssize_t n;

	while ((n = read(sock, buf, sizeof(buf))) >= (ssize_t)sizeof(struct mgmt_hdr)) {
		struct mgmt_hdr *h = (struct mgmt_hdr *)buf;
		uint16_t ev = le16toh(h->opcode), idx = le16toh(h->index), op, count, k;
		const uint8_t *p = buf + sizeof(*h);
		size_t plen = n - sizeof(*h);
		char addr[18];
		enum bearer b;

		if (plen > le16toh(h->len))
			plen = le16toh(h->len);
		switch (ev) {
		case MGMT_EV_INDEX_ADDED:
			if (adapter_selected(&opt.sel, idx))
				send_cmd(MGMT_OP_GET_CONNECTIONS, idx, NULL, 0);
			break;
		case MGMT_EV_INDEX_REMOVED:
			peers_adapter_gone(idx);	/* its links went with it */
			break;
		case MGMT_EV_DEVICE_CONNECTED:
			if (plen < 7 + 4 || !adapter_selected(&opt.sel, idx))
				break;
			addr_of(p, addr, &b);
			if (b == BEARER_LE)
				remember(addr, idx, p[6]);
			else
				remember(addr, idx, 0);
			peers_link_up(idx, addr, b, b == BEARER_LE ? !!(p[7] & MGMT_DEV_INITIATED) : -1);
			if (backend == BACKEND_BLUETOOTHD)
				bluez_link_up(idx, addr, b, b == BEARER_LE ? !!(p[7] & MGMT_DEV_INITIATED) : -1);
			break;
		case MGMT_EV_AUTH_FAILED:
			/* under bluetoothd, pairing mode says why (own.c sees it on its own socket) */
			if (plen < 8 || !adapter_selected(&opt.sel, idx) || backend != BACKEND_BLUETOOTHD)
				break;
			addr_of(p, addr, &b);
			bluez_auth_failed(idx, addr, p[7]);
			break;
		case MGMT_EV_DEVICE_DISCONNECTED:
			if (plen < 7 || !adapter_selected(&opt.sel, idx))
				break;
			addr_of(p, addr, &b);
			peers_link_down(addr, b);
			if (backend == BACKEND_BLUETOOTHD)
				bluez_link_down(addr, b);
			break;
		case MGMT_EV_CMD_COMPLETE:
			if (plen < 3)
				break;
			op = p[0] | p[1] << 8;
			if (op == MGMT_OP_DISCONNECT && plen >= 3 + 7 && (p[2] == 0 || p[2] == MGMT_STATUS_NOT_CONNECTED)) {
				/* the link we dropped: the kernel sends Device Disconnected to every
				 * mgmt socket but the one that asked, which gets only this */
				addr_of(p + 3, addr, &b);
				peers_link_down(addr, b);
				if (backend == BACKEND_BLUETOOTHD)
					bluez_link_down(addr, b);
				break;
			}
			if (p[2])
				break;
			p += 3;
			plen -= 3;
			if (op == MGMT_OP_READ_INDEX_LIST && plen >= 2) {
				count = p[0] | p[1] << 8;
				for (k = 0; k < count && 2 + 2 * (size_t)k + 2 <= plen; k++) {
					uint16_t ix = p[2 + 2 * k] | p[3 + 2 * k] << 8;

					if (adapter_selected(&opt.sel, ix))
						send_cmd(MGMT_OP_GET_CONNECTIONS, ix, NULL, 0);
				}
			} else if (op == MGMT_OP_GET_CONNECTIONS && plen >= 2) {
				/* the links up already: who is central isn't said */
				count = p[0] | p[1] << 8;
				for (k = 0; k < count && 2 + 7 * ((size_t)k + 1) <= plen; k++) {
					addr_of(p + 2 + 7 * k, addr, &b);
					remember(addr, idx, p[2 + 7 * k + 6]);
					peers_link_up(idx, addr, b, -1);
				}
			}
			break;
		}
	}
}

int links_start(void)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE,
				  .hci_channel = HCI_CHANNEL_CONTROL };

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		logmsg("mgmt socket: %s (needs CAP_NET_ADMIN): not following the links, nor dropping unused ones",
		       strerror(errno));
		if (fd >= 0)
			close(fd);
		fd = -1;
		return -1;
	}
	ev_add(fd, POLLIN, on_mgmt, NULL);
	send_cmd(MGMT_OP_READ_INDEX_LIST, HCI_DEV_NONE, NULL, 0);
	return 0;
}

void links_stop(void)
{
	if (fd < 0)
		return;
	ev_del(fd);
	close(fd);
	fd = -1;
}
