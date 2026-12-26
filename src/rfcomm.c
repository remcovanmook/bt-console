// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole serve's RFCOMM transport: the listener on the channel, the bond check, the Serial
 * Port SDP record, and keeping the adapters connectable (docs/DESIGN.md, "How btconsole serve
 * works").
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "bt.h"
#include "daemon.h"
#include "ev.h"
#include "link.h"
#include "share.h"
#include "util.h"


/* ---- adapter management (kernel mgmt API) ---- */

#define MGMT_OP_READ_INDEX_LIST	0x0003
#define MGMT_OP_READ_INFO	0x0004
#define MGMT_OP_SET_CONNECTABLE	0x0007
#define MGMT_EV_CMD_COMPLETE	0x0001
#define MGMT_EV_CMD_STATUS	0x0002
#define MGMT_EV_INDEX_ADDED	0x0004
#define MGMT_EV_NEW_SETTINGS	0x0006
#define MGMT_SETTING_POWERED	(1 << 0)
#define MGMT_SETTING_CONNECTABLE (1 << 1)

struct mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

static int mgmt_open(void)
{
	struct sockaddr_hci addr;
	int fd;

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.hci_family = AF_BLUETOOTH;
	addr.hci_dev = HCI_DEV_NONE;
	addr.hci_channel = HCI_CHANNEL_CONTROL;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void mgmt_set_connectable(int fd, uint16_t index)
{
	struct {
		struct mgmt_hdr hdr;
		uint8_t val;
	} __attribute__((packed)) cmd = {
		{ htole16(MGMT_OP_SET_CONNECTABLE), htole16(index), htole16(1) }, 1
	};

	if (write(fd, &cmd, sizeof(cmd)) < 0)
		logmsg("hci%u: set connectable: %s", index, strerror(errno));
}

/*
 * Ask the adapter for its settings first; the answer (mgmt_event) turns connectable on only if
 * it's off. A change of the connectable setting makes the kernel redo the adapter's LE
 * advertising, so it isn't sent for nothing.
 */
static void mgmt_check(int fd, uint16_t index)
{
	struct mgmt_hdr hdr = { htole16(MGMT_OP_READ_INFO), htole16(index), 0 };

	if (write(fd, &hdr, sizeof(hdr)) < 0)
		logmsg("hci%u: read info: %s", index, strerror(errno));
}

/*
 * The kernel answers "busy" while another request to change connectable or discoverable is
 * pending for the adapter, e.g. bluetoothd's own after a power-on or a replug. When that one
 * changes the settings, MGMT_EV_NEW_SETTINGS says so and is acted on at once; for when it
 * doesn't, the adapter is asked again after a wait that doubles, from 2 s up to 30 s.
 */
#define MGMT_STATUS_BUSY	0x0a
#define RETRY_FIRST_MS		2000
#define RETRY_MAX_MS		30000
#define RETRY_SLOTS		8

static struct retry {
	int used;
	uint16_t index;
	int wait_ms;
	long long at;		/* now_ms() */
} retries[RETRY_SLOTS];

static void retry_later(uint16_t index)
{
	struct retry *r = NULL;
	int i;

	for (i = 0; i < RETRY_SLOTS; i++)
		if (retries[i].used && retries[i].index == index)
			r = &retries[i];
	for (i = 0; !r && i < RETRY_SLOTS; i++)
		if (!retries[i].used)
			r = &retries[i];
	if (!r) {
		logmsg("hci%u: adapter busy, not retrying (too many adapters waiting)", index);
		return;
	}
	/* not giving up: an adapter that isn't connectable is a console nobody can reach */
	if (!r->used) {
		r->used = 1;
		r->index = index;
		r->wait_ms = RETRY_FIRST_MS;
		logmsg("hci%u: adapter busy: waiting for it", index);
	} else if ((r->wait_ms *= 2) > RETRY_MAX_MS) {
		r->wait_ms = RETRY_MAX_MS;
	}
	r->at = now_ms() + r->wait_ms;
}

static void retry_done(uint16_t index)
{
	int i;

	for (i = 0; i < RETRY_SLOTS; i++)
		if (retries[i].used && retries[i].index == index)
			retries[i].used = 0;
}

/* Send the retries that are due. The time until the next one, for poll(), or -1. */
static int retry_run(int fd)
{
	long long now = now_ms(), next = -1;
	int i;

	for (i = 0; i < RETRY_SLOTS; i++) {
		if (!retries[i].used || retries[i].at == LONG_MAX)
			continue;
		if (retries[i].at <= now) {
			retries[i].at = LONG_MAX;	/* until the answer comes */
			mgmt_check(fd, retries[i].index);
		} else if (next < 0 || retries[i].at - now < next) {
			next = retries[i].at - now;
		}
	}
	return (int)next;
}

/* Ask for the adapters there are now; the answer comes as an event (mgmt_event). */
static void mgmt_read_index_list(int fd)
{
	struct mgmt_hdr hdr = { htole16(MGMT_OP_READ_INDEX_LIST), htole16(HCI_DEV_NONE), 0 };

	if (write(fd, &hdr, sizeof(hdr)) < 0)
		logmsg("mgmt: read index list: %s", strerror(errno));
}

/*
 * bluetoothd doesn't keep the adapter connectable, and it resets when the adapter is powered
 * off or re-added. Watch the settings and turn it back on whenever it goes off, on each selected
 * adapter: the ones there at the start, and any plugged in later.
 */
static void mgmt_event(int fd, const struct adapter_sel *sel)
{
	uint8_t buf[512];
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) >= (ssize_t)sizeof(struct mgmt_hdr)) {
		struct mgmt_hdr *h = (struct mgmt_hdr *)buf;
		uint16_t ev = le16toh(h->opcode), idx = le16toh(h->index), op;
		uint8_t *p = buf + sizeof(*h);
		size_t plen = n - sizeof(*h), k, count, found = 0;
		uint32_t settings;

		switch (ev) {
		case MGMT_EV_INDEX_ADDED:
			if (adapter_selected(sel, idx))
				mgmt_check(fd, idx);
			break;
		case MGMT_EV_NEW_SETTINGS:
			if (plen < 4 || !adapter_selected(sel, idx))
				break;
			settings = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
			if ((settings & MGMT_SETTING_POWERED) && !(settings & MGMT_SETTING_CONNECTABLE)) {
				logmsg("hci%u: no longer connectable, turning it back on", idx);
				mgmt_set_connectable(fd, idx);
			} else if (settings & MGMT_SETTING_CONNECTABLE) {
				retry_done(idx);	/* someone else's change made it so */
			}
			break;
		case MGMT_EV_CMD_COMPLETE:
		case MGMT_EV_CMD_STATUS:
			if (plen < 3)
				break;
			op = p[0] | p[1] << 8;
			if (op == MGMT_OP_READ_INDEX_LIST) {
				count = plen >= 5 && !p[2] ? (size_t)(p[3] | p[4] << 8) : 0;
				for (k = 0; k < count && 5 + 2 * k + 2 <= plen; k++) {
					uint16_t ix = p[5 + 2 * k] | p[6 + 2 * k] << 8;

					if (adapter_selected(sel, ix)) {
						mgmt_check(fd, ix);
						found++;
					}
				}
				if (!found && sel->name)
					logmsg("no adapter %s yet: waiting for it", sel->name);
				else if (!found)
					logmsg("no adapter yet: waiting for one");
				break;
			}
			if (op == MGMT_OP_READ_INFO) {
				/* address 6, version 1, manufacturer 2, supported settings 4, current 4 */
				if (p[2] == MGMT_STATUS_BUSY) {
					retry_later(idx);
					break;
				}
				if (p[2] || plen < 3 + 17)
					break;
				settings = p[16] | p[17] << 8 | p[18] << 16 | (uint32_t)p[19] << 24;
				if (!(settings & MGMT_SETTING_POWERED)) {
					retry_done(idx);	/* NEW_SETTINGS comes when it's powered */
				} else if (settings & MGMT_SETTING_CONNECTABLE) {
					retry_done(idx);
					logmsg("hci%u: connectable", idx);
				} else {
					mgmt_set_connectable(fd, idx);
				}
				break;
			}
			if (op != MGMT_OP_SET_CONNECTABLE)
				break;
			if (p[2] == MGMT_STATUS_BUSY) {
				retry_later(idx);
				break;
			}
			retry_done(idx);
			if (p[2])
				logmsg("hci%u: set connectable failed, mgmt status 0x%02x", idx, p[2]);
			else
				logmsg("hci%u: connectable", idx);
			break;
		}
	}
}

/* ---- SDP record (needs bluetoothd --compat for the local SDP socket) ---- */

#define SDP_UNIX_PATH		"/var/run/sdp"
#define SDP_ERROR_RSP		0x01
#define SDP_SVC_REGISTER_REQ	0x75
#define SDP_SVC_REGISTER_RSP	0x76

/*
 * The Serial Port record, as SDP data elements: a sequence of (attribute id, value) pairs.
 * 0x35 n: sequence of n bytes, 0x09: uint16, 0x19: UUID16, 0x08: uint8, 0x25 n: text.
 */
static const uint8_t sdp_record[] = {
	0x35, 0x4c,
	0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,		/* ServiceClassIDList: SerialPort */
	0x09, 0x00, 0x04, 0x35, 0x0c,				/* ProtocolDescriptorList: */
	      0x35, 0x03, 0x19, 0x01, 0x00,			/*   L2CAP */
	      0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x00,		/*   RFCOMM, channel (byte 26) */
	0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,		/* BrowseGroupList: public */
	0x09, 0x00, 0x09, 0x35, 0x08,				/* ProfileDescriptorList: */
	      0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x00,	/*   SerialPort 1.0 */
	0x09, 0x01, 0x00, 0x25, 0x0b, 'S', 'e', 'r', 'i', 'a', 'l', ' ', 'P', 'o', 'r', 't',
	0x09, 0x01, 0x01, 0x25, 0x09, 'b', 't', 'c', 'o', 'n', 's', 'o', 'l', 'e',
};
#define SDP_RECORD_CHANNEL	26
_Static_assert(sizeof(sdp_record) == 2 + 0x4c, "SDP record length");

/*
 * Register the record with bluetoothd over its local SDP socket (bluetoothd --compat), or with
 * the own backend. It stays published as long as the returned socket is open. -1 on failure, said once:
 * serve tries again every SDP_RETRY_MS, quietly, until it works (sdp_quiet).
 */
#define SDP_RETRY_MS	2000
static int sdp_quiet;

static int sdp_publish(uint8_t channel)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX, .sun_path = SDP_UNIX_PATH };
	uint8_t req[5 + 1 + sizeof(sdp_record)], rsp[64];
	size_t got = 0;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		if (!sdp_quiet++)
			logmsg("no local SDP server yet (bluetoothd with --compat): %s; "
			       "publishing the Serial Port record when there is one", strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	/* PDU header (id, transaction id, parameter length; big endian), flags (0: not persistent). */
	memset(req, 0, sizeof(req));
	req[0] = SDP_SVC_REGISTER_REQ;
	req[2] = 1;
	req[3] = (sizeof(req) - 5) >> 8;
	req[4] = (sizeof(req) - 5) & 0xff;
	memcpy(req + 6, sdp_record, sizeof(sdp_record));
	req[6 + SDP_RECORD_CHANNEL] = channel;
	errno = 0;
	if (write(fd, req, sizeof(req)) != (ssize_t)sizeof(req))
		goto fail;
	while (got < 5 || got < 5 + (size_t)(rsp[3] << 8 | rsp[4])) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (got == sizeof(rsp) || poll(&p, 1, 3000) <= 0)
			goto fail;
		n = read(fd, rsp + got, sizeof(rsp) - got);
		if (n <= 0)
			goto fail;
		got += n;
	}
	if (rsp[0] != SDP_SVC_REGISTER_RSP) {
		if (!sdp_quiet++)
			logmsg("SDP: registering the Serial Port record failed (%s)",
			       rsp[0] == SDP_ERROR_RSP ? "bluetoothd refused it" : "unexpected reply");
		close(fd);
		return -1;
	}
	logmsg("SDP: Serial Port record published for channel %u", channel);
	sdp_quiet = 0;
	return fd;
fail:
	if (!sdp_quiet++)
		logmsg("SDP: registering the Serial Port record failed: %s", errno ? strerror(errno) : "no reply");
	close(fd);
	return -1;
}


/* ---- server ---- */

/*
 * Is the peer bonded, i.e. did bluetoothd store a link key for it? An encrypted link alone
 * doesn't prove that: with no pairing agent the kernel accepts "just works" pairing without
 * bonding from any device, which gives an encrypted link with a throwaway key.
 */
static int peer_bonded(int sk, const bdaddr_t *peer)
{
	struct sockaddr_rc local;
	socklen_t len = sizeof(local);
	char pa[18];

	if (getsockname(sk, (struct sockaddr *)&local, &len) < 0)
		return 0;
	ba2str(peer, pa);
	return bonded_key(&local.rc_bdaddr, pa, 0);
}

/* ---- the transport ---- */

static int sk = -1, mfd = -1, sdp_fd = -1;
static unsigned retry_timer, sdp_timer;
static int listening_channel;

static void retry_tick(void *ud);

/* Send the retries that are due, and wake up for the next. */
static void retry_kick(void)
{
	int t;

	ev_cancel(retry_timer);
	retry_timer = 0;
	if (mfd >= 0 && (t = retry_run(mfd)) >= 0)
		retry_timer = ev_after(t, retry_tick, NULL);
}

static void retry_tick(void *ud)
{
	retry_timer = 0;
	retry_kick();
}

static void on_mgmt(int fd, short revents, void *ud)
{
	mgmt_event(fd, &opt.sel);
	retry_kick();
}

static void connectable_on(void)
{
	if (mfd >= 0)
		return;
	mfd = mgmt_open();
	if (mfd < 0) {
		logmsg("mgmt socket: %s (needs CAP_NET_ADMIN); not managing connectable", strerror(errno));
		return;
	}
	ev_add(mfd, POLLIN, on_mgmt, NULL);
	mgmt_read_index_list(mfd);
}

static void connectable_off(void)
{
	ev_cancel(retry_timer);
	retry_timer = 0;
	memset(retries, 0, sizeof(retries));
	if (mfd < 0)
		return;
	ev_del(mfd);
	close(mfd);
	mfd = -1;
}

static void sdp_try(void *ud);

/* The SDP server's end: it hangs up when bluetoothd stops, taking the record. */
static void on_sdp(int fd, short revents, void *ud)
{
	uint8_t junk[64];

	if (read(fd, junk, sizeof(junk)) > 0)
		return;
	logmsg("SDP: the server went away, and the record with it: publishing again when it is back");
	ev_del(fd);
	close(fd);
	sdp_fd = -1;
	sdp_quiet = 1;
	sdp_timer = ev_after(SDP_RETRY_MS / 2, sdp_try, NULL);
}

static uint32_t sdp_handle;	/* the record in our own SDP server (the own backend) */

static void sdp_try(void *ud)
{
	sdp_timer = 0;
	if (backend == BACKEND_SHARE) {	/* the record goes into the SDP server that btshare's programs share */
		share_record(opt.channel);
		return;
	}
	if (backend == BACKEND_OWN) {
		uint8_t rec[sizeof(sdp_record)];

		memcpy(rec, sdp_record, sizeof(rec));
		rec[SDP_RECORD_CHANNEL] = opt.channel;
		if ((sdp_handle = sdp_add(rec, sizeof(rec))))
			logmsg("SDP: Serial Port record published for channel %u", opt.channel);
		return;
	}
	if ((sdp_fd = sdp_publish(opt.channel)) < 0)
		sdp_timer = ev_after(SDP_RETRY_MS, sdp_try, NULL);
	else
		ev_add(sdp_fd, POLLIN, on_sdp, NULL);
}

static void sdp_off(void)
{
	ev_cancel(sdp_timer);
	sdp_timer = 0;
	sdp_quiet = 0;
	if (backend == BACKEND_SHARE)
		share_record(0);
	if (sdp_handle)
		sdp_remove(sdp_handle);
	sdp_handle = 0;
	if (sdp_fd < 0)
		return;
	ev_del(sdp_fd);
	close(sdp_fd);	/* bluetoothd drops the record */
	sdp_fd = -1;
}

static void on_accept(int fd, short revents, void *ud)
{
	struct sockaddr_rc raddr, laddr;
	socklen_t alen = sizeof(raddr), llen = sizeof(laddr);
	char peer[18], link[128];
	int nsk;

	nsk = accept4(fd, (struct sockaddr *)&raddr, &alen, SOCK_CLOEXEC);
	if (nsk < 0) {
		if (errno != EINTR && errno != ECONNABORTED && errno != EAGAIN)
			logmsg("accept: %s", strerror(errno));
		return;
	}
	ba2str(&raddr.rc_bdaddr, peer);
	if (!opt.insecure && !peer_bonded(nsk, &raddr.rc_bdaddr)) {
		logmsg("%s: refused: not paired with this adapter (no stored link key)", peer);
		close(nsk);
		return;
	}
	if (getsockname(nsk, (struct sockaddr *)&laddr, &llen) < 0)
		laddr.rc_bdaddr = bt_addr_any;
	link_describe(link, sizeof(link), backend == BACKEND_SHARE ? share_storage(peer) : opt.storage, -1, &laddr.rc_bdaddr,
		      &raddr.rc_bdaddr, 0, -1);
	session_start(nsk, peer, &laddr.rc_bdaddr, link, T_RFCOMM);
	close(nsk);
}

/* This kernel has no RFCOMM: not built in, and no module for it that could be loaded. */
static int unsupported;

static int listener_open(void)
{
	struct sockaddr_rc addr;
	struct bt_security sec;
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_RFCOMM);

	unsupported = fd < 0 && errno == EPROTONOSUPPORT;
	if (unsupported) {
		logmsg("RFCOMM: the running kernel has no support for it, or its rfcomm module is missing (after a kernel upgrade: reboot)");
		return -1;
	}
	if (fd < 0) {
		logmsg("RFCOMM socket: %s", strerror(errno));
		return -1;
	}
	/* Medium = encrypted link. Encryption alone doesn't mean paired: see peer_bonded(). */
	memset(&sec, 0, sizeof(sec));
	sec.level = opt.insecure ? BT_SECURITY_LOW : BT_SECURITY_MEDIUM;
	if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0) {
		/* no listener rather than one on links nobody asked the kernel to encrypt */
		logmsg("RFCOMM: BT_SECURITY: %s: not listening", strerror(errno));
		close(fd);
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	/* By address: listen on that adapter only. It doesn't have to be there yet. */
	addr.rc_bdaddr = opt.sel.by_addr ? opt.sel.addr : bt_addr_any;
	addr.rc_channel = opt.channel;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
		logmsg("RFCOMM channel %d: %s", opt.channel, strerror(errno));
		close(fd);
		return -1;
	}
	sk = fd;
	listening_channel = opt.channel;
	ev_add(sk, POLLIN, on_accept, NULL);
	logmsg("RFCOMM: listening on channel %d%s", opt.channel, opt.insecure ? " (insecure)" : "");
	return 0;
}

static void listener_close(void)
{
	if (sk < 0)
		return;
	ev_del(sk);
	close(sk);
	sk = -1;
}

/*
 * A kernel without RFCOMM is no reason to stop while there is BLE: go on as with --no-rfcomm. A
 * reload reads the option again, and so tries again.
 */
int rfcomm_start(void)
{
	if (!opt.rfcomm)
		return 0;
	if (listener_open() < 0) {
		if (!unsupported || !opt.ble)
			return -1;
		logmsg("RFCOMM: going on without it, over BLE only");
		opt.rfcomm = 0;
		return 0;
	}
	if (opt.connectable)
		connectable_on();
	if (opt.sdp)
		sdp_try(NULL);
	return 0;
}

void rfcomm_stop(void)
{
	listener_close();
	connectable_off();
	sdp_off();
}

void rfcomm_reload(const struct options *old, say_fn say, void *ud)
{
	if (!opt.rfcomm) {
		if (old->rfcomm) {
			rfcomm_stop();
			say(ud, "rfcomm: off (sessions on it go on)");
		}
		return;
	}
	if (!old->rfcomm) {
		if (rfcomm_start() < 0)
			say(ud, "rfcomm: on, but channel %d: failed", opt.channel);
		else if (!opt.rfcomm)
			say(ud, "rfcomm: off, the kernel doesn't support it");
		else
			say(ud, "rfcomm: on, channel %d", opt.channel);
		return;
	}
	if (opt.channel != old->channel || opt.insecure != old->insecure) {
		listener_close();
		if (listener_open() < 0)
			say(ud, "rfcomm: channel %d: failed, not listening", opt.channel);
		else
			say(ud, "rfcomm: listening on channel %d%s", opt.channel, opt.insecure ? " (insecure)" : "");
	}
	if (!opt.sdp || opt.channel != old->channel)
		sdp_off();
	if (opt.sdp && sdp_fd < 0 && !sdp_handle && !sdp_timer)
		sdp_try(NULL);
	if (opt.sdp != old->sdp || (opt.sdp && opt.channel != old->channel))
		say(ud, "rfcomm: SDP record %s", opt.sdp ? "published again" : "withdrawn");
	if (opt.connectable != old->connectable) {
		if (opt.connectable)
			connectable_on();
		else
			connectable_off();
		say(ud, "rfcomm: %s the adapters' connectable setting", opt.connectable ? "managing" : "not managing");
	}
}

void rfcomm_status(say_fn say, void *ud)
{
	if (!opt.rfcomm) {
		say(ud, "rfcomm off%s", unsupported ? " (the kernel doesn't support it)" : "");
		return;
	}
	say(ud, "rfcomm channel=%d listening=%s sdp=%s connectable=%s", listening_channel, sk >= 0 ? "yes" : "no",
	    !opt.sdp ? "off" : sdp_fd >= 0 || sdp_handle || (backend == BACKEND_SHARE && share_record_is_on()) ? "published" : "waiting", mfd >= 0 ? "managed" : "off");
}
