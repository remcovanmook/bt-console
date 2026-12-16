// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The own backend's GATT server, on LE and over classic (PSM 31), and the console's service on
 * it, on LE only: a session for each connection that subscribes, its stream bridged
 * here, a notification per read.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/if_alg.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "daemon.h"
#include "ev.h"
#include "link.h"
#include "own.h"
#include "peers.h"
#include "util.h"

#ifndef SOL_ALG
#define SOL_ALG			279
#endif
#define MAX_CONNS		8
#define ATT_MTU_MAX		517	/* bluetoothd's: BT_ATT_MAX_LE_MTU */
#define MAX_KEYS		32
#define SOL_L2CAP		6
#define L2CAP_OPTIONS		1

struct l2cap_opts { uint16_t omtu, imtu, flush_to; uint8_t mode, fcs, max_tx; uint16_t txwin_size; };

static unsigned psm;		/* the L2CAP channel's, in the service; 0: none */
static int nus_at;		/* where the service starts in the table; 0: off */
static int att_lfd = -1, att_br_lfd = -1;	/* LE; classic (PSM 31) */

/*
 * ---- GATT ----
 *
 * The table is bluetoothd's, handle for handle, so that what a paired client remembers of this
 * address stays true whichever of the two answers (BlueZ src/gatt-database.c, and the adapter's
 * "attributes" file on a box that ran bluetoothd):
 *   Generic Access, 5 handles, or 7 where the kernel reports LL Privacy: Device Name, Appearance,
 *     and then Central Address Resolution too (populate_gap_service)
 *   Generic Attribute, 10 handles: Service Changed and its CCC, Client Supported Features, Database
 *     Hash; the last two handles stay empty, they are for EATT (populate_gatt_service)
 *   Device Information, 3 handles: PnP ID (populate_devinfo_service)
 *   while BLE is on, the Nordic UART Service as the bluetoothd backend registers it (bluez.c):
 *     where /var/lib/btconsole/ble-handle says bluetoothd put it, else at the first free handle; the
 *     RX, the L2CAP channel's PSM (unless --psm 0), TX with its CCC
 * With LL Privacy that is 0x0001-0x0007, 0x0008-0x0011, 0x0012-0x0014.
 */
enum { A_SVC, A_CHRC, A_NAME, A_APPEARANCE, A_CAR, A_SC, A_SC_CCC, A_CLI_FEAT, A_HASH, A_PNP, A_PSM, A_TX, A_TX_CCC, A_RX };

struct attr {
	uint16_t h, end;		/* end: a service's last handle */
	uint8_t kind, props;		/* props: a characteristic declaration's */
	uint8_t tlen, type[16];		/* 2 or 16 bytes, as on the air */
	uint8_t ulen, uuid[16];		/* a service's UUID */
};

#ifndef HANDLE_FILE
#define HANDLE_FILE	"/var/lib/btconsole/ble-handle"
#endif

static const uint8_t nus_base[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x00, 0x00, 0x40, 0x6e };
/* abdd3056-28fa-441d-a470-55a75a52553a: the UUID Apple defined for "the PSM of my L2CAP channel" */
static const uint8_t psm_uuid[16] = { 0x3a, 0x55, 0x52, 0x5a, 0xa7, 0x55, 0x70, 0xa4, 0x1d, 0x44, 0xfa, 0x28, 0x56, 0x30, 0xdd, 0xab };

static struct attr tab[40];
static int n_attr;
static uint16_t next_h, h_sc, h_tx;
static uint8_t db_hash[16];

struct conn {
	int fd, sess;		/* the ATT channel; the session's stream, or -1 */
	pid_t pid;
	uint16_t mtu;
	uint16_t sc_ccc, sc_stored;	/* its Service Changed CCC, and what its info file has */
	uint8_t subscribed, cli_feat, bredr;	/* bredr: on PSM 31 over classic, not on LE */
	uint8_t sc_keep;		/* its Service Changed CCC was written over an encrypted link: stored */
	unsigned stranger;		/* the timer that closes a link that stays unencrypted */
	uint16_t pend_len;		/* a notification the device hasn't taken yet */
	uint8_t pend[ATT_MTU_MAX];
	uint16_t rsp_len;		/* and a response: a client has one request out at a time */
	uint8_t rsp[ATT_MTU_MAX];
	char peer[18];
};

/* A link that isn't encrypted after this long, with pairing mode closed, gives its place back:
 * anyone can open ATT over LE, and the places are few. */
#define ATT_STRANGER_MS		30000

/* bluetoothd keeps a Service Changed subscription for each bearer (device.c: store_services) */
#define CCC_KEY(c)	((c)->bredr ? "CCC_BR/EDR" : "CCC_LE")

static struct conn conns[MAX_CONNS];

static struct attr *add(int kind, const uint8_t *type, int tlen)
{
	struct attr *a = &tab[n_attr++];

	a->h = next_h++;
	a->kind = kind;
	a->tlen = tlen;
	memcpy(a->type, type, tlen);
	return a;
}

static struct attr *add16(int kind, unsigned type)
{
	uint8_t t[2] = { type & 0xff, type >> 8 };

	return add(kind, t, 2);
}

static uint16_t last_end;

/*
 * A primary service that takes HANDLES handles, used or not, as gatt_db_add_service() reserves
 * them; at AT, or after the last one.
 */
static struct attr *service(const uint8_t *uuid, int ulen, int handles, unsigned at)
{
	struct attr *a;

	next_h = at > last_end ? at : last_end + 1u;
	a = add16(A_SVC, 0x2800);
	a->end = last_end = a->h + handles - 1;
	a->ulen = ulen;
	memcpy(a->uuid, uuid, ulen);
	return a;
}

static void chrc(int kind, const uint8_t *type, int tlen, int props)
{
	uint16_t end = tab[n_attr - 1].end;
	struct attr *a = add16(A_CHRC, 0x2803);

	a->props = props;
	a->end = end;
	add(kind, type, tlen)->end = end;
}

static void chrc16(int kind, unsigned type, int props)
{
	uint8_t t[2] = { type & 0xff, type >> 8 };

	chrc(kind, t, 2, props);
}

static void descriptor(int kind, unsigned type)
{
	uint16_t end = tab[n_attr - 1].end;

	add16(kind, type)->end = end;
}

static void nus_uuid(uint8_t *out, int which)
{
	memcpy(out, nus_base, 16);
	out[12] = which;
}

static int find(uint16_t h)
{
	int i;

	for (i = 0; i < n_attr; i++)
		if (tab[i].h == h)
			return i;
	return -1;
}

static int encrypted(const struct conn *c)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(sec);

	return getsockopt(c->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) == 0 && sec.level >= BT_SECURITY_MEDIUM;
}

/*
 * An attribute's value into out (at least 32 bytes, 248 for the name); its length, or minus the ATT
 * error for a read. As bluetoothd's check_permissions(): not permitted comes before not encrypted.
 */
static int attr_value(const struct conn *c, int i, uint8_t *out)
{
	const struct attr *a = &tab[i];

	switch (a->kind) {
	case A_SVC:
		memcpy(out, a->uuid, a->ulen);
		return a->ulen;
	case A_CHRC:
		out[0] = a->props;
		out[1] = a[1].h & 0xff;
		out[2] = a[1].h >> 8;
		memcpy(out + 3, a[1].type, a[1].tlen);
		return 3 + a[1].tlen;
	case A_NAME:
		memcpy(out, own_name, strlen(own_name));
		return strlen(own_name);
	case A_APPEARANCE:	/* from the class of device, as gap_appearance_read_cb() makes it */
		out[0] = own_class & 0xff;
		out[1] = (own_class >> 8) & 0x1f;
		return 2;
	case A_CAR:		/* no address resolution for this device in the controller */
		out[0] = 0;
		return 1;
	case A_SC_CCC:
		out[0] = c ? c->sc_ccc & 0xff : 0;
		out[1] = 0;
		return 2;
	case A_CLI_FEAT:
		out[0] = c ? c->cli_feat : 0;
		return 1;
	case A_HASH:
		memcpy(out, db_hash, 16);
		return 16;
	case A_PNP:		/* source 2 (USB), 1d6b:0246, version 5.85: bluetoothd's default Device ID */
		memcpy(out, "\x02\x6b\x1d\x46\x02\x55\x05", 7);
		return 7;
	case A_PSM:		/* the bluetoothd backend's flags are read and encrypt-read */
		if (c && !encrypted(c))
			return -0x0f;
		out[0] = psm & 0xff;
		out[1] = psm >> 8;
		return 2;
	case A_TX_CCC:
		out[0] = c ? c->subscribed : 0;
		out[1] = 0;
		return 2;
	}
	return -0x02;		/* Service Changed, TX, RX: read not permitted */
}

/*
 * The Database Hash: AES-CMAC with a key of zeroes over every declaration (handle, type, value),
 * from the kernel's crypto as bluetoothd takes it; without that there is no hash characteristic
 * (gatt_db_hash_support). The specification adds the CCC descriptors (handle and type), but
 * bluetoothd's gen_hash_m() skips attributes without a stored value, which its CCCs are: so do we.
 */
static int hash_table(int check_only)
{
	struct sockaddr_alg sa = { .salg_family = AF_ALG, .salg_type = "hash", .salg_name = "cmac(aes)" };
	uint8_t key[16] = { 0 }, m[40 * 24], *p = m;
	int alg = socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0), fd = -1, ok = 0, i;

	for (i = 0; i < n_attr && !check_only; i++) {
		const struct attr *a = &tab[i];

		if (a->kind != A_SVC && a->kind != A_CHRC)
			continue;
		*p++ = a->h & 0xff;
		*p++ = a->h >> 8;
		*p++ = a->type[0];
		*p++ = a->type[1];
		p += attr_value(NULL, i, p);
	}
	if (alg >= 0 && bind(alg, (struct sockaddr *)&sa, sizeof(sa)) == 0 &&
	    setsockopt(alg, SOL_ALG, ALG_SET_KEY, key, sizeof(key)) == 0 && (fd = accept4(alg, NULL, NULL, SOCK_CLOEXEC)) >= 0)
		ok = check_only || (send(fd, m, p - m, 0) == p - m && read(fd, db_hash, 16) == 16);
	if (fd >= 0)
		close(fd);
	if (alg >= 0)
		close(alg);
	return ok;
}

void gatt_build(void)
{
	static const uint8_t gap[2] = { 0x00, 0x18 }, gatt[2] = { 0x01, 0x18 }, dis[2] = { 0x0a, 0x18 };

	next_h = 1;
	service(gap, 2, own_ll_privacy ? 7 : 5, 1);
	chrc16(A_NAME, 0x2a00, 0x02);
	chrc16(A_APPEARANCE, 0x2a01, 0x02);
	if (own_ll_privacy)
		chrc16(A_CAR, 0x2aa6, 0x02);
	service(gatt, 2, 10, 0);
	chrc16(A_SC, 0x2a05, 0x20);
	h_sc = tab[n_attr - 1].h;
	descriptor(A_SC_CCC, 0x2902);
	chrc16(A_CLI_FEAT, 0x2b29, 0x0a);
	if (hash_table(1))
		chrc16(A_HASH, 0x2b2a, 0x02);
	else
		logmsg("no cmac(aes) from the kernel: no Database Hash");
	service(dis, 2, 3, 0);
	chrc16(A_PNP, 0x2a50, 0x02);
	hash_table(0);
}

/* the console's service, added to the table */
static void nus_table(void)
{
	uint8_t u[16];
	unsigned h = 0;
	FILE *f;

	nus_at = n_attr;
	/* where bluetoothd put the console's service on this box: it counts up at every registration */
	f = fopen(HANDLE_FILE, "re");
	if (f) {
		if (fscanf(f, "%u", &h) != 1 || h > 0xff00)
			h = 0;
		fclose(f);
	}
	/*
	 * In bluetoothd's order (5.85, from the bluetoothd backend's objects): RX, the PSM, TX and its CCC.
	 * A Mac that paired under bluetoothd uses the handles it cached, without discovering again.
	 */
	nus_uuid(u, 1);
	service(u, 16, psm ? 8 : 6, h);
	nus_uuid(u, 2);
	chrc(A_RX, u, 16, 0x0c);
	if (psm)
		chrc(A_PSM, psm_uuid, 16, 0x02);
	nus_uuid(u, 3);
	chrc(A_TX, u, 16, 0x10);
	h_tx = tab[n_attr - 1].h;
	descriptor(A_TX_CCC, 0x2902);
	hash_table(0);
}

/*
 * A response to the device. The socket doesn't block: with its buffer full of notifications (the
 * session's output, faster than the device takes it) the response waits here for room (on_att),
 * where it used to be lost, or to cost the connection. 0, or -1: the channel is gone.
 */
static int att_send(struct conn *c, const uint8_t *buf, size_t len)
{
	if (c->rsp_len)
		return 0;	/* a second request before the first was answered: not ATT; the first stands */
	if (write(c->fd, buf, len) >= 0)
		return 0;
	if (errno != EAGAIN && errno != EWOULDBLOCK)
		return -1;
	if (len > sizeof(c->rsp))
		return 0;
	memcpy(c->rsp, buf, len);
	c->rsp_len = len;
	ev_set_events(c->fd, POLLIN | POLLOUT);
	return 0;
}

static void att_error(struct conn *c, uint8_t op, uint16_t h, uint8_t code)
{
	uint8_t e[5] = { 0x01, op, h & 0xff, h >> 8, code };

	att_send(c, e, 5);
}


/* Is there a key for this device from an LE pairing? An encrypted link alone doesn't say so. */
#define bonded(peer)	own_has_keys(peer, 1)

static void on_sess(int fd, short revents, void *ud);

/* A subscription to TX: a session, if the peer table allows one. */
static void start_session(struct conn *c)
{
	char why[128], link[128];
	bdaddr_t pa;
	int sp[2];
	pid_t pid;

	if (c->sess >= 0)
		return;
	if (c->bredr)
		snprintf(why, sizeof(why), "the service is on LE only");
	if (c->bredr || peers_may_start(c->peer, T_SERVICE, why, sizeof(why)) < 0) {
		uint8_t n[64] = { 0x1b, h_tx & 0xff, h_tx >> 8 };
		int len = snprintf((char *)n + 3, sizeof(n) - 3, "\r\nbtconsole: refused: %s\r\n", why);

		logmsg("%s: refused on the service: %s", c->peer, why);
		if (len > (int)sizeof(n) - 4)
			len = sizeof(n) - 4;	/* what snprintf() wrote: a long reason is cut */
		if (len > c->mtu - 3)
			len = c->mtu - 3;
		if (write(c->fd, n, 3 + len) < 0) { }
		c->subscribed = 0;
		return;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0)
		return;
	str2ba(c->peer, &pa);
	link_describe(link, sizeof(link), opt.storage, own_index, &own_addr, &pa, 1, c->fd);
	pid = session_start(sp[0], c->peer, &own_addr, link, T_SERVICE);
	close(sp[0]);
	if (pid < 0) {
		close(sp[1]);
		return;
	}
	c->pid = pid;
	c->sess = sp[1];
	ev_add(c->sess, POLLIN, on_sess, c);
	logmsg("%s: session started on the service (packets of %u)", c->peer, c->mtu - 3);
}

/* The session of this connection ends; the connection stays. */
static void end_session(struct conn *c)
{
	c->pend_len = 0;
	if (c->pid > 0)
		kill(c->pid, SIGTERM);
	if (c->sess >= 0) {
		ev_del(c->sess);
		close(c->sess);
	}
	c->sess = -1;
	c->pid = 0;
	c->subscribed = 0;
}

static void drop(struct conn *c, const char *why)
{
	logmsg("%s: %s", c->peer, why);
	/* a bonded device's Service Changed subscription outlives the connection (att_disconnected());
	 * one written over a link that wasn't encrypted is anyone's who claims the device's address */
	if (c->sc_ccc && c->sc_keep && c->sc_ccc != c->sc_stored && bonded(c->peer))
		own_info_set_num(c->peer, "ServiceChanged", CCC_KEY(c), c->sc_ccc);
	if (c->stranger)
		ev_cancel(c->stranger);
	c->stranger = 0;
	c->rsp_len = 0;
	end_session(c);
	ev_del(c->fd);
	close(c->fd);
	c->fd = -1;
}

/*
 * bluetoothd, when it starts, owes every bonded device that subscribed to Service Changed an
 * indication for the whole table, and sends it when the device next connects
 * (btd_gatt_database_restore_svc_chng_ccc). That is what makes a client look again after the
 * daemon changed, and so also after bluetoothd and this took over from each other.
 */
static struct { char peer[18]; uint8_t bredr; } told[2 * MAX_KEYS];
static int n_told;

static void att_connected(struct conn *c)
{
	char v[16];
	int i;

	if (own_info_get(c->peer, "ServiceChanged", CCC_KEY(c), v, sizeof(v)) == 0)
		c->sc_ccc = c->sc_stored = atoi(v);
	for (i = 0; i < n_told; i++)
		if (!strcmp(told[i].peer, c->peer) && told[i].bredr == c->bredr)
			return;
	if (c->sc_ccc & 2) {
		uint8_t ind[7] = { 0x1d, h_sc & 0xff, h_sc >> 8, 0x01, 0x00, 0xff, 0xff };

		if (write(c->fd, ind, 7) < 0) { }
	}
	if (n_told < 2 * MAX_KEYS) {
		snprintf(told[n_told].peer, 18, "%s", c->peer);
		told[n_told++].bredr = c->bredr;
	}
}

static void att_pdu(struct conn *c, const uint8_t *p, ssize_t n)
{
	uint8_t rsp[ATT_MTU_MAX], v[256];
	uint16_t start = n >= 3 ? p[1] | p[2] << 8 : 0, end = n >= 5 ? p[3] | p[4] << 8 : 0;
	int i, len = 0, size = 0, vl, at = find(start), off;	/* at: for a read or write, the attribute */
	const struct attr *a;

	switch (p[0]) {
	case 0x1d:	/* an indication of the client's own (its Service Changed): confirm it */
		rsp[0] = 0x1e;
		att_send(c, rsp, 1);
		return;
	case 0x02:	/* MTU: bluetoothd's is 517 */
		c->mtu = start < 23 ? 23 : start > ATT_MTU_MAX ? ATT_MTU_MAX : start;
		rsp[0] = 0x03; rsp[1] = ATT_MTU_MAX & 0xff; rsp[2] = ATT_MTU_MAX >> 8;
		len = 3;
		break;
	case 0x10:	/* Read By Group Type: the primary services */
		if (n != 7 || p[5] != 0x00 || p[6] != 0x28) {
			att_error(c, p[0], start, 0x10);
			return;
		}
		rsp[0] = 0x11;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end || a->kind != A_SVC)
				continue;
			if ((size && size != a->ulen) || len + 4 + a->ulen > c->mtu)
				break;
			size = a->ulen;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			rsp[len + 2] = a->end & 0xff; rsp[len + 3] = a->end >> 8;
			memcpy(rsp + len + 4, a->uuid, a->ulen);
			len += 4 + a->ulen;
		}
		rsp[1] = 4 + size;
		break;
	case 0x08:	/* Read By Type: characteristics, or a value by its type (the name) */
		rsp[0] = 0x09;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end || a->tlen != n - 5 || memcmp(a->type, p + 5, a->tlen))
				continue;
			vl = attr_value(c, i, v);
			if (vl < 0 && !size) {		/* the first one can't be read: that is the answer */
				att_error(c, p[0], a->h, -vl);
				return;
			}
			if (vl > c->mtu - 4)
				vl = c->mtu - 4;
			if (vl < 0 || (size && size != vl) || len + 2 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			memcpy(rsp + len + 2, v, vl);
			len += 2 + vl;
		}
		rsp[1] = 2 + size;
		break;
	case 0x04:	/* Find Information: handles and their types */
		rsp[0] = 0x05;
		len = 2;
		for (i = 0; i < n_attr; i++) {
			a = &tab[i];
			if (a->h < start || a->h > end)
				continue;
			if ((size && size != a->tlen) || len + 2 + a->tlen > c->mtu)
				break;
			size = a->tlen;
			rsp[len] = a->h & 0xff; rsp[len + 1] = a->h >> 8;
			memcpy(rsp + len + 2, a->type, a->tlen);
			len += 2 + a->tlen;
		}
		rsp[1] = size == 2 ? 1 : 2;
		break;
	case 0x0a:	/* Read */
	case 0x0c:	/* Read Blob: from an offset */
		off = p[0] == 0x0c && n >= 5 ? end : 0;
		vl = at < 0 ? -0x01 : attr_value(c, at, v);
		if (vl >= 0 && off > vl)
			vl = -0x07;
		if (vl < 0) {
			att_error(c, p[0], start, -vl);
			return;
		}
		vl = vl - off > c->mtu - 1 ? c->mtu - 1 : vl - off;
		rsp[0] = p[0] + 1;
		memcpy(rsp + 1, v + off, vl);
		len = 1 + vl;
		size = 1;
		break;
	case 0x12:	/* Write Request */
	case 0x52:	/* Write Command */
		a = at < 0 ? NULL : &tab[at];
		vl = !a ? 0x01 : 0;
		if (a && a->kind != A_SC_CCC && a->kind != A_CLI_FEAT && a->kind != A_TX_CCC && a->kind != A_RX)
			vl = 0x03;
		/* the bluetoothd backend's flags: encrypt-notify, encrypt-write */
		else if (a && (a->kind == A_TX_CCC || a->kind == A_RX) && !encrypted(c))
			vl = 0x0f;	/* insufficient encryption: the client pairs, or encrypts */
		else if (a && a->kind != A_RX && n < 4)
			vl = 0x0d;
		/* a client never takes back a feature it has claimed (cli_feat_write_cb) */
		else if (a && a->kind == A_CLI_FEAT && (c->cli_feat & ~p[3] & 0x07))
			vl = 0x13;
		if (vl) {
			if (p[0] == 0x12)
				att_error(c, p[0], start, vl);
			return;
		}
		if (a->kind == A_SC_CCC) {
			c->sc_ccc = p[3];
			c->sc_keep = encrypted(c);
		} else if (a->kind == A_CLI_FEAT) {
			c->cli_feat |= p[3] & 0x07;
		} else if (a->kind == A_TX_CCC) {
			c->subscribed = p[3] & 1;
			if (c->subscribed && !bonded(c->peer)) {
				logmsg("%s: refused: not paired with this adapter (no stored key)", c->peer);
				drop(c, "disconnected");
				return;
			}
			if (c->subscribed) {
				start_session(c);
			} else if (c->sess >= 0) {
				/* as under bluetoothd: a client that missed the start of its session
				 * turns them off and on for a new one (the Windows client, gatt.c) */
				logmsg("%s: unsubscribed: ending its session", c->peer);
				end_session(c);
			}
		} else if (c->sess >= 0 && n > 3 && send(c->sess, p + 3, n - 3, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
			/* the session isn't reading (its pty is full): the input is dropped, as under bluetoothd;
			 * waiting here would stop every transport, this being the daemon's one loop */
		}
		if (p[0] == 0x52)
			return;
		rsp[0] = 0x13;
		len = 1;
		size = 1;
		break;
	case 0x1e:	/* a confirmation */
		return;
	default:
		if (!(p[0] & 0x40))
			att_error(c, p[0], start, 0x06);
		return;
	}
	if (!size && p[0] != 0x02) {
		att_error(c, p[0], start, 0x0a);	/* nothing of the kind in that range */
		return;
	}
	if (att_send(c, rsp, len) < 0)
		drop(c, "ATT channel closed");
}


/* What the session writes, as notifications of TX. */
static void on_sess(int fd, short revents, void *ud)
{
	struct conn *c = ud;
	uint8_t buf[ATT_MTU_MAX];
	ssize_t n;

	if (c->pend_len) {	/* not watched for input meanwhile: it hung up */
		if (revents & (POLLHUP | POLLERR))
			drop(c, "session over");
		return;
	}
	buf[0] = 0x1b;
	buf[1] = h_tx & 0xff;
	buf[2] = h_tx >> 8;
	n = read(c->sess, buf + 3, c->mtu - 3);
	if (n <= 0) {
		drop(c, "session over");
	} else if (write(c->fd, buf, 3 + n) < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			drop(c, "disconnected");
			return;
		}
		/* the device isn't taking it: keep this one and leave the session's output where it is
		 * until it does (on_att); waiting in write() would stop every transport */
		memcpy(c->pend, buf, 3 + n);
		c->pend_len = 3 + n;
		ev_set_events(c->sess, 0);
		ev_set_events(c->fd, POLLIN | POLLOUT);
	}
}

static void on_att(int fd, short revents, void *ud)
{
	struct conn *c = ud;
	uint8_t buf[ATT_MTU_MAX + 8];
	ssize_t n;

	if (revents & POLLOUT) {	/* room again: the response that waited, then the notification */
		if (c->rsp_len && write(fd, c->rsp, c->rsp_len) >= 0)
			c->rsp_len = 0;
		else if (c->rsp_len && errno != EAGAIN && errno != EWOULDBLOCK) {
			drop(c, "disconnected");
			return;
		}
		if (!c->rsp_len && c->pend_len) {
			if (write(fd, c->pend, c->pend_len) >= 0) {
				c->pend_len = 0;
				if (c->sess >= 0)
					ev_set_events(c->sess, POLLIN);
			} else if (errno != EAGAIN && errno != EWOULDBLOCK) {
				drop(c, "disconnected");
				return;
			}
		}
		if (!c->rsp_len && !c->pend_len)
			ev_set_events(fd, POLLIN);
	}
	if (!(revents & (POLLIN | POLLHUP | POLLERR)))
		return;
	n = read(fd, buf, sizeof(buf));
	if (n < 0 && errno == EAGAIN)
		return;
	if (n <= 0)
		drop(c, "disconnected");
	else
		att_pdu(c, buf, n);
}

static void stranger_timeout(void *ud)
{
	struct conn *c = ud;

	c->stranger = 0;
	/*
	 * Whose it is, the stored key says: a link is encrypted for any device that asks, paired
	 * here or not (the kernel pairs without bonding outside pairing mode too).
	 */
	if (c->fd < 0 || c->sess >= 0 || (encrypted(c) && (opt.insecure || own_has_keys(c->peer, !c->bredr))))
		return;
	if (pairing_left() > 0) {	/* it may be pairing: a Mac asks its user first */
		c->stranger = ev_after(ATT_STRANGER_MS, stranger_timeout, c);
		return;
	}
	drop(c, encrypted(c) ? "not a paired device, after 30 s: ATT channel closed" :
				  "not encrypted after 30 s: ATT channel closed");
}

/* A device opened ATT, on LE or over classic (ud non-NULL): with the MTU over classic from L2CAP. */
static void on_att_accept(int lfd, short revents, void *ud)
{
	struct sockaddr_l2 peer;
	struct l2cap_opts o;
	socklen_t len = sizeof(peer), ol = sizeof(o);
	/* non-blocking: a device that takes nothing must not stop the loop in write() */
	int s = accept4(lfd, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC | SOCK_NONBLOCK), i, bredr = ud != NULL;
	char who[18];
	int k, same;

	if (s < 0)
		return;
	for (i = 0; i < MAX_CONNS && conns[i].fd >= 0; i++)
		;
	ba2str(&peer.l2_bdaddr, who);
	for (k = 0, same = 0; k < MAX_CONNS; k++) {
		struct pollfd q = { .fd = conns[k].fd };

		if (conns[k].fd < 0 || strcmp(conns[k].peer, who) || conns[k].bredr != bredr)
			continue;
		/* one of its that has hung up, and whose turn in this round hasn't come: gone first */
		if (poll(&q, 1, 0) > 0 && (q.revents & (POLLHUP | POLLERR))) {
			drop(&conns[k], "disconnected");
			if (i == MAX_CONNS)
				i = k;
			continue;
		}
		same++;
	}
	/* one on LE and one over classic is what a device has: no more, so one can't take every slot,
	 * and each counted by itself, so that classic ones (which any device may open) don't take LE's */
	if (i == MAX_CONNS || same >= 1) {
		close(s);
		return;
	}
	conns[i] = (struct conn){ .fd = s, .sess = -1, .mtu = 23, .bredr = bredr };
	if (bredr && getsockopt(s, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) == 0)
		conns[i].mtu = o.omtu < 23 ? 23 : o.omtu > ATT_MTU_MAX ? ATT_MTU_MAX : o.omtu;
	ba2str(&peer.l2_bdaddr, conns[i].peer);
	logmsg("%s: ATT channel open%s", conns[i].peer, bredr ? " (classic)" : "");
	ev_add(s, POLLIN, on_att, &conns[i]);
	/* over classic too: PSM 31 is behind encryption, which any device gets (stranger_timeout()) */
	conns[i].stranger = ev_after(ATT_STRANGER_MS, stranger_timeout, &conns[i]);
	att_connected(&conns[i]);
}

/*
 * ATT over classic, on PSM 31, as bluetoothd's btd_gatt_database_new() listens: security medium,
 * MTU 517, with no exchange (the L2CAP MTU is the ATT MTU). Not for the console, which is on LE
 * only, but a Mac that paired under bluetoothd asks for it before RFCOMM, and drops the whole link
 * when it is refused (tested on the i1340P). The classic link it keeps up is dropped once the
 * console's session ends (peers.c).
 */
static void att_br_listen(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = own_addr, .l2_psm = htole16(31),
				 .l2_bdaddr_type = BDADDR_BREDR };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	struct l2cap_opts o;
	socklen_t ol = sizeof(o);
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 ||
	    getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) < 0 ||
	    (o.imtu = o.omtu = ATT_MTU_MAX, setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, sizeof(o))) < 0 ||
	    listen(fd, 4) < 0) {
		logmsg("ATT over classic (PSM 31): %s", strerror(errno));
		if (fd >= 0)
			close(fd);
		return;
	}
	att_br_lfd = fd;
	ev_add(fd, POLLIN, on_att_accept, (void *)1);
}

/* The ATT channel on LE, as bluetoothd's btd_gatt_database_new() listens. */
int gatt_start(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_bdaddr = own_addr, .l2_cid = htole16(4),
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	int i;

	for (i = 0; i < MAX_CONNS; i++)
		conns[i].fd = conns[i].sess = -1;
	att_lfd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);
	if (att_lfd < 0 || bind(att_lfd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(att_lfd, 4) < 0) {
		logmsg("the ATT channel: %s: no GATT", strerror(errno));
		if (att_lfd >= 0)
			close(att_lfd);
		att_lfd = -1;
		return -1;
	}
	ev_add(att_lfd, POLLIN, on_att_accept, NULL);
	att_br_listen();
	return 0;
}

void gatt_stop(void)
{
	int i;

	gatt_service_off("stopping");
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].fd >= 0)
			drop(&conns[i], "stopping");
	if (att_lfd >= 0) {
		ev_del(att_lfd);
		close(att_lfd);
		att_lfd = -1;
	}
	if (att_br_lfd >= 0) {
		ev_del(att_br_lfd);
		close(att_br_lfd);
		att_br_lfd = -1;
	}
}

/* Tell the clients that subscribed to Service Changed that these handles changed. */
static void sc_indicate(uint16_t start, uint16_t end)
{
	uint8_t ind[7] = { 0x1d, h_sc & 0xff, h_sc >> 8, start & 0xff, start >> 8, end & 0xff, end >> 8 };
	int i;

	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].fd >= 0 && conns[i].sc_ccc & 2 && write(conns[i].fd, ind, 7) < 0) { }
}

void gatt_service_on(unsigned with_psm)
{
	if (nus_at)
		return;
	psm = with_psm;
	nus_table();
	sc_indicate(tab[nus_at].h, tab[nus_at].end);
	logmsg("BLE: the service at 0x%04x-0x%04x%s", tab[nus_at].h, tab[nus_at].end,
	       psm ? ", with the L2CAP channel's PSM" : "");
}

void gatt_service_off(const char *why)
{
	uint16_t start, end;
	int i;

	if (!nus_at)
		return;
	start = tab[nus_at].h;
	end = tab[nus_at].end;
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].sess >= 0) {
			if (conns[i].pid > 0)
				kill(conns[i].pid, SIGTERM);
			ev_del(conns[i].sess);
			close(conns[i].sess);
			conns[i].sess = -1;
			conns[i].pid = 0;
			conns[i].subscribed = 0;
		}
	n_attr = nus_at;
	nus_at = 0;
	for (i = n_attr - 1; tab[i].kind != A_SVC; i--)
		;
	last_end = tab[i].end;
	hash_table(0);
	sc_indicate(start, end);
	logmsg("BLE: the service is off (%s)", why);
}

int gatt_service_is_on(void)
{
	return nus_at != 0;
}

void gatt_status(say_fn say, void *ud)
{
	int i, n = 0;

	for (i = 0; i < MAX_CONNS; i++)
		n += conns[i].fd >= 0;
	say(ud, "gatt att=%s connections=%d service=%s", att_lfd >= 0 ? "listening" : "off", n,
	    nus_at ? "on" : "off");
	if (nus_at)
		say(ud, "gatt service handles=0x%04x-0x%04x psm=0x%02x", tab[nus_at].h, tab[nus_at].end, psm);
}
