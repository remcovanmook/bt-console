/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The bits of the Linux Bluetooth socket ABI btconsole uses, so it needs no libbluetooth.
 * Values and layouts are the kernel's (include/net/bluetooth/{bluetooth,hci_sock,rfcomm}.h).
 */
#ifndef BTCONSOLE_BT_H
#define BTCONSOLE_BT_H

#include <endian.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH		31
#endif
#define BTPROTO_L2CAP		0
#define BTPROTO_HCI		1
#define BTPROTO_RFCOMM		3

#define SOL_BLUETOOTH		274
#define BT_SECURITY		4
#define BT_SNDMTU		12
#define BT_RCVMTU		13
#define BT_SECURITY_LOW		1
#define BT_SECURITY_MEDIUM	2
#define BT_SECURITY_HIGH	3	/* an authenticated key */
#define BT_SECURITY_FIPS	4

#define HCI_DEV_NONE		0xffff
#define HCI_CHANNEL_CONTROL	3	/* the management API */
#define HCIGETDEVINFO		_IOR('H', 211, int)

/* Stored least significant byte first, as on the air. */
typedef struct {
	uint8_t b[6];
} __attribute__((packed)) bdaddr_t;

struct bt_security {
	uint8_t level;
	uint8_t key_size;
};

struct sockaddr_rc {
	sa_family_t rc_family;
	bdaddr_t rc_bdaddr;
	uint8_t rc_channel;
};

struct sockaddr_l2 {
	sa_family_t l2_family;
	unsigned short l2_psm;		/* little-endian */
	bdaddr_t l2_bdaddr;
	unsigned short l2_cid;
	uint8_t l2_bdaddr_type;
};

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct hci_dev_stats {
	uint32_t err_rx, err_tx, cmd_tx, evt_rx, acl_tx, acl_rx, sco_tx, sco_rx, byte_rx, byte_tx;
};

struct hci_dev_info {
	uint16_t dev_id;
	char name[8];
	bdaddr_t bdaddr;
	uint32_t flags;
	uint8_t type;
	uint8_t features[8];
	uint32_t pkt_type, link_policy, link_mode;
	uint16_t acl_mtu, acl_pkts, sco_mtu, sco_pkts;
	struct hci_dev_stats stat;
};

static const bdaddr_t bt_addr_any;

static inline int bacmp(const bdaddr_t *a, const bdaddr_t *b)
{
	return memcmp(a, b, sizeof(*a));
}

/* AA:BB:CC:DD:EE:FF; buf holds 18 bytes. */
static inline void ba2str(const bdaddr_t *ba, char *buf)
{
	snprintf(buf, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
		 ba->b[5], ba->b[4], ba->b[3], ba->b[2], ba->b[1], ba->b[0]);
}

/* A hex digit's value, or -1. */
static inline int bt_hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
}

/* 0, or -1 if S isn't an address (colons or dashes). By hand: sscanf brings floating point with it. */
static inline int str2ba(const char *s, bdaddr_t *ba)
{
	int i;

	if (strlen(s) != 17)
		return -1;
	for (i = 0; i < 6; i++, s += 3) {
		if (bt_hex(s[0]) < 0 || bt_hex(s[1]) < 0 || (i < 5 && s[2] != ':' && s[2] != '-'))
			return -1;
		ba->b[5 - i] = (uint8_t)(bt_hex(s[0]) << 4 | bt_hex(s[1]));
	}
	return 0;
}

#endif
