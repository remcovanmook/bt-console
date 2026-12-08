/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bleconsole: a serial console over Bluetooth Low Energy. BLE has no serial port profile of its
 * own; every vendor has a GATT service with one characteristic to write to and one that notifies.
 * This is the table of the ones bleconsole knows, and the pieces of bleconsole.
 */
#ifndef BTCONSOLE_BLE_H
#define BTCONSOLE_BLE_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include "bt.h"
#include "console.h"

#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02
#define L2CAP_CID_ATT		4

/* ---- UUIDs: 16 bytes, in the order they're written ---- */

/* "6e400001-b5a3-f393-e0a9-e50e24dcca9e", or 4 or 8 hex digits for a Bluetooth SIG one; 0 or -1. */
int uuid_parse(const char *s, uint8_t out[16]);
/* Always the long form, lower case; buf holds 37 bytes. */
void uuid_str(const uint8_t u[16], char buf[37]);

/* ---- the adapters we know ---- */

struct ble_profile {
	const char *name;	/* for --profile and the hosts file */
	const char *service;
	const char *write;	/* what we send goes here */
	const char *notify;	/* what the far end sends arrives here */
	unsigned flags;
	const char *what;
};

#define BLE_TELNET	1	/* the stream is Telnet with RFC 2217 (telnet.c), not plain bytes */
#define BLE_WRITE_RSP	2	/* write with a response, even where the device takes writes without */
#define BLE_CHUNK_20	4	/* at most 20 bytes a write, whatever MTU was agreed */

extern const struct ble_profile ble_profiles[];
extern const size_t ble_n_profiles;

/* The service bleconsole serve offers: the Nordic UART Service, which every BLE terminal app knows. */
#define BLE_SERVE_PROFILE	"nus"

const struct ble_profile *ble_profile_named(const char *name);
/* The profile with this service UUID (any form uuid_parse takes), or NULL. */
const struct ble_profile *ble_profile_for_service(const char *uuid);

/* ---- Telnet, for the adapters that speak it (telnet.c) ---- */

struct telnet {
	int state;
	uint8_t cmd;
	uint8_t us[256], them[256];	/* per option: 1 we said WILL / DO, 2 it's agreed */
};

/* What to send first: our options and, with BAUD > 0, the line settings (8N1). Into OUT (64 bytes). */
size_t telnet_start(struct telnet *t, long baud, uint8_t *out);
/* Bytes to send -> OUT, which holds 2 * N. */
size_t telnet_encode(struct telnet *t, const uint8_t *in, size_t n, uint8_t *out);
/* Bytes received, decoded in place; answers to the far end's negotiation go to REPLY (3 * N). */
size_t telnet_decode(struct telnet *t, uint8_t *buf, size_t n, uint8_t *reply, size_t *nreply);

/* ---- the GATT client (gatt.c) ---- */

struct gatt_want {
	const char *profile;			/* --profile, or NULL: the first one the device has */
	const char *service, *write, *notify;	/* or these UUIDs, for an adapter we don't know */
	int raw;				/* plain bytes, even where the profile says Telnet */
	long baud;				/* for a Telnet adapter: set the serial line to this */
};

struct gatt {
	int fd;			/* the ATT channel: one PDU per read and per write */
	uint16_t mtu;
	uint16_t write_handle, notify_handle;
	int with_response;	/* the write characteristic only takes writes with a response */
	int pace_ms;		/* wait this long after each packet sent (--pace) */
	size_t chunk;		/* most bytes in one write */
	struct telnet *telnet;	/* NULL: plain bytes */
	char profile[40];
	uint8_t q[8192];	/* what arrived while we waited for an answer to a request */
	size_t qlen;
	int att_error;		/* the code of the last ATT error response */
	char err[200];
};

/*
 * An ATT channel to DST ("AA:BB:CC:DD:EE:FF") from adapter SRC (NULL: any). fd, or -errno.
 * With BLECONSOLE_ATT_SOCKET set it connects to that Unix socket instead (tests/).
 */
int gatt_connect(const bdaddr_t *src, const char *dst, int random);
/* Find the serial service and turn its notifications on. 0, or -1 with g->err set. */
int gatt_setup(struct gatt *g, const struct gatt_want *want);
/* Ask for an encrypted link, which pairs if the two aren't yet. 0 or -1. */
int gatt_encrypt(struct gatt *g);
int gatt_send(struct gatt *g, const void *buf, size_t len);
/* > 0: data; 0: nothing this time; < 0: disconnected. Doesn't block. */
ssize_t gatt_recv(struct gatt *g, void *buf, size_t len);
struct console_io gatt_console(struct gatt *g);

/* ---- devices, from bluetoothd over D-Bus (blescan.c; only with HAVE_SDBUS) ---- */

struct ble_dev {
	char address[18];
	int random;		/* its address type; -1: bluetoothd didn't say */
	char name[64];
	int rssi;		/* 0: not seen in this scan */
	int connected, paired;
	const struct ble_profile *profile;	/* from the services it advertises, or NULL */
};

/* Scan for SECONDS and list the LE devices seen: those with a serial service, or with ALL each one. */
int ble_scan(const char *adapter, int seconds, int all, struct ble_dev *devs, int max);
/* A device by name (exact, or a unique part of 3+ characters): 0, -1 not found, -2 said why. */
int ble_find(const char *adapter, const char *who, int seconds, struct ble_dev *out);
/* What bluetoothd knows about ADDRESS: 0 and *out, or -1. */
int ble_known(const char *address, struct ble_dev *out);

/* ---- the server (bleserve.c; only with HAVE_SDBUS) ---- */

int ble_serve(int argc, char **argv);

/*
 * The server's session process: relays between the session's stream socket and the two datagram
 * sockets that stand for the characteristics. Output goes out in packets of at most CHUNK bytes,
 * GAP_MS apart. Returns when either side closes.
 */
void ble_bridge(int stream, int from_ble, int to_ble, size_t chunk, int gap_ms);

/* hciN or an adapter's address -> its address; 0 or -1. */
static inline int bt_adapter_address(const char *adapter, bdaddr_t *out)
{
	struct hci_dev_info di;
	unsigned long n;
	char *end;
	int fd, r;

	if (str2ba(adapter, out) == 0)
		return 0;
	if (strncmp(adapter, "hci", 3))
		return -1;
	n = strtoul(adapter + 3, &end, 10);
	if (end == adapter + 3 || *end || n >= HCI_DEV_NONE)
		return -1;
	memset(&di, 0, sizeof(di));
	di.dev_id = n;
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	r = ioctl(fd, HCIGETDEVINFO, &di);
	close(fd);
	if (r < 0)
		return -1;
	*out = di.bdaddr;
	return 0;
}

#endif
