// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * bleconsole serve: a login console as a BLE GATT service, for clients that can't do RFCOMM
 * (iPhones and iPads above all) and for BLE terminal apps.
 *
 * It offers the Nordic UART Service through bluetoothd (org.bluez.GattManager1) and advertises it
 * (LEAdvertisingManager1). A central that turns notifications on gets a session: the same
 * session code as btconsole serve (session.c), behind a bridge to the two characteristics
 * (blebridge.c).
 *
 * One session at a time, and for its duration no other central. bluetoothd's GATT server has one
 * notification stream per characteristic, not per device: every central that subscribed gets
 * what the session prints. So while a session is open the advertisement is withdrawn (nobody new
 * can connect), and any other central that is connected to the adapter is disconnected. Input is
 * taken per write, with the writing device's identity checked, so another device can't type.
 * docs/BLE.md and docs/SECURITY.md say more.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ble.h"
#include "kmsg.h"
#include "link.h"
#include "minigatt.h"
#include "sdbus.h"
#include "session.h"
#include "util.h"

#define APP_PATH	"/org/btconsole/ble"
#define SVC_PATH	APP_PATH "/service0"
#define RX_PATH		SVC_PATH "/rx"
#define TX_PATH		SVC_PATH "/tx"
#define PSM_PATH	SVC_PATH "/psm"
#define ADV_PATH	"/org/btconsole/bleadv"

#define MAX_CHANNELS	8	/* sessions on L2CAP channels at once */

#define MAX_ADAPTERS	8
#define DEFAULT_GAP_MS	8

struct adapter {
	char path[64];
	char address[18];
	int app, adv;		/* registered with bluetoothd: 0 no, 1 asked, 2 yes */
};

struct serve {
	sd_bus *bus;
	const struct ble_profile *profile;
	const char *want_adapter;	/* -i, or NULL: every adapter */
	const char *storage;
	const char *name;		/* --name: advertised instead of the adapter's name */
	char **command;
	int insecure, gap_ms;
	char *bluez_owner;
	struct adapter adapters[MAX_ADAPTERS];
	int n_adapters;
	/* the session, if pid > 0 */
	pid_t pid;
	char dev[128];		/* its device's object path */
	char peer[18];
	int in_fd;		/* what the central writes goes in here, to the session's bridge */
	uint16_t handle;	/* the service's first attribute handle, once bluetoothd has given it one */
	/* the L2CAP channel: a listening socket, and a process for each session on it */
	unsigned psm;		/* 0: none */
	int chan_fd;
	pid_t chan[MAX_CHANNELS];
	char chan_peer[MAX_CHANNELS][18];
	int n_chan;
};

static struct serve *serving;	/* for on_registered, which only gets an adapter's state */

/*
 * The service's handle outlives this process: bluetoothd gives a service that registers again a
 * place after the last one it gave out, so a restarted server would move, and a paired Mac
 * would write to where it was.
 */
#ifndef STATE_DIR
#define STATE_DIR	"/var/lib/btconsole"
#endif
#define HANDLE_FILE	STATE_DIR "/ble-handle"

static uint16_t load_handle(void)
{
	FILE *f = fopen(HANDLE_FILE, "r");
	unsigned h = 0;

	if (!f)
		return 0;
	if (fscanf(f, "%u", &h) != 1 || h > 0xffff)
		h = 0;
	fclose(f);
	return h;
}

static void save_handle(uint16_t h)
{
	FILE *f;

	mkdir(STATE_DIR, 0700);
	f = fopen(HANDLE_FILE, "w");
	if (!f)
		return;
	fprintf(f, "%u\n", h);
	fclose(f);
}

/* ---- bluetoothd ---- */

static void get_bluez_owner(struct serve *s)
{
	sd_bus_message *reply = NULL;
	const char *owner;

	free(s->bluez_owner);
	s->bluez_owner = NULL;
	if (sd_bus_call_method(s->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			       "GetNameOwner", NULL, &reply, "s", "org.bluez") >= 0 &&
	    sd_bus_message_read(reply, "s", &owner) >= 0)
		s->bluez_owner = strdup(owner);
	sd_bus_message_unref(reply);
}

/* Only bluetoothd may call our objects' methods. */
static int from_bluez(struct serve *s, sd_bus_message *m)
{
	const char *sender = sd_bus_message_get_sender(m);

	if (sender && s->bluez_owner && !strcmp(sender, s->bluez_owner))
		return 1;
	get_bluez_owner(s);	/* it may have restarted */
	return sender && s->bluez_owner && !strcmp(sender, s->bluez_owner);
}

static struct adapter *adapter_of(struct serve *s, const char *path)
{
	int i;

	for (i = 0; i < s->n_adapters; i++) {
		size_t len = strlen(s->adapters[i].path);

		if (!strncmp(path, s->adapters[i].path, len) && (!path[len] || path[len] == '/'))
			return &s->adapters[i];
	}
	return NULL;
}

/*
 * Is the device bonded, i.e. did bluetoothd store a long-term key for it? An encrypted link alone
 * doesn't say so (see peer_bonded in btconsole.c): pairing without bonding encrypts too.
 */
static int bonded(struct serve *s, const struct adapter *a, const char *peer)
{
	char path[PATH_MAX], line[256];
	int found = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s/%s/info", s->storage, a->address, peer);
	f = fopen(path, "re");
	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = !strncmp(line, "[LongTermKey]", 13) || !strncmp(line, "[PeripheralLongTermKey]", 23) ||
			!strncmp(line, "[SlaveLongTermKey]", 18);
	fclose(f);
	return found;
}

static void disconnect(struct serve *s, const char *dev)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;

	if (sd_bus_call_method(s->bus, "org.bluez", dev, "org.bluez.Device1", "Disconnect", &e, NULL, "") < 0 &&
	    !sd_bus_error_has_name(&e, "org.freedesktop.DBus.Error.UnknownObject"))
		logmsg("%s: disconnect: %s", dev, e.message ? e.message : "?");
	sd_bus_error_free(&e);
}

/* ---- other centrals: none during a session ---- */

#define HCIGETCONNLIST	_IOR('H', 212, int)
#define LE_LINK		0x80

struct hci_conn_info {
	uint16_t handle;
	bdaddr_t bdaddr;
	uint8_t type, out;
	uint16_t state;
	uint32_t link_mode;
};

struct hci_conn_list_req {
	uint16_t dev_id, conn_num;
	struct hci_conn_info conn_info[32];
};

/*
 * Is ADDRESS connected to adapter hciINDEX as a central, over LE? -1 if the kernel doesn't say.
 * The adapter's own outgoing connections (a sensor, a keyboard) aren't ours to drop.
 */
static int is_central(int index, const char *address)
{
	struct hci_conn_list_req req;
	bdaddr_t ba;
	int fd, i, r;

	if (index < 0 || str2ba(address, &ba) < 0)
		return -1;
	memset(&req, 0, sizeof(req));
	req.dev_id = index;
	req.conn_num = 32;
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	r = ioctl(fd, HCIGETCONNLIST, &req);
	close(fd);
	if (r < 0)
		return -1;
	for (i = 0; i < req.conn_num && i < 32; i++)
		if (!bacmp(&req.conn_info[i].bdaddr, &ba))
			return req.conn_info[i].type == LE_LINK && !req.conn_info[i].out;
	return 0;
}

static int adapter_index(const struct adapter *a)
{
	const char *base = strrchr(a->path, '/');

	return base && !strncmp(base + 1, "hci", 3) ? atoi(base + 4) : -1;
}

/* DEV connected during a session, or was connected when it started: if it's another central, out. */
static void drop_if_central(struct serve *s, const char *dev)
{
	struct adapter *a = adapter_of(s, dev);
	char *address = NULL;
	int c;

	if (s->pid <= 0 || !a || !strcmp(dev, s->dev) || a != adapter_of(s, s->dev))
		return;
	if (sd_bus_get_property_string(s->bus, "org.bluez", dev, "org.bluez.Device1", "Address", NULL, &address) < 0)
		return;
	c = is_central(adapter_index(a), address);
	if (c) {	/* also when the kernel didn't say: better one connection too few */
		logmsg("%s: disconnected: %s has the console", address, s->peer);
		disconnect(s, dev);
	}
	free(address);
}

/* Every connected device on the session's adapter. */
static void drop_other_centrals(struct serve *s)
{
	sd_bus_message *m = NULL;
	const char *path, *iface, *key;
	char paths[32][128];
	int n = 0, i, b;

	if (sd_bus_call_method(s->bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
			       NULL, &m, "") < 0)
		return;
	if (sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}") < 0)
		goto out;
	while (sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
		if (sd_bus_message_read(m, "o", &path) < 0 || sd_bus_message_enter_container(m, 'a', "{sa{sv}}") < 0)
			break;
		while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
			if (sd_bus_message_read(m, "s", &iface) < 0)
				break;
			if (strcmp(iface, "org.bluez.Device1")) {
				sd_bus_message_skip(m, "a{sv}");
			} else if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
				while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
					if (sd_bus_message_read(m, "s", &key) >= 0 && !strcmp(key, "Connected") &&
					    sd_bus_message_read(m, "v", "b", &b) >= 0) {
						if (b && n < 32)
							snprintf(paths[n++], sizeof(paths[0]), "%s", path);
					} else {
						sd_bus_message_skip(m, "v");
					}
					sd_bus_message_exit_container(m);
				}
				sd_bus_message_exit_container(m);
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
		sd_bus_message_exit_container(m);
	}
out:
	sd_bus_message_unref(m);
	for (i = 0; i < n; i++)
		drop_if_central(s, paths[i]);
}

/* ---- registering with bluetoothd ---- */

static void register_app(struct serve *s, struct adapter *a);

static int on_registered(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	int *state = ud;	/* an adapter's app or adv */
	const sd_bus_error *e = sd_bus_message_get_error(m);

	struct serve *s = serving;
	struct adapter *a = NULL;
	int i;

	for (i = 0; i < s->n_adapters; i++)
		if (state == &s->adapters[i].app)
			a = &s->adapters[i];
	if (e && a && s->handle) {
		/* our handles are taken on this adapter: let bluetoothd choose */
		s->handle = 0;
		register_app(s, a);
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

/* The replies come from bluetoothd after it has read our objects, so these can't be blocking calls. */
static void advertise(struct serve *s, struct adapter *a, int on)
{
	if (on && !a->adv) {
		a->adv = 1;
		if (sd_bus_call_method_async(s->bus, NULL, "org.bluez", a->path, "org.bluez.LEAdvertisingManager1",
					     "RegisterAdvertisement", on_registered, &a->adv, "oa{sv}", ADV_PATH, 0) < 0)
			a->adv = 0;
	} else if (!on && a->adv) {
		a->adv = 0;
		sd_bus_call_method_async(s->bus, NULL, "org.bluez", a->path, "org.bluez.LEAdvertisingManager1",
					 "UnregisterAdvertisement", NULL, NULL, "o", ADV_PATH);
	}
}

static void advertise_all(struct serve *s, int on)
{
	int i;

	for (i = 0; i < s->n_adapters; i++)
		advertise(s, &s->adapters[i], on);
}

static void register_app(struct serve *s, struct adapter *a)
{
	a->app = 1;
	if (sd_bus_call_method_async(s->bus, NULL, "org.bluez", a->path, "org.bluez.GattManager1", "RegisterApplication",
				     on_registered, &a->app, "oa{sv}", APP_PATH, 0) < 0)
		a->app = 0;
}

static void add_adapter(struct serve *s, const char *path)
{
	const char *base = strrchr(path, '/');
	struct adapter *a = adapter_of(s, path);
	char *address = NULL;

	if (a && !strcmp(a->path, path))
		return;
	if (sd_bus_get_property_string(s->bus, "org.bluez", path, "org.bluez.Adapter1", "Address", NULL, &address) < 0)
		return;
	if (s->want_adapter && strcasecmp(s->want_adapter, address) && (!base || strcmp(base + 1, s->want_adapter))) {
		free(address);
		return;
	}
	if (s->n_adapters == MAX_ADAPTERS) {
		free(address);
		return;
	}
	a = &s->adapters[s->n_adapters++];
	memset(a, 0, sizeof(*a));
	snprintf(a->path, sizeof(a->path), "%s", path);
	snprintf(a->address, sizeof(a->address), "%s", address);
	free(address);
	register_app(s, a);
	if (s->pid <= 0)
		advertise(s, a, 1);
	logmsg("%s (%s): offering the console", base ? base + 1 : path, a->address);
}

/*
 * bluetoothd keeps a bonded device's subscription (its CCC value) when the device disconnects.
 * When that device comes back and subscribes, bluetoothd sees no change and doesn't call
 * AcquireNotify: no session. Taking the service away makes bluetoothd forget the subscriptions
 * to it, so after every session it is registered anew. bluetoothd would give it new handles each
 * time, and a client that remembers the old ones (macOS) then writes to nothing: the service's
 * Handle property asks for the handles it had.
 */
static void register_again(struct serve *s)
{
	struct adapter *a;
	int i;

	for (i = 0; i < s->n_adapters; i++) {
		a = &s->adapters[i];
		if (a->app != 2)
			continue;
		sd_bus_call_method_async(s->bus, NULL, "org.bluez", a->path, "org.bluez.GattManager1",
					 "UnregisterApplication", NULL, NULL, "o", APP_PATH);
		register_app(s, a);
	}
}

static void remove_adapter(struct serve *s, const char *path)
{
	int i;

	for (i = 0; i < s->n_adapters; i++)
		if (!strcmp(s->adapters[i].path, path)) {
			logmsg("%s: gone", strrchr(path, '/') + 1);
			s->adapters[i] = s->adapters[--s->n_adapters];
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
		add_adapter(ud, path);
	return 0;
}

static int on_iface_removed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *path;

	if (sd_bus_message_read(m, "o", &path) >= 0 && has_iface(m, "org.bluez.GattManager1", 0))
		remove_adapter(ud, path);
	return 0;
}

static void find_adapters(struct serve *s)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	char paths[MAX_ADAPTERS][64];
	const char *path;
	int n = 0, i;

	if (sd_bus_call_method(s->bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
			       &e, &m, "") < 0) {
		logmsg("bluetoothd doesn't answer (%s): waiting for it", e.message ? e.message : "?");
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
		add_adapter(s, paths[i]);
	if (!s->n_adapters)
		logmsg("no adapter%s%s that can be a BLE peripheral yet: waiting for one", s->want_adapter ? " " : "",
		       s->want_adapter ? s->want_adapter : "");
}

/* ---- the session ---- */

static void end_session(struct serve *s, int status, int keep_link)
{
	if (WIFSIGNALED(status))
		logmsg("%s: session over (signal %d)", s->peer, WTERMSIG(status));
	else
		logmsg("%s: session over", s->peer);
	close(s->in_fd);
	s->in_fd = -1;
	s->pid = 0;
	if (!keep_link) {
		disconnect(s, s->dev);	/* as closing an RFCOMM channel would: the client sees the end */
		register_again(s);
		advertise_all(s, 1);
	}
	s->dev[0] = 0;
}

static void reap(struct serve *s, int wait, int keep_link)
{
	int status;

	if (s->pid > 0 && waitpid(s->pid, &status, wait ? 0 : WNOHANG) == s->pid)
		end_session(s, status, keep_link);
}

/* "a{sv}": the device and MTU bluetoothd passes with a call. */
static void read_options(sd_bus_message *m, const char **dev, uint16_t *mtu)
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
		else
			sd_bus_message_skip(m, "v");
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

/*
 * A central turned notifications on: bluetoothd asks for a socket to read them from. That's the
 * start of a session.
 */
static int tx_acquire_notify(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	const char *dev = NULL;
	struct adapter *a;
	char *address = NULL;
	uint16_t mtu = 23;
	int out[2] = { -1, -1 }, in[2] = { -1, -1 }, sp[2], r;
	sigset_t none;
	pid_t pid;

	if (!from_bluez(s, m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	read_options(m, &dev, &mtu);
	a = dev ? adapter_of(s, dev) : NULL;
	if (!a || sd_bus_get_property_string(s->bus, "org.bluez", dev, "org.bluez.Device1", "Address", NULL, &address) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no device");

	reap(s, 0, !strcmp(dev, s->dev));
	if (s->pid > 0 && !strcmp(dev, s->dev)) {
		/* the same central again (it resubscribed): its old session goes */
		kill(s->pid, SIGTERM);
		reap(s, 1, 1);
	}
	if (s->n_chan > 0) {
		/* a session here would take the advertisement away and drop the other devices */
		logmsg("%s: refused: %d session%s open on the L2CAP channel", address, s->n_chan, s->n_chan > 1 ? "s" : "");
		r = sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "in use");
		free(address);
		return r;
	}
	if (s->pid > 0) {
		logmsg("%s: refused: %s has the console", address, s->peer);
		r = sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "in use");
		disconnect(s, dev);
		free(address);
		return r;
	}
	if (!s->insecure && !bonded(s, a, address)) {
		logmsg("%s: refused: not paired with this adapter (no stored key)", address);
		r = sd_bus_reply_method_errorf(m, "org.bluez.Error.NotAuthorized", "not paired");
		disconnect(s, dev);
		free(address);
		return r;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, out) < 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, in) < 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0) {
		logmsg("%s: socketpair: %s", address, strerror(errno));
		if (out[0] >= 0) {
			close(out[0]);
			close(out[1]);
		}
		if (in[0] >= 0) {
			close(in[0]);
			close(in[1]);
		}
		free(address);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "no sockets");
	}

	snprintf(s->dev, sizeof(s->dev), "%s", dev);
	snprintf(s->peer, sizeof(s->peer), "%s", address);
	free(address);
	s->pid = -1;	/* claimed: what follows sees a session */
	advertise_all(s, 0);

	/*
	 * Two processes: the session (session.c, on one end of sp), and above it the bridge between
	 * the other end and the characteristics. We watch the bridge; when it ends, so has the session.
	 */
	pid = fork();
	if (pid == 0) {
		close(sd_bus_get_fd(s->bus));	/* not ours: no sd-bus calls in this process */
		close(out[1]);
		close(in[1]);
		pid = fork();
		if (pid == 0) {
			close(sp[1]);
			close(out[0]);
			close(in[0]);
			{
				char link[128];
				bdaddr_t la, pa;

				/* bluetoothd has the link: LE, or ATT over classic */
				if (str2ba(a->address, &la) == 0 && str2ba(s->peer, &pa) == 0)
					link_describe(link, sizeof(link), s->storage, -1, &la, &pa, -1, -1);
				else
					link[0] = 0;
				session(sp[0], s->peer, link[0] ? link : NULL, s->command, 0);
			}
		}
		close(sp[0]);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);	/* SIGTERM ends the bridge, and with it the session */
		if (pid > 0)
			ble_bridge(sp[1], in[0], out[0], mtu > 3 ? mtu - 3 : 20, s->gap_ms);
		_exit(0);
	}
	close(sp[0]);
	close(sp[1]);
	close(out[0]);
	close(in[0]);
	if (pid < 0) {
		logmsg("%s: fork: %s", s->peer, strerror(errno));
		close(out[1]);
		close(in[1]);
		s->pid = 0;
		advertise_all(s, 1);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "fork");
	}
	s->pid = pid;
	s->in_fd = in[1];
	logmsg("%s: connected, %u bytes a packet", s->peer, mtu > 3 ? mtu - 3 : 20);
	drop_other_centrals(s);
	r = sd_bus_reply_method_return(m, "hq", out[1], mtu);
	close(out[1]);	/* bluetoothd has its own copy now */
	return r;
}

/* What the central typed. Only the session's own device may. */
static int rx_write_value(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	const char *dev = NULL;
	const void *data;
	uint16_t mtu = 0;
	size_t len;

	if (!from_bluez(s, m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	if (sd_bus_message_read_array(m, 'y', &data, &len) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.InvalidValueLength", "no value");
	read_options(m, &dev, &mtu);
	if (s->pid <= 0 || !dev || strcmp(dev, s->dev))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "no session");
	if (len && send(s->in_fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Failed", "the session isn't reading");
	return sd_bus_reply_method_return(m, "");
}

static int method_ok(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	return sd_bus_reply_method_return(m, "");
}

/* ---- our objects ---- */

static int get_uuid(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		    void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	char u[37];
	uint8_t b[16];

	uuid_parse(!strcmp(path, SVC_PATH) ? s->profile->service : !strcmp(path, RX_PATH) ? s->profile->write :
		   !strcmp(path, PSM_PATH) ? BLE_PSM_UUID : s->profile->notify, b);
	uuid_str(b, u);
	return sd_bus_message_append(reply, "s", u);
}

static int get_true(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		    void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "b", 1);
}

static int get_false(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		     void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "b", 0);
}

static int get_service(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		       void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "o", SVC_PATH);
}

/* The encrypt- flags make bluetoothd refuse a write or a subscription on a link that isn't encrypted. */
static int get_flags(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		     void *ud, sd_bus_error *err)
{
	struct serve *s = ud;

	if (!strcmp(path, PSM_PATH))
		return s->insecure ? sd_bus_message_append(reply, "as", 1, "read") :
				     sd_bus_message_append(reply, "as", 2, "read", "encrypt-read");
	if (!strcmp(path, RX_PATH))
		return s->insecure ? sd_bus_message_append(reply, "as", 2, "write", "write-without-response") :
				     sd_bus_message_append(reply, "as", 3, "write", "write-without-response", "encrypt-write");
	return s->insecure ? sd_bus_message_append(reply, "as", 1, "notify") :
			     sd_bus_message_append(reply, "as", 2, "notify", "encrypt-notify");
}

/* 0: bluetoothd chooses, and then sets this to what it chose. */
static int get_handle(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
		      void *ud, sd_bus_error *err)
{
	struct serve *s = ud;

	return sd_bus_message_append(reply, "q", s->handle);
}

static int set_handle(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *value,
		      void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	uint16_t h;
	int r;

	if (!from_bluez(s, value))
		return -EPERM;
	r = sd_bus_message_read(value, "q", &h);
	if (r < 0)
		return r;
	if (h != s->handle)
		save_handle(h);
	s->handle = h;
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

/* ---- the L2CAP channel ---- */

/* The PSM, for a client that would rather have a channel than the service: 2 bytes, low first. */
static int psm_read_value(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	uint8_t v[2] = { s->psm & 0xff, s->psm >> 8 };
	sd_bus_message *reply = NULL;
	int r;

	if (!from_bluez(s, m))
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.NotPermitted", "not bluetoothd");
	r = sd_bus_message_new_method_return(m, &reply);
	if (r >= 0)
		r = sd_bus_message_append_array(reply, 'y', v, sizeof(v));
	if (r >= 0)
		r = sd_bus_send(NULL, reply, NULL);
	sd_bus_message_unref(reply);
	return r;
}

static const sd_bus_vtable psm_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("UUID", "s", get_uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Service", "o", get_service, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Flags", "as", get_flags, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("ReadValue", "a{sv}", "ay", psm_read_value, 0),
	SD_BUS_VTABLE_END
};

/* Listen as btconsole does for RFCOMM. The kernel sees to it that the link is encrypted. */
static int chan_listen(struct serve *s)
{
	const char *test = getenv("BLECONSOLE_COC_SOCKET");
	struct bt_security sec = { .level = s->insecure ? BT_SECURITY_LOW : BT_SECURITY_MEDIUM };
	struct sockaddr_l2 a;
	int fd;

	if (test) {
		struct sockaddr_un un = { .sun_family = AF_UNIX };

		snprintf(un.sun_path, sizeof(un.sun_path), "%s", test);
		unlink(test);
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0 || bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0 || listen(fd, 4) < 0) {
			logmsg("%s: %s", test, strerror(errno));
			if (fd >= 0)
				close(fd);
			return -1;
		}
		return fd;
	}
	fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_L2CAP);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.l2_family = AF_BLUETOOTH;
	a.l2_psm = htole16(s->psm);
	a.l2_bdaddr_type = BDADDR_LE_PUBLIC;
	/* an adapter named by address: only connections to it. hciN: its address now, if it is there */
	if (s->want_adapter)
		bt_adapter_address(s->want_adapter, &a.l2_bdaddr);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0 || listen(fd, 4) < 0) {
		logmsg("L2CAP channel on PSM 0x%02x: %s: the GATT service only", s->psm, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void chan_accept(struct serve *s)
{
	const char *test = getenv("BLECONSOLE_COC_SOCKET");
	struct sockaddr_l2 peer, local;
	socklen_t len = sizeof(peer);
	struct adapter *a = NULL;
	char who[18], here[18];
	pid_t pid;
	int c, i;

	c = accept4(s->chan_fd, test ? NULL : (struct sockaddr *)&peer, test ? NULL : &len, SOCK_CLOEXEC);
	if (c < 0)
		return;
	if (test) {
		/* the mock's one device, on the first adapter */
		snprintf(who, sizeof(who), "%s", getenv("BLECONSOLE_COC_PEER") ? getenv("BLECONSOLE_COC_PEER") : "AA:BB:CC:00:00:01");
		a = s->n_adapters ? &s->adapters[0] : NULL;
	} else {
		ba2str(&peer.l2_bdaddr, who);
		len = sizeof(local);
		if (getsockname(c, (struct sockaddr *)&local, &len) == 0) {
			ba2str(&local.l2_bdaddr, here);
			for (i = 0; i < s->n_adapters; i++)
				if (!strcasecmp(s->adapters[i].address, here))
					a = &s->adapters[i];
		}
	}
	if (!a) {
		logmsg("%s: refused: a channel to an adapter the console isn't offered on", who);
	} else if (!s->insecure && !bonded(s, a, who)) {
		logmsg("%s: refused: not paired with this adapter (no stored key)", who);
	} else if (s->pid != 0) {
		logmsg("%s: refused: %s has the console, through the GATT service", who, s->peer);
	} else if (s->n_chan == MAX_CHANNELS) {
		logmsg("%s: refused: %d sessions open already", who, s->n_chan);
	} else {
		pid = fork();
		if (pid == 0) {
			close(sd_bus_get_fd(s->bus));	/* not ours: no sd-bus calls in this process */
			close(s->chan_fd);
			{
				char link[128];
				bdaddr_t la, pa;

				if (str2ba(a->address, &la) == 0 && str2ba(who, &pa) == 0)
					link_describe(link, sizeof(link), s->storage, -1, &la, &pa, -1, c);
				else
					link[0] = 0;
				session(c, who, link[0] ? link : NULL, s->command, s->n_chan);
			}
		}
		if (pid > 0) {
			s->chan[s->n_chan] = pid;
			snprintf(s->chan_peer[s->n_chan], sizeof(s->chan_peer[0]), "%s", who);
			s->n_chan++;
			logmsg("%s: connected on the L2CAP channel (%d session%s)", who, s->n_chan, s->n_chan > 1 ? "s" : "");
		} else {
			logmsg("%s: fork: %s", who, strerror(errno));
		}
	}
	close(c);
}

static void chan_reap(struct serve *s)
{
	int i;

	for (i = 0; i < s->n_chan; )
		if (waitpid(s->chan[i], NULL, WNOHANG) == s->chan[i]) {
			logmsg("%s: session over", s->chan_peer[i]);
			s->n_chan--;
			s->chan[i] = s->chan[s->n_chan];
			memcpy(s->chan_peer[i], s->chan_peer[s->n_chan], sizeof(s->chan_peer[0]));
		} else {
			i++;
		}
}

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

static int get_adv_type(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "s", "peripheral");
}

static int get_adv_uuids(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			 void *ud, sd_bus_error *err)
{
	struct serve *s = ud;

	return sd_bus_message_append(reply, "as", 1, s->profile->service);
}

/* The adapter's own name, which the kernel puts in the scan response. */
static int get_adv_includes(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			    void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "as", 1, "local-name");
}

static const sd_bus_vtable adv_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Type", "s", get_adv_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ServiceUUIDs", "as", get_adv_uuids, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Includes", "as", get_adv_includes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("Release", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

/* --name: a name of its own instead of the adapter's. bluetoothd takes one or the other. */
static int get_adv_name(sd_bus *bus, const char *path, const char *iface, const char *prop, sd_bus_message *reply,
			void *ud, sd_bus_error *err)
{
	struct serve *s = ud;

	return sd_bus_message_append(reply, "s", s->name);
}

static int get_adv_no_includes(sd_bus *bus, const char *path, const char *iface, const char *prop,
			       sd_bus_message *reply, void *ud, sd_bus_error *err)
{
	return sd_bus_message_append(reply, "as", 0);
}

static const sd_bus_vtable adv_named_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Type", "s", get_adv_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ServiceUUIDs", "as", get_adv_uuids, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Includes", "as", get_adv_no_includes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("LocalName", "s", get_adv_name, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("Release", "", "", method_ok, 0),
	SD_BUS_VTABLE_END
};

/* A device connected: during a session, nobody else may. */
static int on_props_changed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	const char *path = sd_bus_message_get_path(m), *iface, *key;
	int connected = 0, b;

	if (s->pid <= 0 || !path || sd_bus_message_read(m, "s", &iface) < 0 || strcmp(iface, "org.bluez.Device1"))
		return 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return 0;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		if (sd_bus_message_read(m, "s", &key) >= 0 && !strcmp(key, "Connected") &&
		    sd_bus_message_read(m, "v", "b", &b) >= 0)
			connected = b;
		else
			sd_bus_message_skip(m, "v");
		sd_bus_message_exit_container(m);
	}
	if (connected)
		drop_if_central(s, path);
	return 0;
}

/* bluetoothd (re)started: its adapters come as InterfacesAdded, and it has forgotten our objects. */
static int on_name_owner(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct serve *s = ud;
	const char *name, *old, *new;

	if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0 || strcmp(name, "org.bluez"))
		return 0;
	s->n_adapters = 0;
	free(s->bluez_owner);
	s->bluez_owner = *new ? strdup(new) : NULL;
	logmsg(*new ? "bluetoothd started" : "bluetoothd stopped: waiting for it");
	if (*new)
		find_adapters(s);
	return 0;
}

static void serve_usage(FILE *f)
{
	fprintf(f,
		"usage: bleconsole serve [options] [-- command ...]\n"
		"\n"
		"A login console as a BLE Nordic UART Service, for paired devices: one session at a time.\n"
		"Pair with \"btconsole pairing\"; \"btconsole devices\" and \"btconsole passkey\" apply here too.\n"
		"\n"
		"  -i, --adapter ADAPTER only this adapter (hciN or its address; default: every adapter)\n"
		"      --insecure        accept any device, paired or not, and unencrypted links\n"
		"      --storage DIR     bluetoothd's state directory, to check bonds (default\n"
		"                        /var/lib/bluetooth)\n"
		"      --idle-timeout T  log a session out after T with no input (e.g. 15m; default: never)\n"
		"      --first-input-timeout T\n"
		"                        drop a connection that sends no key within T (default 30s; 0 = never)\n"
		"      --name NAME       advertise as NAME, not under the adapter's name (so that a\n"
		"                        client can tell this from the box's classic Bluetooth)\n"
		"      --psm N           the L2CAP channel bleconsole's own clients use instead of the\n"
		"                        service: several sessions at once (default 0x%02x; 0: none)\n"
		"      --no-winsize      don't ask the client's terminal for its size (for terminal apps\n"
		"                        that show the question as text)\n"
		"      --gap MS          at least MS between two packets of output (default %d)\n"
		"      --kmsg[=LEVEL]    put the kernel log (/dev/kmsg) on every console connection, at\n"
		"                        the login prompt and in sessions, like a serial console: LEVEL\n"
		"                        and more urgent (emerg ... debug or 0-7; default info). Only new\n"
		"                        messages, unless the client asks for the buffered log\n"
		"                        (bleconsole --dmesg). Any paired device sees it without logging in\n"
		"  command               run for each session on a pty, as for btconsole serve\n",
		BLE_DEFAULT_PSM, DEFAULT_GAP_MS);
}

int ble_serve(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "adapter", required_argument, NULL, 'i' },
		{ "insecure", no_argument, NULL, 'I' },
		{ "storage", required_argument, NULL, 's' },
		{ "name", required_argument, NULL, 'N' },
		{ "psm", required_argument, NULL, 'P' },
		{ "no-winsize", no_argument, NULL, 'W' },
		{ "idle-timeout", required_argument, NULL, 'T' },
		{ "first-input-timeout", required_argument, NULL, 'F' },
		{ "gap", required_argument, NULL, 'G' },
		{ "kmsg", optional_argument, NULL, 'K' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	struct serve s = { .storage = "/var/lib/bluetooth", .gap_ms = DEFAULT_GAP_MS, .in_fd = -1,
			   .psm = BLE_DEFAULT_PSM, .chan_fd = -1 };

	serving = &s;
	s.handle = load_handle();
	sigset_t sigs;
	int opt, sfd, r, stop = 0;

	while ((opt = getopt_long(argc, argv, "+i:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'i': s.want_adapter = optarg; break;
		case 'I': s.insecure = 1; break;
		case 's': s.storage = optarg; break;
		case 'N': s.name = optarg; break;
		case 'P':
			s.psm = strtoul(optarg, NULL, 0);
			if (s.psm && (s.psm < 0x80 || s.psm > 0xff)) {
				logmsg("--psm %s: 0x80 to 0xff, or 0 for no L2CAP channel", optarg);
				return 2;
			}
			break;
		case 'W': winsize_enabled = 0; break;
		case 'T':
			if ((idle_ms = parse_duration_ms(optarg)) < 0) {
				logmsg("--idle-timeout %s: give seconds, or a number with s, m or h", optarg);
				return 2;
			}
			break;
		case 'F':
			if ((first_input_ms = parse_duration_ms(optarg)) < 0) {
				logmsg("--first-input-timeout %s: give seconds, or a number with s, m or h", optarg);
				return 2;
			}
			break;
		case 'G':
			s.gap_ms = atoi(optarg);
			if (s.gap_ms < 0 || s.gap_ms > 1000) {
				logmsg("--gap %s: 0 to 1000 ms", optarg);
				return 2;
			}
			break;
		case 'K':
			kmsg_level = optarg ? kmsg_parse_level(optarg) : KMSG_DEFAULT_LEVEL;
			if (kmsg_level < 0) {
				logmsg("--kmsg=%s: a level (emerg, alert, crit, err, warn, notice, info, debug, 0-7)", optarg);
				return 2;
			}
			break;
		case 'h':
			serve_usage(stdout);
			return 0;
		default:
			serve_usage(stderr);
			return 2;
		}
	}
	if (optind < argc)
		s.command = argv + optind;
	else if (!(s.command = default_command())) {
		logmsg("no agetty, getty or login found: give the session command after --");
		return 1;
	}
	s.profile = ble_profile_named(BLE_SERVE_PROFILE);
	if (mg_running() || !have_bluetoothd())	/* minigatt's box: it offers the service while this runs */
		return mg_serve(argv + 1);

	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);

	r = sd_bus_open_system(&s.bus);
	if (r < 0) {	/* no D-Bus, so no bluetoothd: minigatt's box, before minigatt is up */
		logmsg("system bus: %s: minigatt's, then", strerror(-r));
		close(sfd);
		sigprocmask(SIG_UNBLOCK, &sigs, NULL);
		return mg_serve(argv + 1);
	}
	if (s.psm && (s.chan_fd = chan_listen(&s)) < 0)
		s.psm = 0;	/* and no characteristic that promises one */
	if (sd_bus_add_object_manager(s.bus, NULL, APP_PATH) < 0 ||
	    sd_bus_add_object_vtable(s.bus, NULL, SVC_PATH, "org.bluez.GattService1", service_vtable, &s) < 0 ||
	    sd_bus_add_object_vtable(s.bus, NULL, RX_PATH, "org.bluez.GattCharacteristic1", rx_vtable, &s) < 0 ||
	    sd_bus_add_object_vtable(s.bus, NULL, TX_PATH, "org.bluez.GattCharacteristic1", tx_vtable, &s) < 0 ||
	    (s.psm && sd_bus_add_object_vtable(s.bus, NULL, PSM_PATH, "org.bluez.GattCharacteristic1", psm_vtable, &s) < 0) ||
	    sd_bus_add_object_vtable(s.bus, NULL, ADV_PATH, "org.bluez.LEAdvertisement1",
				     s.name ? adv_named_vtable : adv_vtable, &s) < 0) {
		logmsg("D-Bus objects: failed");
		return 1;
	}
	sd_bus_match_signal(s.bus, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
			    on_iface_added, &s);
	sd_bus_match_signal(s.bus, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
			    on_iface_removed, &s);
	sd_bus_match_signal(s.bus, NULL, "org.bluez", NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
			    on_props_changed, &s);
	sd_bus_match_signal(s.bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			    "NameOwnerChanged", on_name_owner, &s);
	get_bluez_owner(&s);

	logmsg("bleconsole " VERSION ": %s%s, sessions run %s", s.profile->what,
	       s.insecure ? " (insecure)" : "", s.command[0]);
	if (s.psm)
		logmsg("L2CAP channel on PSM 0x%02x, for bleconsole's own clients", s.psm);
	find_adapters(&s);

	while (!stop) {
		struct pollfd fds[3] = {
			{ .fd = sd_bus_get_fd(s.bus) },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = s.chan_fd, .events = POLLIN },	/* poll() skips an fd of -1 */
		};
		uint64_t t;
		int timeout = -1;

		r = sd_bus_process(s.bus, NULL);
		if (r < 0) {
			logmsg("system bus: %s", strerror(-r));
			break;
		}
		if (r > 0)
			continue;
		if (sd_bus_get_timeout(s.bus, &t) >= 0 && t != UINT64_MAX) {
			struct timespec ts;
			uint64_t now;

			clock_gettime(CLOCK_MONOTONIC, &ts);
			now = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
			timeout = t <= now ? 0 : (t - now) / 1000 >= INT_MAX ? INT_MAX : (int)((t - now + 999) / 1000);
		}
		r = sd_bus_get_events(s.bus);
		fds[0].events = r > 0 ? r : POLLIN;
		if (poll(fds, 3, timeout) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}
		if (fds[2].revents)
			chan_accept(&s);
		if (fds[1].revents) {
			struct signalfd_siginfo si;

			if (read(sfd, &si, sizeof(si)) != sizeof(si))
				continue;
			if (si.ssi_signo == SIGCHLD) {
				reap(&s, 0, 0);
				chan_reap(&s);
			} else {
				logmsg("signal %d: stopping", si.ssi_signo);
				stop = 1;
			}
		}
	}

	if (s.pid > 0) {
		kill(s.pid, SIGTERM);
		reap(&s, 1, 0);
	}
	for (r = 0; r < s.n_chan; r++)
		kill(s.chan[r], SIGTERM);
	advertise_all(&s, 0);
	sd_bus_flush_close_unref(s.bus);	/* bluetoothd drops the service with our connection */
	return 0;
}
