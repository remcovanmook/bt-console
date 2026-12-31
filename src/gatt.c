// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A small GATT client on the kernel's ATT channel: an L2CAP socket on the fixed channel 4 of an LE
 * link, as gatttool and btgatt-client use. It needs no bluetoothd and no D-Bus, a write blocks
 * when the link can't take more, and it always connects over LE (bluetoothd's Device1.Connect
 * picks the bearer itself, and picks BR/EDR for a box paired over it).
 *
 * It does only what a serial console needs: exchange the MTU, find the serial service and its
 * two characteristics, turn notifications on, then relay. ATT is described in the Bluetooth Core
 * Specification, Vol 3, Part F; values are little-endian.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ble.h"
#include "util.h"

#define ATT_ERROR_RSP		0x01
#define ATT_MTU_REQ		0x02
#define ATT_MTU_RSP		0x03
#define ATT_FIND_INFO_REQ	0x04
#define ATT_READ_BY_TYPE_REQ	0x08
#define ATT_READ_BY_GROUP_REQ	0x10
#define ATT_READ_REQ		0x0a
#define ATT_WRITE_REQ		0x12
#define ATT_WRITE_RSP		0x13
#define ATT_NOTIFY		0x1b
#define ATT_INDICATE		0x1d
#define ATT_CONFIRM		0x1e
#define ATT_WRITE_CMD		0x52

#define ATT_ERR_AUTHENTICATION	0x05
#define ATT_ERR_NOT_SUPPORTED	0x06
#define ATT_ERR_AUTHORIZATION	0x08
#define ATT_ERR_NOT_FOUND	0x0a
#define ATT_ERR_KEY_SIZE	0x0c
#define ATT_ERR_ENCRYPTION	0x0f

#define ATT_DEFAULT_MTU		23
#define ATT_MAX_MTU		517
#define ATT_TIMEOUT_MS		30000	/* a transaction's, by the specification */
#define ATT_HELLO_MS		2000	/* gatt_hello()'s: answered within a few connection intervals, or lost */

#define PROP_READ		0x02
#define PROP_WRITE_NO_RSP	0x04
#define PROP_WRITE		0x08
#define PROP_NOTIFY		0x10
#define PROP_INDICATE		0x20

#define MAX_SERVICES		48
#define MAX_CHARS		32

/* ---- UUIDs ---- */

static const uint8_t base_uuid[16] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
};

int uuid_parse(const char *s, uint8_t out[16])
{
	size_t len = strlen(s), i, n = 0;
	unsigned int v;

	if (len == 4 || len == 8) {
		char *end;

		v = strtoul(s, &end, 16);
		if (*end)
			return -1;
		memcpy(out, base_uuid, 16);
		out[0] = v >> 24;
		out[1] = v >> 16;
		out[2] = v >> 8;
		out[3] = v;
		return 0;
	}
	if (len != 36)
		return -1;
	for (i = 0; i < 36; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (s[i] != '-')
				return -1;
			continue;
		}
		if (bt_hex(s[i]) < 0 || bt_hex(s[i + 1]) < 0)
			return -1;
		out[n++] = (uint8_t)(bt_hex(s[i]) << 4 | bt_hex(s[i + 1]));
		i++;
	}
	return n == 16 ? 0 : -1;
}

void uuid_str(const uint8_t u[16], char buf[37])
{
	snprintf(buf, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
		 u[14], u[15]);
}

/* A UUID as ATT carries it: 2 or 16 bytes, least significant first. */
static void uuid_from_att(const uint8_t *p, size_t len, uint8_t out[16])
{
	size_t i;

	if (len == 2) {
		memcpy(out, base_uuid, 16);
		out[2] = p[1];
		out[3] = p[0];
		return;
	}
	for (i = 0; i < 16; i++)
		out[i] = p[15 - i];
}

/* ---- the adapters we know (docs/DESIGN.md says where each comes from) ---- */

const struct ble_profile ble_profiles[] = {
#include "ble-profiles.inc"
};
const size_t ble_n_profiles = sizeof(ble_profiles) / sizeof(ble_profiles[0]);

const struct ble_profile *ble_profile_named(const char *name)
{
	size_t i;

	for (i = 0; i < ble_n_profiles; i++)
		if (!strcasecmp(ble_profiles[i].name, name))
			return &ble_profiles[i];
	return NULL;
}

const struct ble_profile *ble_profile_for_service(const char *uuid)
{
	uint8_t a[16], b[16];
	size_t i;

	if (uuid_parse(uuid, a) < 0)
		return NULL;
	for (i = 0; i < ble_n_profiles; i++)
		if (uuid_parse(ble_profiles[i].service, b) == 0 && !memcmp(a, b, 16))
			return &ble_profiles[i];
	return NULL;
}

/* ---- the channel ---- */

int gatt_security = BT_SECURITY_MEDIUM;

int ble_connect_start(const bdaddr_t *src, const char *dst, int random, unsigned psm)
{
	const char *test = getenv(psm ? "BTCONSOLE_COC_SOCKET" : "BTCONSOLE_ATT_SOCKET");
	struct bt_security sec = { .level = (uint8_t)(psm ? gatt_security : BT_SECURITY_LOW) };
	int type = psm ? SOCK_STREAM : SOCK_SEQPACKET;
	struct sockaddr_l2 a;
	int fd, e;

	if (test) {
		struct sockaddr_un un = { .sun_family = AF_UNIX };

		snprintf(un.sun_path, sizeof(un.sun_path), "%s", test);
		fd = socket(AF_UNIX, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (fd < 0)
			return -errno;
		if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0)
			goto fail;
		return fd;
	}
	fd = socket(AF_BLUETOOTH, type | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);
	if (fd < 0)
		return -errno;
	memset(&a, 0, sizeof(a));
	a.l2_family = AF_BLUETOOTH;
	a.l2_bdaddr_type = BDADDR_LE_PUBLIC;
	if (!psm)
		a.l2_cid = htole16(L2CAP_CID_ATT);
	if (src)
		a.l2_bdaddr = *src;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
		goto fail;
	setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
	a.l2_psm = htole16(psm);
	a.l2_bdaddr_type = random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;
	if (str2ba(dst, &a.l2_bdaddr) < 0) {
		errno = EINVAL;
		goto fail;
	}
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0 && errno != EINPROGRESS)
		goto fail;
	return fd;
fail:
	e = errno;
	close(fd);
	return -e;
}

int ble_connect_finish(int fd)
{
	socklen_t len = sizeof(int);
	int e = 0;

	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) < 0)
		return -errno;
	if (e)
		return -e;
	return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK) < 0 ? -errno : 0;
}

int gatt_encrypted(const struct gatt *g)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(sec);

	return getsockopt(g->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) == 0 && sec.level >= gatt_security;
}

int gatt_encrypt(struct gatt *g)
{
	struct bt_security sec = { .level = (uint8_t)gatt_security };
	struct pollfd p = { .fd = g->fd, .events = POLLOUT };

	/* The kernel encrypts with the stored key, or pairs first. */
	if (setsockopt(g->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0) {
		/* EINVAL is also what it says when the link is encrypted already: then the link's own
		 * level says so, and nothing else will do */
		return errno == EINVAL && gatt_encrypted(g) ? 0 : -1;
	}
	/*
	 * Until that is done the socket takes no writes: one sent now fails with ENOTCONN, which
	 * looked like the link dropping right after a pairing. Wait for it; pairing can take a while.
	 */
	if (poll(&p, 1, 30000) <= 0 || (p.revents & (POLLERR | POLLHUP))) {
		errno = p.revents ? ENOTCONN : ETIMEDOUT;
		return -1;
	}
	return 0;
}

static void set_err(struct gatt *g, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(g->err, sizeof(g->err), fmt, ap);
	va_end(ap);
}

static int att_write(struct gatt *g, const uint8_t *pdu, size_t len)
{
	ssize_t n;

	do
		n = send(g->fd, pdu, len, MSG_NOSIGNAL);
	while (n < 0 && errno == EINTR);
	return n == (ssize_t)len ? 0 : -1;
}

/* Data from the far end that came in while we weren't relaying: keep it for gatt_recv. */
static void queue(struct gatt *g, const uint8_t *p, size_t n)
{
	if (n > sizeof(g->q) - g->qlen)
		n = sizeof(g->q) - g->qlen;
	memcpy(g->q + g->qlen, p, n);
	g->qlen += n;
}

/*
 * A PDU that isn't the answer we wait for. Returns the offset of the serial data in it, or 0.
 * A notification or indication of our characteristic is data. The far end may also ask us things,
 * as every LE device can be a GATT server: we have nothing to offer, and say so.
 */
static size_t att_other(struct gatt *g, const uint8_t *pdu, size_t n)
{
	uint8_t rsp[5];

	if (n < 1)
		return 0;
	switch (pdu[0]) {
	case ATT_INDICATE:
		rsp[0] = ATT_CONFIRM;
		att_write(g, rsp, 1);
		/* fall through */
	case ATT_NOTIFY:
		if (n > 3 && g->notify_handle && (pdu[1] | pdu[2] << 8) == g->notify_handle)
			return 3;
		return 0;
	case ATT_MTU_REQ:
		rsp[0] = ATT_MTU_RSP;
		rsp[1] = ATT_MAX_MTU & 0xff;
		rsp[2] = ATT_MAX_MTU >> 8;
		att_write(g, rsp, 3);
		/* the link's MTU is the smaller of the two: the far end's, if it asks for less */
		if (n >= 3 && (pdu[1] | pdu[2] << 8) >= ATT_DEFAULT_MTU && (pdu[1] | pdu[2] << 8) < g->mtu) {
			g->mtu = pdu[1] | pdu[2] << 8;
			if (g->chunk > (size_t)g->mtu - 3)
				g->chunk = g->mtu - 3;
		}
		return 0;
	}
	/* Requests have an even opcode below 0x40 and want an answer; commands (bit 6) don't. */
	if (!(pdu[0] & 0x40) && !(pdu[0] & 1) && pdu[0] != ATT_CONFIRM) {
		rsp[0] = ATT_ERROR_RSP;
		rsp[1] = pdu[0];
		rsp[2] = rsp[3] = 0;
		rsp[4] = ATT_ERR_NOT_SUPPORTED;
		att_write(g, rsp, 5);
	}
	return 0;
}

/*
 * Send a request and wait for its response. Returns the response's length; 0 for an ATT error
 * response (its code in g->att_error); -1 when the link is gone or nothing came (g->err).
 */
static int att_req_for(struct gatt *g, const uint8_t *req, size_t len, uint8_t *rsp, size_t max, int ms)
{
	long long end = now_ms() + ms;

	g->att_error = 0;
	if (att_write(g, req, len) < 0) {
		set_err(g, "the link dropped (%s)", strerror(errno));
		return -1;
	}
	for (;;) {
		struct pollfd p = { .fd = g->fd, .events = POLLIN };
		long long left = end - now_ms();
		uint8_t pdu[ATT_MAX_MTU + 8];
		ssize_t n;
		size_t off;

		if (left <= 0 || poll(&p, 1, left) == 0) {
			set_err(g, "no answer from the device within %d s", ms / 1000);
			return -1;
		}
		n = recv(g->fd, pdu, sizeof(pdu), MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n <= 0) {
			set_err(g, "the link dropped%s%s", n < 0 ? ": " : "", n < 0 ? strerror(errno) : "");
			return -1;
		}
		if (pdu[0] == req[0] + 1) {
			if ((size_t)n > max)
				n = max;
			memcpy(rsp, pdu, n);
			return n;
		}
		if (pdu[0] == ATT_ERROR_RSP && n >= 5 && pdu[1] == req[0]) {
			g->att_error = pdu[4];
			return 0;
		}
		off = att_other(g, pdu, n);
		if (off)
			queue(g, pdu + off, n - off);
	}
}

static int att_req(struct gatt *g, const uint8_t *req, size_t len, uint8_t *rsp, size_t max)
{
	return att_req_for(g, req, len, rsp, max, ATT_TIMEOUT_MS);
}

static const char *att_error_text(int code)
{
	switch (code) {
	case 0x01: return "invalid handle";
	case 0x03: return "writing isn't permitted";
	case ATT_ERR_AUTHENTICATION: return "it wants the devices paired";
	case ATT_ERR_NOT_SUPPORTED: return "request not supported";
	case ATT_ERR_AUTHORIZATION: return "not authorised";
	case ATT_ERR_NOT_FOUND: return "not found";
	case ATT_ERR_KEY_SIZE: return "the encryption key is too short for it";
	case ATT_ERR_ENCRYPTION: return "it wants an encrypted link";
	}
	return "refused";
}

/* ---- discovery ---- */

struct svc {
	uint16_t start, end;
	uint8_t uuid[16];
};

struct chr {
	uint16_t decl, value;
	uint8_t props;
	uint8_t uuid[16];
};

static uint16_t get16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = v & 0xff;
	p[1] = v >> 8;
}

#define DISCOVER_ROUNDS	256	/* requests in one listing: no device has that many pages */

/* The primary services; count, or -1. */
static int find_services(struct gatt *g, struct svc *s, int max)
{
	uint8_t req[7] = { ATT_READ_BY_GROUP_REQ, 0, 0, 0xff, 0xff, 0x00, 0x28 }, rsp[ATT_MAX_MTU];
	uint16_t start = 1;
	int n = 0, len, i, rounds = 0;

	for (;;) {
		put16(req + 1, start);
		len = att_req(g, req, sizeof(req), rsp, sizeof(rsp));
		if (len < 0)
			return -1;
		if (len == 0) {
			if (g->att_error == ATT_ERR_NOT_FOUND)
				return n;
			set_err(g, "listing its services failed: %s", att_error_text(g->att_error));
			return -1;
		}
		if (len < 2 || (rsp[1] != 6 && rsp[1] != 20)) {
			set_err(g, "listing its services failed: a reply we don't understand");
			return -1;
		}
		for (i = 2; i + rsp[1] <= len; i += rsp[1]) {
			uint16_t end = get16(rsp + i + 2);

			if (n < max) {
				s[n].start = get16(rsp + i);
				s[n].end = end;
				uuid_from_att(rsp + i + 4, rsp[1] - 4, s[n].uuid);
				n++;
			}
			if (end == 0xffff || end < start)
				return n;
			start = end + 1;
		}
		/* a reply that names no service, or more of them than a device has: one that would
		 * keep us asking for as long as it liked */
		if (i == 2 || ++rounds > DISCOVER_ROUNDS) {
			set_err(g, "listing its services failed: a reply that leads nowhere");
			return -1;
		}
	}
}

/* The characteristics of one service; count, or -1. */
static int find_chars(struct gatt *g, const struct svc *s, struct chr *c, int max)
{
	uint8_t req[7] = { ATT_READ_BY_TYPE_REQ, 0, 0, 0, 0, 0x03, 0x28 }, rsp[ATT_MAX_MTU];
	uint16_t start = s->start;
	int n = 0, len, i, rounds = 0;

	put16(req + 3, s->end);
	while (start <= s->end) {
		put16(req + 1, start);
		len = att_req(g, req, sizeof(req), rsp, sizeof(rsp));
		if (len < 0)
			return -1;
		if (len == 0) {
			if (g->att_error == ATT_ERR_NOT_FOUND)
				break;
			set_err(g, "listing the service's characteristics failed: %s", att_error_text(g->att_error));
			return -1;
		}
		if (len < 2 || (rsp[1] != 7 && rsp[1] != 21)) {
			set_err(g, "listing the service's characteristics failed: a reply we don't understand");
			return -1;
		}
		for (i = 2; i + rsp[1] <= len; i += rsp[1]) {
			uint16_t decl = get16(rsp + i);

			if (n < max) {
				c[n].decl = decl;
				c[n].props = rsp[i + 2];
				c[n].value = get16(rsp + i + 3);
				uuid_from_att(rsp + i + 5, rsp[1] - 5, c[n].uuid);
				n++;
			}
			if (decl == 0xffff || decl < start)
				return n;
			start = decl + 1;
		}
		if (i == 2 || ++rounds > DISCOVER_ROUNDS) {
			set_err(g, "listing the service's characteristics failed: a reply that leads nowhere");
			return -1;
		}
	}
	return n;
}

/*
 * The handle of the characteristic's Client Characteristic Configuration descriptor (0x2902),
 * which turns notifications on; it's among the handles after the value, up to END. 0: none.
 */
static int find_cccd(struct gatt *g, uint16_t first, uint16_t end)
{
	uint8_t req[5] = { ATT_FIND_INFO_REQ }, rsp[ATT_MAX_MTU];
	int len, i, step, rounds = 0;

	while (first && first <= end) {
		put16(req + 1, first);
		put16(req + 3, end);
		len = att_req(g, req, sizeof(req), rsp, sizeof(rsp));
		if (len < 0)
			return -1;
		if (len < 2)
			return 0;
		step = rsp[1] == 1 ? 4 : 18;
		for (i = 2; i + step <= len; i += step) {
			uint16_t h = get16(rsp + i);

			if (h < first)
				return 0;	/* handles go up: one that goes back would have us ask again */
			if (rsp[1] == 1 && get16(rsp + i + 2) == 0x2902)
				return h;
			first = h + 1;
		}
		if (i == 2 || ++rounds > DISCOVER_ROUNDS)
			return 0;
	}
	return 0;
}

static const struct chr *chr_by_uuid(const struct chr *c, int n, const char *uuid, uint8_t props)
{
	uint8_t u[16];
	int i;

	if (uuid_parse(uuid, u) < 0)
		return NULL;
	for (i = 0; i < n; i++)
		if (!memcmp(c[i].uuid, u, 16) && (c[i].props & props))
			return &c[i];
	return NULL;
}

static const struct svc *svc_by_uuid(const struct svc *s, int n, const char *uuid)
{
	uint8_t u[16];
	int i;

	if (uuid_parse(uuid, u) < 0)
		return NULL;
	for (i = 0; i < n; i++)
		if (!memcmp(s[i].uuid, u, 16))
			return &s[i];
	return NULL;
}

/* Not a serial port: the services every device has (0x1800 Generic Access, 0x1801 Generic Attribute). */
static int generic_service(const struct svc *s)
{
	return !memcmp(s->uuid + 4, base_uuid + 4, 12) && !s->uuid[0] && !s->uuid[1] && s->uuid[2] == 0x18 &&
	       s->uuid[3] <= 0x01;
}

/* Turn notifications (or indications) of characteristic C on. 0, or -1. */
static int subscribe(struct gatt *g, const struct svc *s, const struct chr *c, const struct chr *all, int n)
{
	uint8_t req[5] = { ATT_WRITE_REQ }, rsp[8];
	uint16_t end = s->end;
	int i, cccd, len, tries;

	for (i = 0; i < n; i++)		/* its descriptors end where the next characteristic starts */
		if (all[i].decl > c->value && all[i].decl - 1 < end)
			end = all[i].decl - 1;
	cccd = c->value < end ? find_cccd(g, c->value + 1, end) : 0;
	if (cccd < 0)
		return -1;
	if (!cccd) {
		set_err(g, "its notify characteristic has no descriptor to turn notifications on with");
		return -1;
	}
	put16(req + 1, cccd);
	put16(req + 3, (c->props & PROP_NOTIFY) ? 1 : 2);
	for (tries = 0;; tries++) {
		len = att_req(g, req, sizeof(req), rsp, sizeof(rsp));
		if (len < 0) {
			set_err(g, "the link dropped when turning notifications on: refused by the device? "
				   "(the btconsole server's log says why)");
			return -1;
		}
		if (len > 0)
			return 0;
		if (tries || (g->att_error != ATT_ERR_AUTHENTICATION && g->att_error != ATT_ERR_ENCRYPTION &&
			      g->att_error != ATT_ERR_AUTHORIZATION && g->att_error != ATT_ERR_KEY_SIZE))
			break;
		/* It wants an encrypted link: get one (this pairs, if the device accepts it) and ask again. */
		fprintf(stderr, "[%s] the device wants an encrypted link: pairing, or using the stored key\r\n", prog);
		if (gatt_encrypt(g) < 0) {
			set_err(g, "the device wants an encrypted link, and asking for one failed: %s", strerror(errno));
			return -1;
		}
	}
	if (g->att_error == ATT_ERR_AUTHENTICATION || g->att_error == ATT_ERR_ENCRYPTION)
		set_err(g, "turning notifications on failed: %s. Is it in pairing mode?", att_error_text(g->att_error));
	else
		set_err(g, "turning notifications on failed: %s", att_error_text(g->att_error));
	return -1;
}

/* The PSM a btconsole server names in its service: 0 if it can't be read. */
static unsigned read_psm(struct gatt *g, const struct chr *c)
{
	uint8_t req[3] = { ATT_READ_REQ }, rsp[8];
	int len, tries;

	put16(req + 1, c->value);
	for (tries = 0; tries < 2; tries++) {
		len = att_req(g, req, sizeof(req), rsp, sizeof(rsp));
		if (len >= 3)
			return get16(rsp + 1);
		if (len != 0 || tries || (g->att_error != ATT_ERR_AUTHENTICATION && g->att_error != ATT_ERR_ENCRYPTION))
			break;
		fprintf(stderr, "[%s] the device wants an encrypted link: pairing, or using the stored key\r\n", prog);
		if (gatt_encrypt(g) < 0)
			break;
	}
	return 0;
}

static int raw_send(struct gatt *g, const uint8_t *p, size_t len);

static int use(struct gatt *g, const struct svc *s, const struct chr *c, int n, const struct chr *w,
	       const struct chr *nt, const char *name, unsigned flags, const struct gatt_want *want)
{
	static struct telnet telnet;
	uint8_t hello[64];

	if (subscribe(g, s, nt, c, n) < 0)
		return -1;
	g->write_handle = w->value;
	g->notify_handle = nt->value;
	g->with_response = !(w->props & PROP_WRITE_NO_RSP) || ((flags & BLE_WRITE_RSP) && (w->props & PROP_WRITE));
	g->chunk = g->mtu - 3;
	if ((flags & BLE_CHUNK_20) && g->chunk > 20)
		g->chunk = 20;
	snprintf(g->profile, sizeof(g->profile), "%s", name);
	if ((flags & BLE_TELNET) && !want->raw) {
		memset(&telnet, 0, sizeof(telnet));
		g->telnet = &telnet;
		if (raw_send(g, hello, telnet_start(g->telnet, want->baud, hello)) < 0) {
			set_err(g, "the link dropped");
			return -1;
		}
	}
	return 0;
}

static int exchange_mtu(struct gatt *g, int ms)
{
	uint8_t req[3] = { ATT_MTU_REQ, ATT_MAX_MTU & 0xff, ATT_MAX_MTU >> 8 }, rsp[8];
	int len;

	if (g->mtu)		/* once a connection: a second time round (no L2CAP channel after all) keeps it */
		return 0;
	g->mtu = ATT_DEFAULT_MTU;
	len = att_req_for(g, req, sizeof(req), rsp, sizeof(rsp), ms);
	if (len < 0)
		return -1;
	if (len >= 3 && get16(rsp + 1) >= ATT_DEFAULT_MTU)
		g->mtu = get16(rsp + 1) < ATT_MAX_MTU ? get16(rsp + 1) : ATT_MAX_MTU;
	return 0;
}

int gatt_hello(struct gatt *g)
{
	return exchange_mtu(g, ATT_HELLO_MS);
}

int gatt_setup(struct gatt *g, const struct gatt_want *want)
{
	struct svc svcs[MAX_SERVICES];
	struct chr chrs[MAX_CHARS];
	const struct chr *w, *nt;
	const struct svc *s;
	char list[sizeof(g->err)] = "", u[37];
	int n, nc, i;
	size_t k;

	g->qlen = 0;
	g->write_handle = g->notify_handle = 0;

	if (exchange_mtu(g, ATT_TIMEOUT_MS) < 0)
		return -1;

	n = find_services(g, svcs, MAX_SERVICES);
	if (n < 0)
		return -1;

	/* --service, --write and --notify: an adapter we don't know */
	if (want->service) {
		s = svc_by_uuid(svcs, n, want->service);
		if (!s) {
			set_err(g, "the device has no service %s", want->service);
			return -1;
		}
		nc = find_chars(g, s, chrs, MAX_CHARS);
		if (nc < 0)
			return -1;
		w = chr_by_uuid(chrs, nc, want->write, PROP_WRITE | PROP_WRITE_NO_RSP);
		nt = chr_by_uuid(chrs, nc, want->notify, PROP_NOTIFY | PROP_INDICATE);
		if (!w || !nt) {
			set_err(g, "service %s has no %s characteristic %s", want->service,
				w ? "notifying" : "writable", w ? want->notify : want->write);
			return -1;
		}
		return use(g, s, chrs, nc, w, nt, "custom", 0, want);
	}

	/* a known adapter: the first profile (or the one asked for) whose service the device has */
	for (k = 0; k < ble_n_profiles; k++) {
		const struct ble_profile *p = &ble_profiles[k];

		if (want->profile && strcasecmp(want->profile, p->name))
			continue;
		s = svc_by_uuid(svcs, n, p->service);
		if (!s)
			continue;
		nc = find_chars(g, s, chrs, MAX_CHARS);
		if (nc < 0)
			return -1;
		w = chr_by_uuid(chrs, nc, p->write, PROP_WRITE | PROP_WRITE_NO_RSP);
		nt = chr_by_uuid(chrs, nc, p->notify, PROP_NOTIFY | PROP_INDICATE);
		if (w && nt && !want->no_channel) {
			/* a btconsole server that also offers an L2CAP channel: the caller opens that */
			const struct chr *pc = chr_by_uuid(chrs, nc, BLE_PSM_UUID, PROP_READ);

			if (pc && (g->psm = read_psm(g, pc)) != 0) {
				snprintf(g->profile, sizeof(g->profile), "%s", p->name);
				return 0;
			}
		}
		if (w && nt && want->probe) {
			/* found, and left alone: gatt_setup again without probe subscribes */
			snprintf(g->profile, sizeof(g->profile), "%s", p->name);
			return 0;
		}
		if (w && nt)
			return use(g, s, chrs, nc, w, nt, p->name, p->flags, want);
	}
	if (want->profile) {
		set_err(g, "the device doesn't have the \"%s\" service", want->profile);
		return -1;
	}

	/*
	 * An adapter we don't know. A service of its own with exactly one characteristic to write to
	 * and one that notifies (they may be the same one) is how all of these work: try that.
	 */
	for (i = 0; i < n; i++) {
		int j, nw = 0, nn = 0;

		if (generic_service(&svcs[i]))
			continue;
		uuid_str(svcs[i].uuid, u);
		if (strlen(list) + 40 < sizeof(list))
			snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", *list ? ", " : "", u);
		nc = find_chars(g, &svcs[i], chrs, MAX_CHARS);
		if (nc < 0)
			return -1;
		w = nt = NULL;
		for (j = 0; j < nc; j++) {
			if (chrs[j].props & (PROP_WRITE | PROP_WRITE_NO_RSP)) {
				w = &chrs[j];
				nw++;
			}
			if (chrs[j].props & (PROP_NOTIFY | PROP_INDICATE)) {
				nt = &chrs[j];
				nn++;
			}
		}
		if (nw == 1 && nn == 1) {
			fprintf(stderr, "[%s] an adapter it doesn't know: trying its service %s\r\n", prog, u);
			return use(g, &svcs[i], chrs, nc, w, nt, "guessed", 0, want);
		}
	}
	set_err(g, "no serial service found on the device%s%.120s%s", *list ? " (it has: " : "", list,
		*list ? "). If one of those is it, name it with --service, --write and --notify" : "");
	return -1;
}

/* ---- relaying ---- */

static int raw_send(struct gatt *g, const uint8_t *p, size_t len)
{
	uint8_t pdu[ATT_MAX_MTU], rsp[8];

	if (!g->chunk || !g->write_handle) {
		errno = ENOTCONN;	/* nothing was subscribed to: there is nowhere to write */
		return -1;
	}
	while (len) {
		size_t n = len < g->chunk ? len : g->chunk;

		pdu[0] = g->with_response ? ATT_WRITE_REQ : ATT_WRITE_CMD;
		put16(pdu + 1, g->write_handle);
		memcpy(pdu + 3, p, n);
		if (g->with_response) {
			/* the answer paces us; a refused write isn't the end of the session */
			if (att_req(g, pdu, n + 3, rsp, sizeof(rsp)) < 0)
				return -1;
		} else if (att_write(g, pdu, n + 3) < 0) {
			return -1;
		}
		p += n;
		len -= n;
		if (g->pace_ms)
			usleep(g->pace_ms * 1000);
	}
	return 0;
}

int gatt_send(struct gatt *g, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint8_t enc[1024];

	if (g->stream) {
		while (len) {
			ssize_t n = send(g->fd, p, len, MSG_NOSIGNAL);

			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return -1;
			p += n;
			len -= n;
		}
		return 0;
	}
	if (!g->telnet)
		return raw_send(g, p, len);
	while (len) {
		size_t n = len < sizeof(enc) / 2 ? len : sizeof(enc) / 2;

		if (raw_send(g, enc, telnet_encode(g->telnet, p, n, enc)) < 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

ssize_t gatt_recv(struct gatt *g, void *buf, size_t len)
{
	uint8_t pdu[ATT_MAX_MTU + 8];
	size_t off;
	ssize_t n;

	if (g->stream) {
		n = recv(g->fd, buf, len, MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
			return 0;
		return n > 0 ? n : -1;
	}
	if (g->telnet && len > ATT_MAX_MTU)
		len = ATT_MAX_MTU;	/* what telnet_decode below takes at once: the rest stays queued */
	if (g->qlen) {
		n = g->qlen < len ? g->qlen : len;
		memcpy(buf, g->q, n);
		memmove(g->q, g->q + n, g->qlen - n);
		g->qlen -= n;
	} else {
		n = recv(g->fd, pdu, sizeof(pdu), MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return 0;
		if (n <= 0)
			return -1;
		off = att_other(g, pdu, n);
		if (!off)
			return 0;
		n -= off;
		if ((size_t)n > len)
			n = len;
		memcpy(buf, pdu + off, n);
	}
	if (g->telnet) {
		uint8_t reply[3 * ATT_MAX_MTU];
		size_t nreply = 0;

		if ((size_t)n > sizeof(reply) / 3)
			n = sizeof(reply) / 3;	/* never: one packet, or a queue read of a packet's size */
		n = telnet_decode(g->telnet, buf, n, reply, &nreply);
		if (nreply && raw_send(g, reply, nreply) < 0)
			return -1;
	}
	return n;
}

static ssize_t io_recv(void *ud, void *buf, size_t len)
{
	return gatt_recv(ud, buf, len);
}

static int io_send(void *ud, const void *buf, size_t len)
{
	return gatt_send(ud, buf, len);
}

static int io_pending(void *ud)
{
	return ((struct gatt *)ud)->qlen > 0;
}

struct console_io gatt_console(struct gatt *g)
{
	struct console_io io = { .fd = g->fd, .recv = io_recv, .send = io_send, .pending = io_pending, .ud = g };

	return io;
}
