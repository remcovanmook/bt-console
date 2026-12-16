// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The bluetoothd backend (docs/DESIGN.md, "The two backends"): what is bluetoothd's goes through
 * it, on the system bus.
 *
 *  - The console's GATT service and its advertisement (GattManager1, LEAdvertisingManager1), at
 *    fixed object paths and in a fixed order (RX, TX, the PSM), so that bluetoothd gives them the
 *    handles a Mac remembers (and the own backend's table matches, gattd.c). A central that subscribes gets a session,
 *    bridged here between AcquireNotify's socket and WriteValue.
 *  - The pairing window: an Agent1 and the adapters' Pairable and Discoverable; and removing a
 *    device (RemoveDevice).
 *
 * Links, connectable and the SDP record stay on the kernel's sockets (links.c, rfcomm.c).
 *
 * bluetoothd has one notification stream per characteristic, not per device: every central that
 * subscribed gets what the session prints. So there is one session on the service at a time (the
 * peer table's rule), and while it runs the advertisement is withdrawn and every other central is
 * disconnected. Input is taken per write, with the writing device checked.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "daemon.h"
#include "enrol.h"
#include "ev.h"
#include "link.h"
#include "links.h"
#include "peers.h"
#include "util.h"

#include "sdbus.h"

#define APP_PATH	"/org/btconsole/ble"
#define SVC_PATH	APP_PATH "/service0"
#define RX_PATH		SVC_PATH "/rx"
#define TX_PATH		SVC_PATH "/tx"
#define PSM_PATH	SVC_PATH "/psm"
#define ADV_PATH	"/org/btconsole/bleadv"
#define AGENT_PATH	"/org/btconsole/agent"

#define NUS_SERVICE	"6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX		"6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_TX		"6e400003-b5a3-f393-e0a9-e50e24dcca9e"
#define PSM_UUID	"abdd3056-28fa-441d-a470-55a75a52553a"

#define MAX_ADAPTERS	8
#define GAP_MS		8	/* between notifications: about what a link carries */
#define LINGER_MS	400	/* after the session's last output, before its link is dropped */

#ifndef STATE_DIR
#define STATE_DIR	"/var/lib/btconsole"
#endif
#define HANDLE_FILE	STATE_DIR "/ble-handle"

static sd_bus *bus;
static char *owner;		/* bluetoothd's unique bus name: only it may call our objects */

static struct badapter {
	char path[64];
	char address[18];
	int index;
	int app, adv;		/* registered with bluetoothd: 0 no, 1 asked, 2 yes */
	int again;		/* the advertisement: registered again once bluetoothd has let it go */
} ad[MAX_ADAPTERS];
static int n_ad;

static int offered;		/* the service is on (ble_start) */
static unsigned psm;		/* in the service: the L2CAP channel's PSM, 0: none */
static uint16_t handle;		/* the service's first handle: 0, bluetoothd chooses */
static sd_bus_slot *psm_slot, *adv_slot;

/* The session on the service. */
static struct {
	pid_t pid;
	char dev[128], peer[18];
	int index;
	int sess, notify;	/* our end of the session's stream; our end of AcquireNotify's socket */
	size_t chunk;
	long long next;		/* not before: the gap */
	unsigned timer;
	int ending;		/* its output is done: lingering */
	int le;			/* the link it was subscribed over: LE, or classic (bluetoothd serves GATT there too) */
} ss = { .sess = -1, .notify = -1 };

/* The pairing window. */
static long long pair_until;
static long long pair_closed;	/* when pairing mode last closed: a pairing begun in it may end after */
static int pair_ble;	/* pairing mode discoverable over BLE only: the advertisement says so, the adapter doesn't */
static unsigned pair_timer;
static int agent;		/* registered */

static int busy(void)
{
	return ss.sess >= 0 || ss.notify >= 0;
}

/* ---- bluetoothd ---- */

static void get_owner(void)
{
	sd_bus_message *reply = NULL;
	const char *o;

	free(owner);
	owner = NULL;
	if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			       "GetNameOwner", NULL, &reply, "s", "org.bluez") >= 0 &&
	    sd_bus_message_read(reply, "s", &o) >= 0)
		owner = strdup(o);
	sd_bus_message_unref(reply);
}

static int from_bluez(sd_bus_message *m)
{
	const char *sender = sd_bus_message_get_sender(m);

	if (sender && owner && !strcmp(sender, owner))
		return 1;
	get_owner();
	return sender && owner && !strcmp(sender, owner);
}

static struct badapter *adapter_of(const char *path)
{
	int i;

	for (i = 0; i < n_ad; i++) {
		size_t len = strlen(ad[i].path);

		if (!strncmp(path, ad[i].path, len) && (!path[len] || path[len] == '/'))
			return &ad[i];
	}
	return NULL;
}

/* A device's address from its object path (".../dev_AA_BB_CC_DD_EE_FF"), or 0. */
static int path_address(const char *path, char out[18])
{
	const char *d = strstr(path, "/dev_");
	int i;

	if (!d || strlen(d + 5) < 17)
		return 0;
	for (i = 0; i < 17; i++)
		out[i] = d[5 + i] == '_' ? ':' : d[5 + i];
	out[17] = 0;
	return 1;
}

static int call(const char *path, const char *iface, const char *method, const char *types, ...)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL, *reply = NULL;
	va_list ap;
	int r;

	r = sd_bus_message_new_method_call(bus, &m, "org.bluez", path, iface, method);
	if (r >= 0 && types) {
		va_start(ap, types);
		r = sd_bus_message_appendv(m, types, ap);
		va_end(ap);
	}
	if (r >= 0)
		r = sd_bus_call(bus, m, 0, &e, &reply);
	if (r < 0 && !sd_bus_error_has_name(&e, "org.bluez.Error.DoesNotExist"))
		logmsg("%s.%s: %s", strrchr(iface, '.') + 1, method, e.message ? e.message : strerror(-r));
	sd_bus_error_free(&e);
	sd_bus_message_unref(m);
	sd_bus_message_unref(reply);
	return r;
}

static int set_prop(const char *path, const char *name, const char *type, ...)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL, *reply = NULL;
	va_list ap;
	int r;

	r = sd_bus_message_new_method_call(bus, &m, "org.bluez", path, "org.freedesktop.DBus.Properties", "Set");
	if (r >= 0)
		r = sd_bus_message_append(m, "ss", "org.bluez.Adapter1", name);
	if (r >= 0)
		r = sd_bus_message_open_container(m, 'v', type);
	if (r >= 0) {
		va_start(ap, type);
		r = sd_bus_message_appendv(m, type, ap);
		va_end(ap);
	}
	if (r >= 0)
		r = sd_bus_message_close_container(m);
	if (r >= 0)
		r = sd_bus_call(bus, m, 0, &e, &reply);
	if (r < 0)
		logmsg("%s %s: %s", path, name, e.message ? e.message : strerror(-r));
	sd_bus_error_free(&e);
	sd_bus_message_unref(m);
	sd_bus_message_unref(reply);
	return r;
}

/* ---- the service's handle, which outlives the daemon (gattd.c reads the same file) ---- */

static void load_handle(void)
{
	FILE *f = fopen(HANDLE_FILE, "re");
	unsigned h = 0;

	if (!f)
		return;
	if (fscanf(f, "%u", &h) != 1 || h > 0xffff)
		h = 0;
	fclose(f);
	handle = h;
}

static void save_handle(uint16_t h)
{
	FILE *f;

	mkdir(STATE_DIR, 0700);
	f = fopen(HANDLE_FILE, "we");
	if (!f)
		return;
	fprintf(f, "%u\n", h);
	fclose(f);
}

/* ---- registering with bluetoothd ---- */

static void register_app(struct badapter *a);

/* The replies come after bluetoothd has read our objects: these calls can't block. */
static int on_registered(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	int *state = ud;	/* an adapter's app or adv */
	const sd_bus_error *e = sd_bus_message_get_error(m);
	struct badapter *a = NULL;
	int i;

	for (i = 0; i < n_ad; i++)
		if (state == &ad[i].app)
			a = &ad[i];
	if (*state != 1)
		return 0;	/* taken back meanwhile */
	if (e && a && handle) {
		/* our handles are taken on this adapter: let bluetoothd choose */
		logmsg("hci%d: handle 0x%04x is taken: bluetoothd chooses", a->index, handle);
		handle = 0;
		register_app(a);
	} else if (e) {
		*state = 0;
		logmsg("bluetoothd refused the %s: %s", a ? "service" : "advertisement", e->message ? e->message : e->name);
		if (a && e->message && (strstr(e->message, "flag") || strstr(e->message, "No object")))
			logmsg("  (the service needs BlueZ 5.62 or later, for its encrypt-notify flag)");
	} else {
		*state = 2;
	}
	return 0;
}

static void register_app(struct badapter *a)
{
	a->app = 1;
	if (sd_bus_call_method_async(bus, NULL, "org.bluez", a->path, "org.bluez.GattManager1", "RegisterApplication",
				     on_registered, &a->app, "oa{sv}", APP_PATH, 0) < 0)
		a->app = 0;
}

static void unregister_app(struct badapter *a)
{
	if (!a->app)
		return;
	a->app = 0;
	sd_bus_call_method_async(bus, NULL, "org.bluez", a->path, "org.bluez.GattManager1", "UnregisterApplication",
				 NULL, NULL, "o", APP_PATH);
}

static void advertise(struct badapter *a, int on)
{
	if (on && !a->adv) {
		a->adv = 1;
		if (sd_bus_call_method_async(bus, NULL, "org.bluez", a->path, "org.bluez.LEAdvertisingManager1",
					     "RegisterAdvertisement", on_registered, &a->adv, "oa{sv}", ADV_PATH, 0) < 0)
			a->adv = 0;
	} else if (!on && a->adv) {
		a->adv = 0;
		sd_bus_call_method_async(bus, NULL, "org.bluez", a->path, "org.bluez.LEAdvertisingManager1",
					 "UnregisterAdvertisement", NULL, NULL, "o", ADV_PATH);
	}
}

static void advertise_all(int on)
{
	int i;

	for (i = 0; i < n_ad; i++)
		advertise(&ad[i], on);
}

/*
 * bluetoothd keeps a bonded device's subscription (its CCC value) when the device disconnects.
 * When that device comes back and subscribes, bluetoothd sees no change and doesn't call
 * AcquireNotify: no session. Taking the service away makes bluetoothd forget the subscriptions
 * to it, so after every session it is registered anew, asking for the handles it had.
 */
static void register_again(void)
{
	int i;

	for (i = 0; i < n_ad; i++)
		if (ad[i].app == 2) {
			unregister_app(&ad[i]);
			register_app(&ad[i]);
		}
}

/* ---- other centrals: none during a session on the service ---- */

static void drop_central(int index, const char *addr, int central, void *ud)
{
	if (central == 1 || !strcasecmp(addr, ss.peer))
		return;	/* the box's own connections (a sensor, a keyboard) aren't ours to drop */
	logmsg("%s: disconnected: %s has the console's service", addr, ss.peer);
	links_disconnect(index, addr, BEARER_LE);
}

void bluez_link_up(int index, const char *addr, enum bearer b, int central)
{
	if (bus && busy() && !ss.ending && b == BEARER_LE)
		drop_central(index, addr, central, NULL);
}

/* ---- the session on the service ---- */

static void finish(int drop_link);

/*
 * bluetoothd's policy for a device's bearer is the last one used: after an LE connection from a
 * paired device it puts the device on the kernel's auto-connect list, and the box then connects
 * to it over LE whenever it advertises, every few seconds for a Mac, until it next connects over
 * classic. A computer that paired for the console wants none of that: its LE link held by the
 * box keeps its radio busy, and a client can't open its own. So when the LE link of a paired
 * device that isn't trusted goes down, it comes off the list. A trusted one (a keyboard someone
 * trusted on the box) stays: pairing mode never marks a device trusted.
 */
static void no_autoconnect(const char *addr)
{
	char path[96], a[18];
	int i, j, paired, trusted;

	for (j = 0; j < 17 && addr[j]; j++)
		a[j] = addr[j] == ':' ? '_' : toupper((unsigned char)addr[j]);
	a[j] = 0;
	for (i = 0; i < n_ad; i++) {
		paired = trusted = 0;
		snprintf(path, sizeof(path), "%.63s/dev_%.17s", ad[i].path, a);
		if (sd_bus_get_property_trivial(bus, "org.bluez", path, "org.bluez.Device1", "Paired", NULL, 'b',
						&paired) < 0 || !paired)
			continue;
		sd_bus_get_property_trivial(bus, "org.bluez", path, "org.bluez.Device1", "Trusted", NULL, 'b', &trusted);
		if (!trusted)
			links_no_autoconnect(addr);
		return;
	}
}

/* bluetoothd's Device1.Bonded for PEER on the adapter at LOCAL (bonded_key(), ble.c, for a
 * btconsole that can't see bluetoothd's state directory): 1 or 0, -1 if bluetoothd can't say. */
int bluez_bonded(const char *local, const char *peer)
{
	static int told;
	sd_bus_error e = SD_BUS_ERROR_NULL;
	char path[96], a[18];
	int i, j, b = 0;

	if (!bus)
		return -1;
	for (j = 0; j < 17 && peer[j]; j++)
		a[j] = peer[j] == ':' ? '_' : toupper((unsigned char)peer[j]);
	a[j] = 0;
	for (i = 0; i < n_ad; i++) {
		if (strcasecmp(ad[i].address, local))
			continue;
		snprintf(path, sizeof(path), "%.63s/dev_%.17s", ad[i].path, a);
		if (sd_bus_get_property_trivial(bus, "org.bluez", path, "org.bluez.Device1", "Bonded", &e, 'b', &b) >= 0)
			return !!b;
		/* not a device bluetoothd knows: not bonded. No Bonded at all: an older bluetoothd */
		if (sd_bus_error_has_name(&e, SD_BUS_ERROR_INVALID_ARGS) && !told++)
			logmsg("bluetoothd doesn't say which devices are bonded (Device1.Bonded, in newer BlueZ), "
			       "and %s/%s isn't there: no device can be checked", opt.storage, local);
		sd_bus_error_free(&e);
		return 0;
	}
	return -1;
}

/*
 * The session's device went away. bluetoothd keeps a bonded device's subscription when it
 * disconnects, so it doesn't hang up the notification socket: the link going down is the end.
 */
void bluez_link_down(const char *addr, enum bearer b)
{
	if (bus && busy() && b == (ss.le ? BEARER_LE : BEARER_CLASSIC) && !strcasecmp(addr, ss.peer)) {
		logmsg("%s: gone: ending its session on the service", ss.peer);
		finish(0);
	}
	if (bus && b == BEARER_LE)
		no_autoconnect(addr);
}

static void finish(int drop_link)
{
	if (ss.timer)
		ev_cancel(ss.timer);
	ss.timer = 0;
	if (ss.notify >= 0) {
		ev_del(ss.notify);
		close(ss.notify);
		ss.notify = -1;
	}
	if (ss.sess >= 0) {
		ev_del(ss.sess);
		close(ss.sess);
		ss.sess = -1;
		if (ss.pid > 0)
			kill(ss.pid, SIGTERM);	/* closing our end ends it too, but only once it reads */
	}
	if (drop_link)
		links_disconnect(ss.index, ss.peer, BEARER_LE);	/* as closing an RFCOMM channel would */
	ss.pid = 0;
	ss.ending = 0;
	ss.dev[0] = 0;
	if (offered) {
		register_again();
		advertise_all(1);
	}
}

static void lingered(void *ud)
{
	ss.timer = 0;
	finish(1);
}

static void resume(void *ud)
{
	ss.timer = 0;
	if (ss.sess >= 0)
		ev_set_events(ss.sess, POLLIN);
}

/* What the session prints: a notification per read, spaced GAP_MS apart. */
static void on_sess(int fd, short revents, void *ud)
{
	char buf[512];
	long long now = now_ms();
	ssize_t n;

	if (ss.timer)
		return;	/* paused: a hangup comes even with no events asked for */
	if (ss.next > now) {
		ev_set_events(fd, 0);
		ss.timer = ev_after(ss.next - now, resume, NULL);
		return;
	}
	n = read(fd, buf, ss.chunk);
	if (n <= 0) {
		/* the session is over: what it printed last is on its way */
		logmsg("%s: session over on the service", ss.peer);
		ev_del(fd);
		close(fd);
		ss.sess = -1;
		ss.ending = 1;
		ss.timer = ev_after(LINGER_MS, lingered, NULL);
		return;
	}
	if (send(ss.notify, buf, n, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != EAGAIN) {
		logmsg("%s: notifications: %s", ss.peer, strerror(errno));
		finish(0);
		return;
	}
	ss.next = now + GAP_MS;
}

/* bluetoothd closed its end: the central unsubscribed or went away. */
static void on_notify(int fd, short revents, void *ud)
{
	logmsg("%s: %s", ss.peer, ss.ending ? "gone" : "unsubscribed: ending its session");
	finish(0);
}

/* "a{sv}": the device and MTU bluetoothd passes with a call. */
static void read_options(sd_bus_message *m, const char **dev, uint16_t *mtu, const char **bearer)
{
	const char *key;

	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		if (!strcmp(key, "device"))
			sd_bus_message_read(m, "v", "o", dev);
		else if (!strcmp(key, "mtu"))
			sd_bus_message_read(m, "v", "q", mtu);
		else if (!strcmp(key, "link") && bearer)
			sd_bus_message_read(m, "v", "s", bearer);	/* "LE" or "BR/EDR" */
		else
			sd_bus_message_skip(m, "v");
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

/* A central turned notifications on: bluetoothd asks for a socket to read them from. A session. */
static int tx_acquire_notify(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *dev = NULL, *bearer = NULL;
	struct badapter *a;
	char *address = NULL, peer[18], why[128], link[128];
	uint16_t mtu = 23;
	int out[2], sp[2], r, st, le;
	bdaddr_t la, pa;
	pid_t pid;

	if (!from_bluez(m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	read_options(m, &dev, &mtu, &bearer);
	a = dev ? adapter_of(dev) : NULL;
	if (!a || sd_bus_get_property_string(bus, "org.bluez", dev, "org.bluez.Device1", "Address", NULL, &address) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no device");
	snprintf(peer, sizeof(peer), "%s", address);
	free(address);
	/*
	 * bluetoothd serves GATT over classic too (a Mac with a classic link up runs it there), and
	 * says which link subscribed. The bond that counts is the one for that link: a classic link
	 * is encrypted for any device that asks, with a key nobody stored, so the LE key of the
	 * device whose address it uses says nothing about it.
	 */
	le = !bearer || !strcmp(bearer, "LE");

	if (str2ba(a->address, &la) < 0 || str2ba(peer, &pa) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no address");
	/* the bond first: a device that only uses another's address doesn't get to end that one's session */
	if (!opt.insecure && !bonded_key(&la, peer, le)) {
		logmsg("%s: refused on the service: not paired with this adapter (no stored %s key)", peer, le ? "LE" : "link");
		links_disconnect(a->index, peer, le ? BEARER_LE : BEARER_CLASSIC);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotAuthorized", "not paired");
	}
	if (busy() && !strcmp(dev, ss.dev)) {
		/* the same central again (it resubscribed): its old session goes */
		pid = ss.pid;
		finish(0);	/* hangs it up (SIGTERM), so the wait is short */
		if (pid > 0 && waitpid(pid, &st, 0) == pid && peers_session_ended(pid))
			logmsg("%s: session ended: subscribed again", peer);
	}
	if (busy() || peers_may_start(peer, T_SERVICE, why, sizeof(why)) < 0) {
		if (busy())
			snprintf(why, sizeof(why), "%s has the console's service", ss.peer);
		logmsg("%s: refused on the service: %s", peer, why);
		/* subscribed, it would see the other session's output: out, unless it has a session of its own */
		if (!peers_sessions_of(peer))
			links_disconnect(a->index, peer, le ? BEARER_LE : BEARER_CLASSIC);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "%s", why);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, out) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no sockets");
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0) {
		close(out[0]);
		close(out[1]);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no sockets");
	}
	link_describe(link, sizeof(link), opt.storage, a->index, &la, &pa, le, -1);
	pid = session_start(sp[0], peer, &la, link, T_SERVICE);
	close(sp[0]);
	if (pid < 0) {
		close(sp[1]);
		close(out[0]);
		close(out[1]);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "refused");
	}
	ss.pid = pid;
	snprintf(ss.dev, sizeof(ss.dev), "%s", dev);
	snprintf(ss.peer, sizeof(ss.peer), "%s", peer);
	ss.index = a->index;
	ss.le = le;
	ss.sess = sp[1];
	fcntl(ss.sess, F_SETFL, O_NONBLOCK);	/* ours only: the session waits while output is paced */
	ss.notify = out[0];
	ss.chunk = mtu > 3 ? mtu - 3 : 20;
	if (ss.chunk > 509)
		ss.chunk = 509;	/* bluetoothd reads 512 bytes at most */
	ss.next = 0;
	ss.ending = 0;
	ev_add(ss.sess, POLLIN, on_sess, NULL);
	ev_add(ss.notify, 0, on_notify, NULL);	/* only its hangup */
	advertise_all(0);
	peers_each_link(BEARER_LE, drop_central, NULL);
	logmsg("%s: session started on the service (packets of %zu)", peer, ss.chunk);
	r = sd_bus_reply_method_return(m, "hq", out[1], mtu);
	close(out[1]);	/* bluetoothd has its own copy now */
	return r;
}

/* What the central typed. Only the session's own device may. */
static int rx_write_value(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *dev = NULL, *bearer = NULL;
	const void *data;
	uint16_t mtu = 0;
	size_t len;

	if (!from_bluez(m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	if (sd_bus_message_read_array(m, 'y', &data, &len) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.InvalidValueLength", "no value");
	read_options(m, &dev, &mtu, &bearer);
	if (ss.sess < 0 || !dev || strcmp(dev, ss.dev))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "no session");
	/* from the link the session is on: the device object is the same for a classic link that only
	 * uses its address, and what that writes isn't the session's input */
	if (bearer && (!strcmp(bearer, "LE")) != ss.le)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not the session's link");
	if (len && send(ss.sess, data, len, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "the session isn't reading");
	return sd_bus_reply_method_return(m, "");
}

/* The PSM, for a client that would rather have a channel than the service: 2 bytes, low first. */
static int psm_read_value(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	uint8_t v[2] = { psm & 0xff, psm >> 8 };
	sd_bus_message *reply = NULL;
	int r;

	if (!from_bluez(m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	r = sd_bus_message_new_method_return(m, &reply);
	if (r >= 0)
		r = sd_bus_message_append_array(reply, 'y', v, sizeof(v));
	if (r >= 0)
		r = sd_bus_send(NULL, reply, NULL);
	sd_bus_message_unref(reply);
	return r;
}

static int method_ok(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	return sd_bus_reply_method_return(m, "");
}

/* ---- our objects ---- */

static int get_uuid(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		    void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "s", !strcmp(path, SVC_PATH) ? NUS_SERVICE : !strcmp(path, RX_PATH) ? NUS_RX :
					       !strcmp(path, PSM_PATH) ? PSM_UUID : NUS_TX);
}

static int get_true(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		    void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "b", 1);
}

static int get_false(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		     void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "b", 0);
}

static int get_service(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		       void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "o", SVC_PATH);
}

/* The encrypt- flags make bluetoothd refuse a write or a subscription on a link that isn't encrypted. */
static int get_flags(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		     void *ud, sd_bus_error *err)
{
	if (!strcmp(path, PSM_PATH))
		return opt.insecure ? sd_bus_message_append(reply, "as", 1, "read") :
				      sd_bus_message_append(reply, "as", 2, "read", "encrypt-read");
	if (!strcmp(path, RX_PATH))
		return opt.insecure ? sd_bus_message_append(reply, "as", 2, "write", "write-without-response") :
				      sd_bus_message_append(reply, "as", 3, "write", "write-without-response", "encrypt-write");
	return opt.insecure ? sd_bus_message_append(reply, "as", 1, "notify") :
			      sd_bus_message_append(reply, "as", 2, "notify", "encrypt-notify");
}

/* 0: bluetoothd chooses, and then sets this to what it chose. */
static int get_handle(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		      void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "q", handle);
}

static int set_handle(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *value,
		      void *ud, sd_bus_error *err)
{
	uint16_t h;
	int r;

	if (!from_bluez(value))
		return -EPERM;
	r = sd_bus_message_read(value, "q", &h);
	if (r < 0)
		return r;
	if (h != handle)
		save_handle(h);
	handle = h;
	return 0;
}

static const sd_bus_vtable service_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UUID", "s", get_uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Primary", "b", get_true, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_WRITABLE_PROPERTY("Handle", "q", get_handle, set_handle, 0, 0),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable rx_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UUID", "s", get_uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Service", "o", get_service, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Flags", "as", get_flags, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("WriteValue", "aya{sv}", "", rx_write_value, 0),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable tx_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UUID", "s", get_uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Service", "o", get_service, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Flags", "as", get_flags, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	/* its presence makes bluetoothd call AcquireNotify, which tells us the device and the MTU */
	SD_BUS_PROPERTY("NotifyAcquired", "b", get_false, 0, 0),
	SD_BUS_METHOD("AcquireNotify", "a{sv}", "hq", tx_acquire_notify, 0),
	SD_BUS_METHOD("StartNotify", "", "", method_ok, 0),
	SD_BUS_METHOD("StopNotify", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable psm_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UUID", "s", get_uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Service", "o", get_service, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Flags", "as", get_flags, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("ReadValue", "a{sv}", "ay", psm_read_value, 0),
	SD_BUS_VTABLE_END
};

static int get_adv_type(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "s", "peripheral");
}

static int get_adv_uuids(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			 void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "as", 1, NUS_SERVICE);
}

/* The adapter's own name, which the kernel puts in the scan response; or --name instead. */
static int get_adv_includes(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			    void *ud, sd_bus_error *err)
{
	return ud ? sd_bus_message_append(reply, "as", 0) : sd_bus_message_append(reply, "as", 1, "local-name");
}

/*
 * Discoverable while pairing mode is open over BLE only: the adapter's own Discoverable would
 * make classic discoverable too, and a computer that finds the box over classic pairs over
 * classic (Windows does, and then has no key for BLE). bluetoothd reads it when the
 * advertisement is registered.
 */
static int get_adv_discoverable(sd_bus *b, const char *path, const char *iface, const char *prop,
				sd_bus_message *reply, void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "b", pair_ble);
}

/*
 * Every 100 to 150 ms, not bluetoothd's 1.28 s: a client's LE connection waits for an
 * advertisement, and the console is for a person waiting at a prompt.
 */
static int get_adv_min(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		       void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "u", ADV_MIN_MS);
}

static int get_adv_max(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		       void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "u", ADV_MAX_MS);
}

static int get_adv_name(sd_bus *b, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "s", (const char *)ud);
}

/*
 * The name to advertise: --name, else the first adapter's alias (what bluetoothd calls it), as
 * a LocalName of our own. With Includes local-name instead, the kernel shortens a name over 10
 * bytes to its first 10 ("rock-5b-plus" is found as "rock-5b-pl"); bluetoothd puts a LocalName
 * in the scan response itself, as much as fits (29 bytes). NULL: none known (Includes, then).
 */
static const char *adv_name(void)
{
	static char alias[249];
	char *a = NULL;

	if (opt.name)
		return opt.name;
	if (!n_ad || sd_bus_get_property_string(bus, "org.bluez", ad[0].path, "org.bluez.Adapter1", "Alias", NULL, &a) < 0 ||
	    !a[0]) {
		free(a);
		return NULL;
	}
	snprintf(alias, sizeof(alias), "%s", a);
	free(a);
	return alias;
}

static const sd_bus_vtable adv_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Type", "s", get_adv_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ServiceUUIDs", "as", get_adv_uuids, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Includes", "as", get_adv_includes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Discoverable", "b", get_adv_discoverable, 0, 0),
	SD_BUS_PROPERTY("MinInterval", "u", get_adv_min, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("MaxInterval", "u", get_adv_max, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("Release", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

/* bluetoothd takes the adapter's name or one of its own, not both. */
static const sd_bus_vtable adv_named_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Type", "s", get_adv_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ServiceUUIDs", "as", get_adv_uuids, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Includes", "as", get_adv_includes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("LocalName", "s", get_adv_name, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Discoverable", "b", get_adv_discoverable, 0, 0),
	SD_BUS_PROPERTY("MinInterval", "u", get_adv_min, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("MaxInterval", "u", get_adv_max, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("Release", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

/* ---- the agent ---- */

static int agent_accept(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *dev = "?";
	int paired = 0;

	sd_bus_message_read(m, "o", &dev);
	if (!from_bluez(m) || !pair_until) {
		logmsg("%s for %s refused: pairing mode is closed", sd_bus_message_get_member(m), dev);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "pairing mode is closed");
	}
	/*
	 * bluetoothd asks only about the bearer the pairing is on; a device with keys on the other one
	 * is refused here, as on our own backend: the keys are kept by address.
	 */
	sd_bus_get_property_trivial(bus, "org.bluez", dev, "org.bluez.Device1", "Paired", NULL, 'b', &paired);
	if (paired) {
		logmsg("%s for %s refused: paired here already; \"btconsole devices remove\" it first",
		       sd_bus_message_get_member(m), dev);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "paired already");
	}
	logmsg("%s for %s: accepted", sd_bus_message_get_member(m), dev);
	return sd_bus_reply_method_return(m, "");
}

static int agent_reject(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *dev = "?";

	sd_bus_message_read(m, "o", &dev);
	logmsg("%s for %s refused", sd_bus_message_get_member(m), dev);
	return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "not supported");
}

static const sd_bus_vtable agent_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Release", "", "", method_ok, 0),
	/* legacy PIN and passkey entry need input we don't have */
	SD_BUS_METHOD("RequestPinCode", "o", "s", agent_reject, 0),
	SD_BUS_METHOD("RequestPasskey", "o", "u", agent_reject, 0),
	SD_BUS_METHOD("DisplayPinCode", "os", "", method_ok, 0),
	SD_BUS_METHOD("DisplayPasskey", "ouq", "", method_ok, 0),
	/* "just works" pairing: the only kind a box without display or keyboard can do */
	SD_BUS_METHOD("RequestConfirmation", "ou", "", agent_accept, 0),
	SD_BUS_METHOD("RequestAuthorization", "o", "", agent_accept, 0),
	/* other profiles (audio, input, ...) from untrusted devices: no */
	SD_BUS_METHOD("AuthorizeService", "os", "", agent_reject, 0),
	SD_BUS_METHOD("Cancel", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

/* ---- pairing mode ---- */

static int on_unregistered(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct badapter *a = ud;

	if (a->again) {
		a->again = 0;
		if (offered && !busy())
			advertise(a, 1);
	}
	return 0;
}

/*
 * The advertisement again, for pair_ble to take: bluetoothd reads its properties when it is
 * registered. Registered anew only once bluetoothd has answered the unregistering; before, it
 * refuses the path as one it has already, and keeps the old advertisement.
 */
static void readvertise_pairing(void)
{
	int i;

	if (!offered)
		return;
	for (i = 0; i < n_ad; i++) {
		struct badapter *a = &ad[i];

		if (!a->adv) {
			if (!busy())
				advertise(a, 1);
			continue;
		}
		a->adv = 0;
		a->again = 1;
		if (sd_bus_call_method_async(bus, NULL, "org.bluez", a->path, "org.bluez.LEAdvertisingManager1",
					     "UnregisterAdvertisement", on_unregistered, a, "o", ADV_PATH) < 0) {
			a->again = 0;
			if (!busy())
				advertise(a, 1);
		}
	}
}

static void pair_close(const char *why, const char *who)
{
	int i;

	if (!pair_until)
		return;
	pair_until = 0;
	pair_closed = now_ms();
	if (pair_timer)
		ev_cancel(pair_timer);
	pair_timer = 0;
	for (i = 0; i < n_ad; i++) {
		set_prop(ad[i].path, "Discoverable", "b", 0);
		set_prop(ad[i].path, "Pairable", "b", 0);
	}
	if (agent)
		call("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", "o", AGENT_PATH);
	agent = 0;
	if (pair_ble) {
		pair_ble = 0;
		readvertise_pairing();
	}
	if (who) {
		logmsg("pairing mode closed: paired with %s", who);
		control_pair_event(1, "paired %s", who);
	} else {
		logmsg("pairing mode closed (%s)", why);
		control_pair_event(1, "closed %s", why);
	}
}

static void pair_timeout(void *ud)
{
	pair_timer = 0;
	pair_close("timeout", NULL);
}

/* the devices paired when pairing mode opened, and one to remove (bluez_new_key()) */
#define PAIR_GRACE_MS	30000
static struct { char addr[18], adapter[64]; } before[64];
static char undo_addr[4][18];
static int n_before, n_undo;
static unsigned undo_timer;

int bluez_pair_open(unsigned secs, int ble, char *why, size_t len)
{
	int i, n = 0;

	if (pair_until)
		return snprintf(why, len, "pairing mode is open already"), -1;
	if (!n_ad)
		return snprintf(why, len, "no adapter"), -1;
	if (ble && !offered) {
		logmsg("pairing mode: discoverable over classic too: the console isn't offered over BLE");
		ble = 0;
	}
	/*
	 * Discoverable over BLE only needs the advertisement: on a controller without LE, bluetoothd
	 * refuses it, and nothing would find the box. A session on the service has it withdrawn for
	 * now, and it comes back when the session ends.
	 */
	for (i = 0; ble && !busy() && i < n_ad && !ad[i].adv; i++)
		;
	if (ble && !busy() && i == n_ad) {
		logmsg("pairing mode: discoverable over classic too: bluetoothd isn't advertising the console "
		       "(no BLE on the controller?)");
		ble = 0;
	}
	get_owner();
	if (call("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", "os", AGENT_PATH, "NoInputNoOutput") < 0)
		return snprintf(why, len, "bluetoothd refused the agent"), -1;
	agent = 1;
	call("/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent", "o", AGENT_PATH);
	{	/* who is paired now, with which adapter: a new key for one of these isn't a new device (bluez_new_key()) */
		static char addrs[64][18], adapters[64][64];
		int k;

		n_before = bonded_on ? bonded_on(addrs, adapters, 64) : -1;
		if (n_before < 0) {
			logmsg("pairing mode: the paired devices can't be listed: a pairing that uses the address of one "
			       "of them won't be noticed");
			n_before = 0;
		}
		for (k = 0; k < n_before; k++) {
			memcpy(before[k].addr, addrs[k], sizeof(before[k].addr));
			memcpy(before[k].adapter, adapters[k], sizeof(before[k].adapter));
		}
		if (n_before == 64)
			logmsg("pairing mode: more than 64 paired devices: only the first 64 are watched");
	}
	pair_until = now_ms() + secs * 1000L;
	for (i = 0; i < n_ad; i++) {
		set_prop(ad[i].path, "PairableTimeout", "u", secs);
		set_prop(ad[i].path, "DiscoverableTimeout", "u", secs);
		if (set_prop(ad[i].path, "Pairable", "b", 1) < 0 ||
		    (!ble && set_prop(ad[i].path, "Discoverable", "b", 1) < 0)) {
			set_prop(ad[i].path, "Discoverable", "b", 0);
			set_prop(ad[i].path, "Pairable", "b", 0);
			continue;
		}
		logmsg("hci%d: pairing mode open for %u s%s: pair from the other device now", ad[i].index, secs,
		       ble ? ", discoverable over BLE only" : "");
		n++;
	}
	if (n && ble) {
		pair_ble = 1;
		readvertise_pairing();
		if (busy())
			logmsg("pairing mode: a session on the service has the advertisement withdrawn: "
			       "nothing finds the box over BLE until it ends");
	}
	if (!n) {
		pair_close("the adapters refused", NULL);
		return snprintf(why, len, "the adapters refused"), -1;
	}
	pair_timer = ev_after(secs * 1000L, pair_timeout, NULL);
	return 0;
}

void bluez_pair_stop(void)
{
	pair_close("as asked", NULL);
}

long long bluez_pair_left(void)
{
	long long left = pair_until - now_ms();

	return pair_until ? (left > 0 ? (left + 999) / 1000 : 1) : 0;
}

/*
 * bluetoothd refuses, without asking the agent, to pair with a device it has keys for
 * (JustWorksRepairing = never, the default): a device that forgot this box and pairs again.
 */
void bluez_auth_failed(int index, const char *addr, int status)
{
	char path[96], a[18];
	int paired = 0, i;

	if (!bus || !pair_until)
		return;
	snprintf(a, sizeof(a), "%s", addr);
	for (i = 0; a[i]; i++)
		if (a[i] == ':')
			a[i] = '_';
	snprintf(path, sizeof(path), "/org/bluez/hci%d/dev_%s", index, a);
	sd_bus_get_property_trivial(bus, "org.bluez", path, "org.bluez.Device1", "Paired", NULL, 'b', &paired);
	if (paired) {
		logmsg("%s tried to pair, but is paired here already, and bluetoothd doesn't pair again", addr);
		control_pair_event(0, "refused %s", addr);
	} else {
		logmsg("%s: pairing failed (status 0x%02x)", addr, status);
	}
}

/*
 * A new key for a device that was paired before pairing mode opened. bluetoothd's agent is asked
 * about a pairing only where the kernel asks, and with "just works" on a bearer the device has no
 * key for it doesn't: the key is simply stored, beside the device's own, under its address. An LE
 * pairing can also end by naming a paired device's address as its identity. Either way whoever
 * holds the new key would be that device here, with its access list line and its enrolment, and no
 * property says so (it was Paired already). bluetoothd has no way to take one key back, so the
 * device is removed whole, a moment later (bluetoothd is still storing): it pairs again, in a
 * pairing mode of its own.
 */

static void undo_pairing(void *ud)
{
	int i, again = ud == NULL;

	undo_timer = 0;
	for (i = 0; i < n_undo; i++) {
		if (again)
			logmsg("%s: removed, with the pairing that used its address, and its enrolment: pair it again "
			       "(btconsole pairing)", undo_addr[i]);
		bluez_remove(undo_addr[i]);
	}
	/* once more a little later: a bluetoothd that was slow may have stored the key after the removal */
	if (again)
		undo_timer = ev_after(5000, undo_pairing, &undo_timer);
	else
		n_undo = 0;
}

void bluez_new_key(int index, const char *addr, const char *what)
{
	char adapter[32];
	int i;

	/* pairing mode, and a while after: a pairing that began in it may end after it has closed */
	if (!pair_until && now_ms() - pair_closed >= PAIR_GRACE_MS)
		return;
	snprintf(adapter, sizeof(adapter), "/org/bluez/hci%d", index);
	for (i = 0; i < n_before && (strcasecmp(before[i].addr, addr) || strcmp(before[i].adapter, adapter)); i++)
		;
	if (i == n_before)
		return;		/* a device that is pairing with this adapter for the first time: what pairing mode is for */
	for (i = 0; i < n_undo && strcasecmp(undo_addr[i], addr); i++)
		;
	if (i < n_undo)
		return;		/* being undone already: the rest of that pairing's keys */
	logmsg("pairing: %s for %s, which was paired here already: someone paired as that device. Pairing mode is "
	       "closed, its links are dropped and the device is removed", what, addr);
	/* nothing starts as that device from now, and what it has open ends: the key is live at once */
	bond_block(addr, 15000);
	peers_drop(addr);
	links_disconnect(index, addr, BEARER_CLASSIC);
	links_disconnect(index, addr, BEARER_LE);
	control_pair_event(0, "refused %s", addr);
	pair_close("a paired device's address was used", NULL);
	if (n_undo < (int)(sizeof(undo_addr) / sizeof(undo_addr[0])))
		snprintf(undo_addr[n_undo++], sizeof(undo_addr[0]), "%s", addr);
	if (undo_timer)
		ev_cancel(undo_timer);
	undo_timer = ev_after(1500, undo_pairing, NULL);
}

/* A device's Paired (or Bonded) turned true while the window is open: done. */
static int on_props_changed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *path = sd_bus_message_get_path(m), *iface, *key;
	char addr[18];
	int paired = 0, v;

	if (!pair_until || !path || !adapter_of(path) || !path_address(path, addr))
		return 0;
	if (sd_bus_message_read(m, "s", &iface) < 0 || strcmp(iface, "org.bluez.Device1"))
		return 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return 0;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		if ((!strcmp(key, "Paired") || !strcmp(key, "Bonded")) && sd_bus_message_read(m, "v", "b", &v) >= 0)
			paired |= v;
		else
			sd_bus_message_skip(m, "v");
		sd_bus_message_exit_container(m);
	}
	if (paired)
		pair_close(NULL, addr);
	return 0;
}

/* ---- removing a device ---- */

int bluez_remove(const char *peer)
{
	char path[sizeof(ad[0].path) + 24], a[18];
	int i, found = 0;

	snprintf(a, sizeof(a), "%s", peer);
	for (i = 0; a[i]; i++)
		a[i] = a[i] == ':' ? '_' : a[i] >= 'a' && a[i] <= 'f' ? a[i] - 32 : a[i];
	for (i = 0; i < n_ad; i++) {
		snprintf(path, sizeof(path), "%.63s/dev_%.17s", ad[i].path, a);
		if (!found)
			peers_drop(peer);
		if (call(ad[i].path, "org.bluez.Adapter1", "RemoveDevice", "o", path) >= 0)
			found = 1;
	}
	if (found) {
		enrol_remove(peer);
		logmsg("%s: removed", peer);
	}
	return found;
}

/* ---- adapters ---- */

static void add_adapter(const char *path)
{
	const char *base = strrchr(path, '/');
	struct badapter *a = adapter_of(path);
	char *address = NULL;
	int index;

	if ((a && !strcmp(a->path, path)) || !base || strncmp(base + 1, "hci", 3))
		return;
	index = atoi(base + 4);
	if (!adapter_selected(&opt.sel, index) || n_ad == MAX_ADAPTERS)
		return;
	if (sd_bus_get_property_string(bus, "org.bluez", path, "org.bluez.Adapter1", "Address", NULL, &address) < 0)
		return;
	a = &ad[n_ad++];
	memset(a, 0, sizeof(*a));
	snprintf(a->path, sizeof(a->path), "%s", path);
	snprintf(a->address, sizeof(a->address), "%s", address);
	a->index = index;
	free(address);
	if (offered) {
		register_app(a);
		if (!busy())
			advertise(a, 1);
	}
	logmsg("hci%d (%s): through bluetoothd", index, a->address);
}

static void remove_adapter(const char *path)
{
	int i;

	for (i = 0; i < n_ad; i++)
		if (!strcmp(ad[i].path, path)) {
			logmsg("hci%d: gone", ad[i].index);
			ad[i] = ad[--n_ad];
			return;
		}
}

/* Does this "a{sa{sv}}" or "as" list of interfaces have IFACE? Leaves the message after the list. */
static int has_iface(sd_bus_message *m, const char *iface, int with_props)
{
	const char *name;
	int found = 0;

	if (sd_bus_message_enter_container(m, 'a', with_props ? "{sa{sv}}" : "s") < 0)
		return 0;
	if (with_props) {
		while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
			if (sd_bus_message_read(m, "s", &name) >= 0 && !strcmp(name, iface))
				found = 1;
			sd_bus_message_skip(m, "a{sv}");
			sd_bus_message_exit_container(m);
		}
	} else {
		while (sd_bus_message_read(m, "s", &name) > 0)
			if (!strcmp(name, iface))
				found = 1;
	}
	sd_bus_message_exit_container(m);
	return found;
}

static int on_iface_added(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *path;

	if (sd_bus_message_read(m, "o", &path) >= 0 && has_iface(m, "org.bluez.GattManager1", 1))
		add_adapter(path);
	return 0;
}

static int on_iface_removed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *path;

	if (sd_bus_message_read(m, "o", &path) >= 0 && has_iface(m, "org.bluez.GattManager1", 0))
		remove_adapter(path);
	return 0;
}

static void find_adapters(void)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	char paths[MAX_ADAPTERS][64];
	const char *path;
	int n = 0, i;

	if (sd_bus_call_method(bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
			       &e, &m, "") < 0) {
		logmsg("bluetoothd doesn't answer (%s)", e.message ? e.message : "?");
		sd_bus_error_free(&e);
		return;
	}
	if (sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}") >= 0) {
		while (sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
			if (sd_bus_message_read(m, "o", &path) >= 0 && has_iface(m, "org.bluez.GattManager1", 1) &&
			    n < MAX_ADAPTERS)
				snprintf(paths[n++], sizeof(paths[0]), "%s", path);
			sd_bus_message_exit_container(m);
		}
	}
	sd_bus_message_unref(m);
	for (i = 0; i < n; i++)
		add_adapter(paths[i]);
	if (!n_ad)
		logmsg("no adapter%s%s through bluetoothd yet: waiting for one", opt.adapter ? " " : "",
		       opt.adapter ? opt.adapter : "");
}

/* ---- the backend ---- */

int bluez_start(void)
{
	bus = serve_bus();
	if (!bus) {
		logmsg("bluetoothd backend: no system bus");
		return -1;
	}
	get_owner();
	load_handle();
	if (sd_bus_add_object_manager(bus, NULL, APP_PATH) < 0 ||
	    sd_bus_add_object_vtable(bus, NULL, SVC_PATH, "org.bluez.GattService1", service_vtable, NULL) < 0 ||
	    sd_bus_add_object_vtable(bus, NULL, RX_PATH, "org.bluez.GattCharacteristic1", rx_vtable, NULL) < 0 ||
	    sd_bus_add_object_vtable(bus, NULL, TX_PATH, "org.bluez.GattCharacteristic1", tx_vtable, NULL) < 0 ||
	    sd_bus_add_object_vtable(bus, NULL, AGENT_PATH, "org.bluez.Agent1", agent_vtable, NULL) < 0) {
		logmsg("bluetoothd backend: can't put our objects on the system bus");
		return -1;
	}
	sd_bus_match_signal(bus, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
			    on_iface_added, NULL);
	sd_bus_match_signal(bus, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
			    on_iface_removed, NULL);
	sd_bus_match_signal(bus, NULL, "org.bluez", NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
			    on_props_changed, NULL);
	find_adapters();
	return 0;
}

void bluez_stop(void)
{
	pair_close("stopping", NULL);
	bluez_ble(0, 0);
}

/* The service and its advertisement: on with this PSM in it (0: none), or off. */
void bluez_ble(int on, unsigned with_psm)
{
	const char *name;
	int i;

	if (!bus)
		return;
	if (offered) {
		if (busy())
			finish(1);
		for (i = 0; i < n_ad; i++) {
			advertise(&ad[i], 0);
			unregister_app(&ad[i]);
		}
		psm_slot = sd_bus_slot_unref(psm_slot);
		adv_slot = sd_bus_slot_unref(adv_slot);
		offered = 0;
	}
	if (!on)
		return;
	psm = with_psm;
	if (psm && sd_bus_add_object_vtable(bus, &psm_slot, PSM_PATH, "org.bluez.GattCharacteristic1", psm_vtable,
					    NULL) < 0)
		psm = 0;
	name = adv_name();
	if (sd_bus_add_object_vtable(bus, &adv_slot, ADV_PATH, "org.bluez.LEAdvertisement1",
				     name ? adv_named_vtable : adv_vtable, (void *)name) < 0)
		logmsg("BLE: can't put the advertisement on the system bus");
	offered = 1;
	for (i = 0; i < n_ad; i++) {
		register_app(&ad[i]);
		advertise(&ad[i], 1);
	}
	logmsg("BLE: the service through bluetoothd%s", psm ? ", with the L2CAP channel's PSM" : "");
}

/* --name changed: the advertisement again. */
void bluez_readvertise(void)
{
	const char *name;
	int i;

	if (!offered)
		return;
	for (i = 0; i < n_ad; i++)
		advertise(&ad[i], 0);
	adv_slot = sd_bus_slot_unref(adv_slot);
	name = adv_name();
	sd_bus_add_object_vtable(bus, &adv_slot, ADV_PATH, "org.bluez.LEAdvertisement1",
				 name ? adv_named_vtable : adv_vtable, (void *)name);
	if (!busy())
		advertise_all(1);
}

int bluez_service_on(void)
{
	return offered;
}

void bluez_status(say_fn say, void *ud)
{
	char list[MAX_ADAPTERS * 6 + 1] = "";
	int i, apps = 0;

	for (i = 0; i < n_ad; i++) {
		snprintf(list + strlen(list), sizeof(list) - strlen(list), "%shci%d", i ? "," : "", ad[i].index);
		apps += ad[i].app == 2;
	}
	say(ud, "backend bluetoothd adapters=%s", n_ad ? list : "none");
	if (offered)
		say(ud, "gatt service=on registered=%d/%d handle=0x%04x psm=%s session=%s", apps, n_ad, handle,
		    psm ? "yes" : "no", busy() ? ss.peer : "none");
	if (pair_until)
		say(ud, "pairing open left=%llds", bluez_pair_left());
}

