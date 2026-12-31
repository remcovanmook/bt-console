// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The BLE transports: the L2CAP channel (an LE credit-based channel on --psm, a kernel socket
 * under either backend) and the GATT service, which is the backend's (gattd.c on our own,
 * bluez.c under bluetoothd).
 * Both carry the same console as RFCOMM, through session_start and the peer table.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ev.h"
#include "given.h"
#include "link.h"
#include "own.h"
#include "share.h"
#include "util.h"

static int chan = -1;		/* the L2CAP channel's listener */
static unsigned chan_psm;
static int on;			/* the BLE transports are up */

/*
 * A key in bluetoothd's state directory, <storage>/<adapter>/<device>/info, says the device bonded.
 * An encrypted link alone doesn't: with no pairing agent the kernel accepts "just works" pairing
 * without bonding from any device, which gives an encrypted link with a throwaway key.
 *
 * Where the directory has nothing for the adapter, btconsole can't see it: in a container
 * (Home Assistant's add-ons) bluetoothd's directory stays on the host. bluetoothd says then, by
 * its Device1.Bonded, which is the same stored key. Our own backend makes the adapter's directory
 * when it starts, so it is always the files there.
 */
static struct { char peer[18]; long long until; } blocks[8];

void bond_block(const char *peer, int ms)
{
	size_t i, at = 0;

	for (i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
		if (!strcasecmp(blocks[i].peer, peer)) {
			at = i;
			break;
		}
		if (blocks[i].until < blocks[at].until)
			at = i;		/* else the one that ends first */
	}
	snprintf(blocks[at].peer, sizeof(blocks[at].peer), "%s", peer);
	blocks[at].until = now_ms() + ms;
}

int bond_blocked(const char *peer)
{
	size_t i;

	for (i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++)
		if (blocks[i].until > now_ms() && !strcasecmp(blocks[i].peer, peer))
			return 1;
	return 0;
}

int bonded_key(const bdaddr_t *local, const char *peer, int le)
{
	static const char *const ltks[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey" };
	char la[18], path[PATH_MAX], v[40];
	struct stat st;
	size_t i;

	if (bond_blocked(peer))
		return 0;
	if (backend == BACKEND_SHARE)	/* the keys are btshare's to say */
		return share_bonded(peer, le);
	if (le && given_admit(peer) == 0)
		return 0;
	ba2str(local, la);
	snprintf(path, sizeof(path), "%s/%s", opt.storage, la);
	if (stat(path, &st) < 0)
		return bluez_bonded(la, peer) == 1;
	snprintf(path, sizeof(path), "%s/%s/%s/info", opt.storage, la, peer);
	if (!le)
		return keyfile_get(path, "LinkKey", "Key", v, sizeof(v)) == 0;
	for (i = 0; i < sizeof(ltks) / sizeof(ltks[0]); i++)
		if (keyfile_get(path, ltks[i], "Key", v, sizeof(v)) == 0)
			return 1;
	return 0;
}

static void on_chan(int fd, short revents, void *ud)
{
	struct sockaddr_l2 peer, local;
	socklen_t len = sizeof(peer), llen = sizeof(local);
	char who[18], link[128];
	int s = accept4(fd, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC);

	if (s < 0)
		return;
	ba2str(&peer.l2_bdaddr, who);
	if (getsockname(s, (struct sockaddr *)&local, &llen) < 0)
		local.l2_bdaddr = own_addr;
	if (!opt.insecure && !bonded_key(&local.l2_bdaddr, who, 1)) {
		logmsg("%s: refused on the L2CAP channel: not paired with this adapter (no stored key)", who);
		close(s);
		return;
	}
	link_describe(link, sizeof(link), backend == BACKEND_SHARE ? share_storage(who) : opt.storage,
		      backend != BACKEND_BLUETOOTHD ? (int)own_index : -1, &local.l2_bdaddr,
		      &peer.l2_bdaddr, 1, s);
	if (session_start(s, who, &local.l2_bdaddr, link, T_CHANNEL) > 0)
		logmsg("%s: connected on the L2CAP channel", who);
	close(s);
}

static int chan_open(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(opt.psm), .l2_bdaddr = own_addr,
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd;

	/* under bluetoothd: the adapter --adapter names, or every one */
	if (backend == BACKEND_BLUETOOTHD) {
		memset(&a.l2_bdaddr, 0, sizeof(a.l2_bdaddr));
		if (opt.sel.name && opt.sel.by_addr)
			a.l2_bdaddr = opt.sel.addr;
		else if (opt.sel.name)
			index_address(opt.sel.index, &a.l2_bdaddr);
	}
	fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 || listen(fd, 4) < 0) {
		logmsg("L2CAP channel on PSM 0x%02x: %s: the GATT service only", opt.psm, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	chan = fd;
	chan_psm = opt.psm;
	ev_add(chan, POLLIN, on_chan, NULL);
	logmsg("BLE: the L2CAP channel on PSM 0x%02x", opt.psm);
	return 0;
}

static void chan_close(void)
{
	if (chan < 0)
		return;
	ev_del(chan);
	close(chan);
	chan = -1;
	chan_psm = 0;
}

int ble_start(void)
{
	if (!opt.ble)
		return 0;
	if (opt.psm)
		chan_open();
	/* no PSM in the service without a channel */
	if (backend == BACKEND_OWN) {
		gatt_service_on(chan >= 0 ? chan_psm : 0);
		own_advertise();
	} else if (backend == BACKEND_SHARE) {
		share_service_on(chan >= 0 ? chan_psm : 0);
		share_advertise();
	} else {
		bluez_ble(1, chan >= 0 ? chan_psm : 0);
	}
	on = 1;
	return 0;
}

void ble_stop(const char *why)
{
	if (!on)
		return;
	if (backend == BACKEND_OWN) {
		gatt_service_off(why);
		chan_close();
		own_advertise();	/* nothing to advertise: it stops */
	} else if (backend == BACKEND_SHARE) {
		share_service_off(why);
		chan_close();
		share_advertise();
	} else {
		bluez_ble(0, 0);
		chan_close();
	}
	on = 0;
}

void ble_reload(const struct options *old, say_fn say, void *ud)
{
	int was = on;

	if (opt.ble == old->ble && opt.psm == old->psm && opt.insecure == old->insecure &&
	    !strcmp(opt.name ? opt.name : "", old->name ? old->name : ""))
		return;
	if (!opt.ble) {
		ble_stop("turned off");
		say(ud, "BLE: off");
		return;
	}
	/* insecure: the channel's security level and the service's encrypt flags are set as it opens */
	if (opt.psm != old->psm || opt.insecure != old->insecure || !was) {
		ble_stop("reopening");
		ble_start();
		say(ud, "BLE: %s, L2CAP channel %s", was ? "reopened" : "on",
		    chan >= 0 ? "on" : "off");
	} else if (backend != BACKEND_BLUETOOTHD) {
		if (backend == BACKEND_OWN)
			own_advertise();
		else
			share_advertise();
		say(ud, "BLE: advertising as %s", opt.name ? opt.name : own_name);
	} else {
		bluez_readvertise();
		say(ud, "BLE: advertising as %s", opt.name ? opt.name : "the adapter's name");
	}
}

void ble_status(say_fn say, void *ud)
{
	int service;

	if (!opt.ble) {
		say(ud, "ble off");
		return;
	}
	service = backend == BACKEND_OWN ? gatt_service_is_on() : backend == BACKEND_SHARE ? share_service_is_on() : bluez_service_on();
	if (chan >= 0)
		say(ud, "ble channel psm=0x%02x listening=yes service=%s", chan_psm, service ? "on" : "off");
	else
		say(ud, "ble channel off service=%s", service ? "on" : "off");
}
