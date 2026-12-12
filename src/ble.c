// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The BLE transports: the L2CAP channel (an LE credit-based channel on --psm, a kernel socket
 * under either backend) and the GATT service, which is the backend's (gattd.c on the own backend).
 * Both carry the same console as RFCOMM, through session_start and the peer table.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ev.h"
#include "link.h"
#include "own.h"
#include "util.h"

static int chan = -1;		/* the L2CAP channel's listener */
static unsigned chan_psm;
static int on;			/* the BLE transports are up */

/* Did a pairing over LE leave keys for this device? An encrypted link alone doesn't say so. */
static int le_bonded(const bdaddr_t *local, const char *peer)
{
	static const char *const groups[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey" };
	char la[18], path[PATH_MAX], v[40];
	size_t i;

	ba2str(local, la);
	snprintf(path, sizeof(path), "%s/%s/%s/info", opt.storage, la, peer);
	for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
		if (keyfile_get(path, groups[i], "Key", v, sizeof(v)) == 0)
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
	if (!le_bonded(&local.l2_bdaddr, who)) {
		logmsg("%s: refused on the L2CAP channel: not paired with this adapter (no stored key)", who);
		close(s);
		return;
	}
	link_describe(link, sizeof(link), opt.storage, own_index, &local.l2_bdaddr, &peer.l2_bdaddr, -1, s);
	if (session_start(s, who, link, T_CHANNEL) > 0)
		logmsg("%s: connected on the L2CAP channel", who);
	close(s);
}

static int chan_open(void)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(opt.psm), .l2_bdaddr = own_addr,
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
	int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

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
	if (backend != BACKEND_OWN) {
		logmsg("BLE: under bluetoothd, bleconsole serve offers it for now");
		return 0;
	}
	if (opt.psm)
		chan_open();
	gatt_service_on(chan >= 0 ? chan_psm : 0);	/* no PSM in the service without a channel */
	own_advertise();
	on = 1;
	return 0;
}

void ble_stop(const char *why)
{
	if (!on)
		return;
	gatt_service_off(why);
	chan_close();
	own_advertise();	/* nothing to advertise: it stops */
	on = 0;
}

void ble_reload(const struct options *old, say_fn say, void *ud)
{
	int was = on;

	if (backend != BACKEND_OWN)
		return;
	if (opt.ble == old->ble && opt.psm == old->psm && !strcmp(opt.name ? opt.name : "", old->name ? old->name : ""))
		return;
	if (!opt.ble) {
		ble_stop("turned off");
		say(ud, "BLE: off");
		return;
	}
	if (opt.psm != old->psm || !was) {
		ble_stop("reopening");
		ble_start();
		say(ud, "BLE: %s, L2CAP channel %s", was ? "reopened" : "on",
		    chan >= 0 ? "on" : "off");
	} else {
		own_advertise();
		say(ud, "BLE: advertising as %s", opt.name ? opt.name : own_name);
	}
}

void ble_status(say_fn say, void *ud)
{
	if (!opt.ble) {
		say(ud, "ble off");
		return;
	}
	if (backend != BACKEND_OWN) {
		say(ud, "ble bluetoothd (bleconsole serve)");
		return;
	}
	if (chan >= 0)
		say(ud, "ble channel psm=0x%02x listening=yes service=%s", chan_psm, gatt_service_is_on() ? "on" : "off");
	else
		say(ud, "ble channel off service=%s", gatt_service_is_on() ? "on" : "off");
}
