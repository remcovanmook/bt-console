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
#include "given.h"
#include "link.h"
#include "links.h"
#include "own.h"
#include "peers.h"
#include "share.h"
#include "util.h"

#define MGMT_OP_READ_INDEX_LIST		0x0003
#define MGMT_OP_DISCONNECT		0x0014
#define MGMT_OP_GET_CONNECTIONS		0x0015
#define MGMT_OP_REMOVE_DEVICE		0x0034
#define MGMT_OP_SET_DEF_SYSTEM_CONFIG	0x004c
#define MGMT_CONFIG_LE_MIN_CONN_INT	0x0017	/* its TLV types, in 1.25 ms units */
#define MGMT_CONFIG_LE_MAX_CONN_INT	0x0018
#define MGMT_EV_CMD_COMPLETE		0x0001
#define MGMT_EV_CMD_STATUS		0x0002
#define MGMT_EV_INDEX_ADDED		0x0004
#define MGMT_EV_INDEX_REMOVED		0x0005
#define MGMT_EV_DEVICE_CONNECTED	0x000b
#define MGMT_EV_AUTH_FAILED		0x0011
#define MGMT_EV_NEW_LINK_KEY		0x0009
#define MGMT_EV_NEW_LONG_TERM_KEY	0x000a
#define MGMT_EV_NEW_IRK			0x0018
#define MGMT_EV_DEVICE_DISCONNECTED	0x000c
#define MGMT_DEV_INITIATED		(1 << 3)	/* Device Connected flags: we connected */
#define MGMT_STATUS_NOT_CONNECTED	0x02

struct mgmt_hdr {
	uint16_t opcode, index, len;
} __attribute__((packed));

static int fd = -1;

/* The selected adapters, for links_le_interval */
#define ADAPTERS	16
static uint16_t adapters[ADAPTERS];
static int n_adapters;

/* The LE address type of each device seen, for disconnecting it: 1 public, 2 random. */
#define TYPES	64
static struct { char addr[18]; int index; uint8_t type; } seen[TYPES];
static int n_seen;

/*
 * TYPE 0 is a classic link: a device that was seen over LE keeps its LE address type, which
 * dropping its LE link and taking it off the auto-connect list need (a Mac uses the same
 * identity address on both).
 */
static void remember(const char *addr, int index, uint8_t type)
{
	static int next;	/* with the table full, the oldest entry goes */
	int i;

	for (i = 0; i < n_seen; i++)
		if (!strcasecmp(seen[i].addr, addr))
			break;
	if (i == n_seen) {
		if (n_seen == TYPES) {
			i = next;
			next = (next + 1) % TYPES;
		} else {
			n_seen++;
		}
		seen[i].type = 0;
	}
	snprintf(seen[i].addr, sizeof(seen[i].addr), "%s", addr);
	seen[i].index = index;
	if (type)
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
	cp[6] = b == BEARER_CLASSIC ? 0 : i < n_seen && seen[i].type ? seen[i].type : 1;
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

static int le_interval_set;	/* we changed it: le-interval 0 on a reload puts the kernel's default back */

static void le_interval(uint16_t index)
{
	int min = opt.le_int_min, max = opt.le_int_max;
	uint8_t cp[10];

	if (backend == BACKEND_SHARE)
		return;		/* one setting for the adapter: btshare gives it what its programs want (share.c) */
	if (!min && !le_interval_set)
		return;
	if (!min)
		min = 24, max = 40;	/* the kernel's own: 30-50 ms */
	cp[0] = MGMT_CONFIG_LE_MIN_CONN_INT & 0xff, cp[1] = MGMT_CONFIG_LE_MIN_CONN_INT >> 8, cp[2] = 2;
	cp[3] = min & 0xff, cp[4] = min >> 8;
	cp[5] = MGMT_CONFIG_LE_MAX_CONN_INT & 0xff, cp[6] = MGMT_CONFIG_LE_MAX_CONN_INT >> 8, cp[7] = 2;
	cp[8] = max & 0xff, cp[9] = max >> 8;
	send_cmd(MGMT_OP_SET_DEF_SYSTEM_CONFIG, index, cp, sizeof(cp));
}

/* What its classic links are encrypted with, for the link report and the access list's sc (link.h). */
static void on_cipher(int sock, short revents, void *ud)
{
	int index = (int)(intptr_t)ud;

	(void)revents;
	if (cipher_read(index) < 0) {	/* the adapter is gone */
		ev_del(sock);
		cipher_unwatch(index);
	}
}

static void ciphers_stop(int index)
{
	int sock = cipher_watching(index);

	if (sock < 0)
		return;
	ev_del(sock);
	cipher_unwatch(index);
}

static void adapter_up(uint16_t index)
{
	int i, sock;

	if (cipher_watching(index) < 0) {
		sock = cipher_watch(index);
		if (sock < 0 || ev_add(sock, POLLIN, on_cipher, (void *)(intptr_t)index) < 0) {
			cipher_unwatch(index);
			logmsg("hci%u: not told what its classic links are encrypted with: they don't count as Secure Connections", index);
		}
	}

	for (i = 0; i < n_adapters && adapters[i] != index; i++)
		;
	if (i == n_adapters && n_adapters < ADAPTERS)
		adapters[n_adapters++] = index;
	le_interval(index);
	le_interval_set |= opt.le_int_min != 0;
	send_cmd(MGMT_OP_GET_CONNECTIONS, index, NULL, 0);
}

void links_le_interval(void)
{
	int i;

	for (i = 0; i < n_adapters; i++)
		le_interval(adapters[i]);
	le_interval_set = opt.le_int_min != 0;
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
				adapter_up(idx);
			break;
		case MGMT_EV_INDEX_REMOVED:
			peers_adapter_gone(idx);	/* its links went with it */
			ciphers_stop(idx);
			for (k = 0; k < n_adapters; k++)
				if (adapters[k] == idx)
					adapters[k] = adapters[--n_adapters];
			break;
		case MGMT_EV_DEVICE_CONNECTED:
			if (plen < 7 + 4 || !adapter_selected(&opt.sel, idx))
				break;
			addr_of(p, addr, &b);
			if (b == BEARER_LE)
				remember(addr, idx, p[6]);
			else
				remember(addr, idx, 0);
			/* first of all: the device asks for encryption any moment now */
			if (b == BEARER_LE && backend != BACKEND_BLUETOOTHD && idx == own_index && !(p[7] & MGMT_DEV_INITIATED))
				given_link_up(addr, p[6]);
			peers_link_up(idx, addr, b, b == BEARER_LE ? !!(p[7] & MGMT_DEV_INITIATED) : -1);
			if (backend == BACKEND_SHARE) {
				size_t end = plen >= 13 ? 13 + (size_t)(p[11] | p[12] << 8) : 0, i;

				share_link_up(addr, b, p[6]);
				/* its name, from what it sent as it connected: the complete one */
				for (i = 13; end <= plen && i + 1 < end && p[i]; i += (size_t)p[i] + 1)
					if (p[i + 1] == 0x09 && i + p[i] < end) {
						char name[64];

						snprintf(name, sizeof(name), "%.*s", p[i] - 1, (const char *)p + i + 2);
						share_name(addr, name);
					}
			}
			if (backend == BACKEND_BLUETOOTHD)
				bluez_link_up(idx, addr, b, b == BEARER_LE ? !!(p[7] & MGMT_DEV_INITIATED) : -1);
			break;
		case MGMT_EV_NEW_LINK_KEY:
		case MGMT_EV_NEW_LONG_TERM_KEY:
			/* store hint, then the address: a pairing's key, to be kept or not (the kernel uses
			 * one that isn't kept all the same, for as long as it has it) */
			if (plen >= 8 && backend == BACKEND_BLUETOOTHD && adapter_selected(&opt.sel, idx)) {
				addr_of(p + 1, addr, &b);
				bluez_new_key(idx, addr, b == BEARER_LE ? "an LE key" : "a classic key");
			}
			break;
		case MGMT_EV_NEW_IRK:
			/* store hint, the private address used, then the identity it claims: the link goes
			 * by that address from here on */
			if (plen >= 14 && backend == BACKEND_BLUETOOTHD && adapter_selected(&opt.sel, idx)) {
				addr_of(p + 7, addr, &b);
				bluez_new_key(idx, addr, "an identity");
			}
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
			if (backend == BACKEND_SHARE)
				share_link_down(addr, b);
			if (b == BEARER_LE)
				given_link_down(addr);
			if (backend == BACKEND_BLUETOOTHD)
				bluez_link_down(addr, b);
			break;
		case MGMT_EV_CMD_STATUS:	/* a command that failed */
			if (plen >= 3 && (p[0] | p[1] << 8) == MGMT_OP_SET_DEF_SYSTEM_CONFIG)
				logmsg("hci%u: LE connection interval: not set (mgmt status 0x%02x%s): the adapter's own",
				       idx, p[2], p[2] == 0x01 ? ", a kernel older than 5.10" : "");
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
				if (b == BEARER_LE)
					given_link_down(addr);
				if (backend == BACKEND_BLUETOOTHD)
					bluez_link_down(addr, b);
				break;
			}
			if (op == MGMT_OP_SET_DEF_SYSTEM_CONFIG && !p[2]) {
				if (opt.le_int_min)
					logmsg("hci%u: LE connection interval: asking for %g-%g ms", idx,
					       opt.le_int_min * 1.25, opt.le_int_max * 1.25);
				else
					logmsg("hci%u: LE connection interval: the kernel's default again (30-50 ms)", idx);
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
						adapter_up(ix);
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
	int i;

	if (fd < 0)
		return;
	for (i = 0; i < n_adapters; i++)
		ciphers_stop(adapters[i]);
	ev_del(fd);
	close(fd);
	fd = -1;
}
