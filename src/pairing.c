// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole pairing: a pairing mode for headless boxes, opened by a long press of a button.
 *
 *   btconsole pairing --button DEVICE[:KEY] [options]   wait for a long press, open pairing mode
 *   btconsole pairing --now [options]                   open pairing mode once, then exit
 *   btconsole pairing --list-buttons                    show input devices and their keys
 *
 * Pairing mode makes the adapter discoverable and pairable for --window seconds, accepts the
 * first device that pairs ("just works": the box has no display or keyboard to confirm a
 * passkey), and closes again. It acts as bluetoothd's pairing agent (org.bluez.Agent1) only
 * while the mode is open; outside it, bluetoothd has no agent and refuses pairing.
 *
 * Paired devices are not marked trusted: btconsole doesn't need it, and trust would let them
 * use the box's other Bluetooth profiles (audio, input, ...) without asking.
 *
 * On a box without bluetoothd, the window is btconsole serve's pairing mode (its own backend),
 * asked for over its control socket: the same policy, without D-Bus or an agent. Built without
 * D-Bus (no HAVE_SDBUS), only that.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <getopt.h>
#include <limits.h>
#include <linux/input.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "bt.h"
#include "daemon.h"
#ifdef HAVE_SDBUS
#include "sdbus.h"
#else
typedef struct sd_bus sd_bus;
#endif

#define AGENT_PATH "/org/btconsole/agent"
/* BUS(with D-Bus, without): an expression for each build */
#ifdef HAVE_SDBUS
#define BUS(a, b)	(a)
#define HAVE_BLUETOOTHD	1
#else
#define BUS(a, b)	(b)
#define HAVE_BLUETOOTHD	0
#endif
#define MAX_ADAPTERS 8

/*
 * One poll() loop for the bus, the button and the signals, with the two timers as deadlines:
 * no sd-event, so this builds against basu as well as libsystemd.
 */
struct pairing {
	sd_bus *bus;
	int quit, exit_code;
	const char *adapter;		/* -i: hciN or an address; NULL: every adapter */
	char paths[MAX_ADAPTERS][64];	/* while open: the adapters it's open on, /org/bluez/hciN */
	int n_paths;
	unsigned window;		/* seconds */
	unsigned hold_ms;
	int once;
	int open;
	char *bluez_owner;		/* unique bus name of bluetoothd */
	uint64_t window_end, hold_end;	/* CLOCK_MONOTONIC µs; 0: not running */
	int button_fd, key;		/* key -1: any key on the device */
	int mgmt_fd;			/* the kernel's management socket, to see pairings fail; or -1 */
	int mg_fd;			/* while open under btconsole serve: its control connection; or -1 */
	int mg_closed;			/* and btconsole serve closed it itself */
	char led[PATH_MAX];		/* /sys/class/leds/NAME, or "" */
	char led_trigger[64];
	char led_brightness[16];
};

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void quit(struct pairing *p, int code)
{
	p->quit = 1;
	p->exit_code = code;
}

static void plog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("pairing: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---- LED feedback (sysfs) ---- */

static int sysfs_write(const char *dir, const char *file, const char *val)
{
	char path[PATH_MAX + 32];
	int fd, r;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	r = write(fd, val, strlen(val)) < 0 ? -1 : 0;
	close(fd);
	return r;
}

static void sysfs_read(const char *dir, const char *file, char *buf, size_t len)
{
	char path[PATH_MAX + 32];
	ssize_t n;
	int fd;

	buf[0] = 0;
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, buf, len - 1);
	close(fd);
	buf[n > 0 ? n : 0] = 0;
}

static void led_blink(struct pairing *p)
{
	char triggers[4096], *s, *e;

	if (!p->led[0])
		return;
	/* Remember the active trigger ("[name]") and brightness, to restore them afterwards. */
	sysfs_read(p->led, "trigger", triggers, sizeof(triggers));
	s = strchr(triggers, '[');
	e = s ? strchr(s, ']') : NULL;
	if (s && e && (size_t)(e - s - 1) < sizeof(p->led_trigger))
		snprintf(p->led_trigger, sizeof(p->led_trigger), "%.*s", (int)(e - s - 1), s + 1);
	else
		strcpy(p->led_trigger, "none");
	sysfs_read(p->led, "brightness", p->led_brightness, sizeof(p->led_brightness));

	if (sysfs_write(p->led, "trigger", "timer") < 0) {
		plog("LED %s: %s", p->led, strerror(errno));
		return;
	}
	sysfs_write(p->led, "delay_on", "150");
	sysfs_write(p->led, "delay_off", "150");
}

static void led_restore(struct pairing *p)
{
	if (!p->led[0] || !p->led_trigger[0])
		return;
	sysfs_write(p->led, "trigger", p->led_trigger);
	if (!strcmp(p->led_trigger, "none") && p->led_brightness[0])
		sysfs_write(p->led, "brightness", p->led_brightness);
}

#ifdef HAVE_SDBUS
/* ---- the agent ---- */

static int from_bluez(struct pairing *p, sd_bus_message *m)
{
	const char *sender = sd_bus_message_get_sender(m);

	return sender && p->bluez_owner && !strcmp(sender, p->bluez_owner);
}

static int agent_accept(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct pairing *p = ud;
	const char *dev = "?";

	sd_bus_message_read(m, "o", &dev);
	if (!from_bluez(p, m) || !p->open) {
		plog("%s for %s refused: pairing mode is closed", sd_bus_message_get_member(m), dev);
		return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "pairing mode is closed");
	}
	plog("%s for %s: accepted", sd_bus_message_get_member(m), dev);
	return sd_bus_reply_method_return(m, "");
}

static int agent_reject(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	const char *dev = "?";

	sd_bus_message_read(m, "o", &dev);
	plog("%s for %s refused", sd_bus_message_get_member(m), dev);
	return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "not supported");
}

static int agent_ok(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable agent_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Release", "", "", agent_ok, 0),
	/* legacy PIN and passkey entry need input we don't have */
	SD_BUS_METHOD("RequestPinCode", "o", "s", agent_reject, 0),
	SD_BUS_METHOD("RequestPasskey", "o", "u", agent_reject, 0),
	SD_BUS_METHOD("DisplayPinCode", "os", "", agent_ok, 0),
	SD_BUS_METHOD("DisplayPasskey", "ouq", "", agent_ok, 0),
	/* "just works" pairing: the only kind a box without display or keyboard can do */
	SD_BUS_METHOD("RequestConfirmation", "ou", "", agent_accept, 0),
	SD_BUS_METHOD("RequestAuthorization", "o", "", agent_accept, 0),
	/* other profiles (audio, input, ...) from untrusted devices: no */
	SD_BUS_METHOD("AuthorizeService", "os", "", agent_reject, 0),
	SD_BUS_METHOD("Cancel", "", "", agent_ok, 0),
	SD_BUS_VTABLE_END
};

/* ---- pairing mode ---- */

static int bluez_call(struct pairing *p, const char *path, const char *iface, const char *method,
		      const char *types, ...)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL, *reply = NULL;
	va_list ap;
	int r;

	r = sd_bus_message_new_method_call(p->bus, &m, "org.bluez", path, iface, method);
	if (r >= 0 && types) {
		va_start(ap, types);
		r = sd_bus_message_appendv(m, types, ap);
		va_end(ap);
	}
	if (r >= 0)
		r = sd_bus_call(p->bus, m, 0, &e, &reply);
	if (r < 0)
		plog("%s.%s: %s", iface, method, e.message ? e.message : strerror(-r));
	sd_bus_error_free(&e);
	sd_bus_message_unref(m);
	sd_bus_message_unref(reply);
	return r;
}

static int set_prop(struct pairing *p, const char *path, const char *name, const char *type, ...)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL, *reply = NULL;
	va_list ap;
	int r;

	r = sd_bus_message_new_method_call(p->bus, &m, "org.bluez", path,
					   "org.freedesktop.DBus.Properties", "Set");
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
		r = sd_bus_call(p->bus, m, 0, &e, &reply);
	if (r < 0)
		plog("%s %s: %s", path, name, e.message ? e.message : strerror(-r));
	sd_bus_error_free(&e);
	sd_bus_message_unref(m);
	sd_bus_message_unref(reply);
	return r;
}

/* Is this BlueZ adapter (object path, Address) the one -i asked for? */
static int adapter_wanted(const struct pairing *p, const char *path, const char *address)
{
	const char *base = strrchr(path, '/');

	if (!p->adapter)
		return 1;
	if (strncmp(p->adapter, "hci", 3))
		return !strcasecmp(address, p->adapter);	/* an address, with colons */
	return base && !strcmp(base + 1, p->adapter);
}

/*
 * The adapters to open pairing mode on, looked up now rather than at startup: adapters come and
 * go (a USB dongle), and hciN numbers change. Count.
 */
static int find_adapters(struct pairing *p)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	const char *path, *iface, *key, *s;
	int r;

	p->n_paths = 0;
	r = sd_bus_call_method(p->bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
			       "GetManagedObjects", &e, &m, "");
	if (r < 0) {
		plog("GetManagedObjects: %s", e.message ? e.message : strerror(-r));
		goto out;
	}
	if (sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}") < 0)
		goto out;
	while (sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
		char address[18] = "";
		int is_adapter = 0;

		if (sd_bus_message_read(m, "o", &path) < 0 ||
		    sd_bus_message_enter_container(m, 'a', "{sa{sv}}") < 0)
			break;
		while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
			if (sd_bus_message_read(m, "s", &iface) < 0)
				break;
			if (strcmp(iface, "org.bluez.Adapter1")) {
				sd_bus_message_skip(m, "a{sv}");
			} else if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
				is_adapter = 1;
				while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
					if (sd_bus_message_read(m, "s", &key) >= 0 && !strcmp(key, "Address") &&
					    sd_bus_message_read(m, "v", "s", &s) >= 0)
						snprintf(address, sizeof(address), "%s", s);
					else
						sd_bus_message_skip(m, "v");
					sd_bus_message_exit_container(m);
				}
				sd_bus_message_exit_container(m);
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
		sd_bus_message_exit_container(m);
		if (is_adapter && p->n_paths < MAX_ADAPTERS && adapter_wanted(p, path, address))
			snprintf(p->paths[p->n_paths++], sizeof(p->paths[0]), "%s", path);
	}
out:
	sd_bus_error_free(&e);
	sd_bus_message_unref(m);
	return p->n_paths;
}
#endif

static void close_window(struct pairing *p, const char *why)
{
	int i;

	if (!p->open)
		return;
	p->open = 0;
	if (p->mg_fd >= 0) {
		close(p->mg_fd);
		p->mg_fd = -1;
		if (!p->mg_closed) {	/* closing the connection leaves it open: close it */
			char why2[160];
			int fd = control_request(NULL, "pair stop\n", why2, sizeof(why2));

			if (fd >= 0)
				close(fd);
		}
		goto closed;
	}
#ifdef HAVE_SDBUS
	for (i = 0; i < p->n_paths; i++) {
		set_prop(p, p->paths[i], "Discoverable", "b", 0);
		set_prop(p, p->paths[i], "Pairable", "b", 0);
	}
	bluez_call(p, "/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", "o", AGENT_PATH);
#else
	(void)i;
#endif
closed:
	p->window_end = 0;
	led_restore(p);
	plog("closed (%s)", why);
	if (p->once)
		quit(p, 0);
}

static void open_window(struct pairing *p)
{
#ifdef HAVE_SDBUS
	sd_bus_message *reply = NULL;
	const char *owner;
	int i, n;
#endif

	if (p->open)
		return;
	if (control_own_backend()) {
		char line[32], answer[160] = "";

		snprintf(line, sizeof(line), "pair %u\n", p->window);
		p->mg_fd = control_request(NULL, line, answer, sizeof(answer));
		p->mg_closed = 0;
		if (p->mg_fd < 0 || control_read_line(p->mg_fd, answer, sizeof(answer)) <= 0 || strncmp(answer, "open", 4)) {
			plog("btconsole serve: %s", answer[0] ? answer : "no answer");
			if (p->mg_fd >= 0)
				close(p->mg_fd);
			p->mg_fd = -1;
			if (p->once)
				quit(p, 1);
			return;
		}
		p->open = 1;
		p->window_end = now_us() + (uint64_t)p->window * 1000000;
		led_blink(p);
		plog("open (btconsole serve) for %us: pair from the other device now", p->window);
		return;
	}
	if (!p->bus) {
		plog(HAVE_BLUETOOTHD ? "neither bluetoothd nor btconsole serve is running" : "btconsole serve isn't running");
		if (p->once)
			quit(p, 1);
		return;
	}
#ifdef HAVE_SDBUS
	free(p->bluez_owner);
	p->bluez_owner = NULL;
	/* bluetoothd's unique bus name: agent calls from anyone else are refused */
	if (sd_bus_call_method(p->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			       "GetNameOwner", NULL, &reply, "s", "org.bluez") >= 0 &&
	    sd_bus_message_read(reply, "s", &owner) >= 0)
		p->bluez_owner = strdup(owner);
	sd_bus_message_unref(reply);
	if (!p->bluez_owner) {
		plog("bluetoothd isn't running");
		if (p->once)
			quit(p, 1);
		return;
	}
	if (!find_adapters(p)) {
		if (p->adapter)
			plog("no adapter %s", p->adapter);
		else
			plog("no Bluetooth adapter");
		if (p->once)
			quit(p, 1);
		return;
	}

	if (bluez_call(p, "/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", "os",
		       AGENT_PATH, "NoInputNoOutput") < 0) {
		if (p->once)
			quit(p, 1);
		return;
	}
	bluez_call(p, "/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent", "o", AGENT_PATH);
	p->open = 1;
	/* Keep the adapters that take it; one that refuses is closed again and dropped. */
	for (i = n = 0; i < p->n_paths; i++) {
		const char *path = p->paths[i];

		set_prop(p, path, "PairableTimeout", "u", p->window);
		set_prop(p, path, "DiscoverableTimeout", "u", p->window);
		if (set_prop(p, path, "Pairable", "b", 1) < 0 || set_prop(p, path, "Discoverable", "b", 1) < 0) {
			set_prop(p, path, "Discoverable", "b", 0);
			set_prop(p, path, "Pairable", "b", 0);
			continue;
		}
		if (n != i)
			memcpy(p->paths[n], path, sizeof(p->paths[0]));
		n++;
	}
	p->n_paths = n;
	if (!n) {
		close_window(p, "adapter refused");
		if (p->once)
			quit(p, 1);
		return;
	}
	p->window_end = now_us() + (uint64_t)p->window * 1000000;
	led_blink(p);
	for (i = 0; i < n; i++)
		plog("open on %s for %us: pair from the other device now", p->paths[i] + strlen("/org/bluez/"),
		     p->window);
#endif
}

#ifdef HAVE_SDBUS
/* Is PATH a device under one of the adapters pairing mode is open on? */
static int under_open_adapter(const struct pairing *p, const char *path)
{
	size_t len;
	int i;

	for (i = 0; i < p->n_paths; i++) {
		len = strlen(p->paths[i]);
		if (!strncmp(path, p->paths[i], len) && !strncmp(path + len, "/dev_", 5))
			return 1;
	}
	return 0;
}

/* A device's Paired (or Bonded) property turned true while the window is open: done. */
static int on_props_changed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	struct pairing *p = ud;
	const char *path = sd_bus_message_get_path(m), *iface, *key;
	int paired = 0, v;

	if (!p->open || !path || !under_open_adapter(p, path))
		return 0;
	if (sd_bus_message_read(m, "s", &iface) < 0 || strcmp(iface, "org.bluez.Device1"))
		return 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return 0;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		if ((!strcmp(key, "Paired") || !strcmp(key, "Bonded")) &&
		    sd_bus_message_read(m, "v", "b", &v) >= 0) {
			paired |= v;
		} else {
			sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m);
	}
	if (paired) {
		char *alias = NULL;

		sd_bus_get_property_string(p->bus, "org.bluez", path, "org.bluez.Device1", "Alias",
					   NULL, &alias);
		plog("paired with %s (%s)", alias ? alias : "?", strstr(path, "/dev_") + 5);
		free(alias);
		close_window(p, "device paired");
	}
	return 0;
}

/* ---- pairings that fail ---- */

#define MGMT_EV_AUTH_FAILED	0x0011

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

/*
 * bluetoothd refuses, without asking the agent, to pair with a device it has keys for
 * (JustWorksRepairing = never in main.conf, the default). That is what happens when a device
 * forgot this box and comes to pair again, and nothing would say so.
 */
static void on_mgmt(struct pairing *p)
{
	uint8_t buf[512];
	ssize_t n;

	while ((n = read(p->mgmt_fd, buf, sizeof(buf))) >= 6) {
		unsigned ev = buf[0] | buf[1] << 8, index = buf[2] | buf[3] << 8;
		const uint8_t *a = buf + 6;
		char path[96], addr[18];
		int paired = 0;

		if (ev != MGMT_EV_AUTH_FAILED || n < 6 + 8 || !p->open || !p->bus || p->mg_fd >= 0)
			continue;	/* under btconsole serve, it says so itself (on_minigatt) */
		snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
		snprintf(path, sizeof(path), "/org/bluez/hci%u/dev_%02X_%02X_%02X_%02X_%02X_%02X", index,
			 a[5], a[4], a[3], a[2], a[1], a[0]);
		if (!under_open_adapter(p, path))
			continue;
		sd_bus_get_property_trivial(p->bus, "org.bluez", path, "org.bluez.Device1", "Paired", NULL, 'b', &paired);
		if (paired)
			plog("%s tried to pair, but is paired here already, and bluetoothd doesn't pair again: "
			     "\"btconsole devices remove %s\" first, then pair", addr, addr);
		else
			plog("%s: pairing failed (status 0x%02x)", addr, a[7]);
	}
}
#endif

/* What btconsole serve says while its pairing mode is open. */
static void on_minigatt(struct pairing *p)
{
	char line[64];
	int n = control_read_line(p->mg_fd, line, sizeof(line));

	if (n > 0 && (!strncmp(line, "paired ", 7) || !strncmp(line, "closed", 6)))
		p->mg_closed = 1;
	if (n > 0 && !strncmp(line, "refused ", 8)) {
		plog("%s tried to pair, but is paired here already, and isn't paired again: "
		     "\"btconsole devices remove %s\" first, then pair", line + 8, line + 8);
	} else if (n > 0 && !strncmp(line, "paired ", 7)) {
		plog("paired with %s", line + 7);
		close_window(p, "device paired");
	} else if (n > 0 && !strncmp(line, "closed", 6)) {
		close_window(p, line[6] ? line + 7 : "closed");
	} else if (n <= 0) {
		p->mg_closed = 1;
		close_window(p, "btconsole serve went away");
	}
}

/* ---- the button ---- */

static void on_button(struct pairing *p, int fd)
{
	struct input_event ie[16];
	ssize_t n;
	size_t i;

	n = read(fd, ie, sizeof(ie));
	if (n < 0 && errno == EAGAIN)
		return;
	if (n <= 0) {
		plog("button device: %s", n < 0 ? strerror(errno) : "gone");
		quit(p, 1);
		return;
	}
	for (i = 0; i < n / sizeof(ie[0]); i++) {
		if (ie[i].type != EV_KEY || (p->key >= 0 && ie[i].code != p->key))
			continue;
		if (ie[i].value == 1 && !p->hold_end)
			p->hold_end = now_us() + (uint64_t)p->hold_ms * 1000;
		else if (ie[i].value == 0)
			p->hold_end = 0;
	}
}

static void run(struct pairing *p, int sfd)
{
	while (!p->quit) {
		struct pollfd fds[5] = {
			{ .fd = BUS(p->bus ? sd_bus_get_fd(p->bus) : -1, -1) },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = p->button_fd, .events = POLLIN },	/* poll() skips an fd of -1 */
			{ .fd = p->mgmt_fd, .events = POLLIN },
			{ .fd = p->mg_fd, .events = POLLIN },
		};
		uint64_t now, until = UINT64_MAX, t;
		int r, timeout;

		/* Handle everything the bus has queued first; poll only when it's idle. */
		r = BUS(p->bus ? sd_bus_process(p->bus, NULL) : 0, 0);
		if (r < 0) {
			plog("system bus: %s", strerror(-r));
			quit(p, 1);
			break;
		}
		if (r > 0)
			continue;

		now = now_us();
		if (p->window_end && now >= p->window_end)
			close_window(p, "timeout");
		if (p->hold_end && now >= p->hold_end) {
			p->hold_end = 0;
			plog("button held for %u ms", p->hold_ms);
			open_window(p);
		}
		if (p->quit)
			break;

		if (p->window_end)
			until = p->window_end;
		if (p->hold_end && p->hold_end < until)
			until = p->hold_end;
		if (BUS(p->bus && sd_bus_get_timeout(p->bus, &t) >= 0, (t = 0)) && t < until)
			until = t;	/* absolute, CLOCK_MONOTONIC */
		if (until == UINT64_MAX)
			timeout = -1;
		else if (until <= now)
			timeout = 0;
		else
			timeout = (until - now) / 1000 >= INT_MAX ? INT_MAX : (int)((until - now + 999) / 1000);
		r = BUS(p->bus ? sd_bus_get_events(p->bus) : 0, 0);
		fds[0].events = r > 0 ? r : POLLIN;
		fds[4].fd = p->mg_fd;
		if (poll(fds, 5, timeout) < 0) {
			if (errno != EINTR) {
				plog("poll: %s", strerror(errno));
				quit(p, 1);
			}
			continue;
		}
#ifdef HAVE_SDBUS
		if (p->mgmt_fd >= 0 && fds[3].revents)
			on_mgmt(p);
#endif
		if (p->mg_fd >= 0 && fds[4].fd == p->mg_fd && fds[4].revents)
			on_minigatt(p);
		if (fds[1].revents) {
			struct signalfd_siginfo si;

			if (read(sfd, &si, sizeof(si)) == sizeof(si))
				quit(p, 0);
		}
		if (p->button_fd >= 0 && fds[2].revents)
			on_button(p, p->button_fd);
	}
}

static const struct {
	const char *name;
	int code;
} key_names[] = {
	{ "KEY_POWER", KEY_POWER }, { "KEY_RESTART", KEY_RESTART }, { "KEY_WPS_BUTTON", KEY_WPS_BUTTON },
	{ "KEY_PROG1", KEY_PROG1 }, { "KEY_PROG2", KEY_PROG2 }, { "KEY_CONFIG", KEY_CONFIG },
	{ "KEY_SETUP", KEY_SETUP }, { "KEY_CONNECT", KEY_CONNECT }, { "KEY_BLUETOOTH", KEY_BLUETOOTH },
	{ "KEY_VENDOR", KEY_VENDOR }, { "KEY_BACK", KEY_BACK }, { "KEY_ESC", KEY_ESC },
	{ "BTN_0", BTN_0 }, { "BTN_1", BTN_1 }, { "BTN_2", BTN_2 }, { "BTN_3", BTN_3 },
	{ NULL, 0 }
};

static const char *key_name(int code)
{
	int i;

	for (i = 0; key_names[i].name; i++)
		if (key_names[i].code == code)
			return key_names[i].name;
	return NULL;
}

static int parse_key(const char *s)
{
	char *end;
	long v;
	int i;

	for (i = 0; key_names[i].name; i++)
		if (!strcasecmp(s, key_names[i].name))
			return key_names[i].code;
	v = strtol(s, &end, 0);
	return (*s && !*end && v >= 0 && v <= KEY_MAX) ? (int)v : -2;
}

#define BITS_LONG (sizeof(long) * 8)
#define TEST_BIT(bit, arr) ((arr[(bit) / BITS_LONG] >> ((bit) % BITS_LONG)) & 1)

static int open_button(const char *dev, int grab)
{
	struct input_id id;
	int fd;

	fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		plog("%s: %s", dev, strerror(errno));
		return -1;
	}
	/* A key that arrives over Bluetooth (an AVRCP remote, a keyboard) is not a physical press. */
	if (ioctl(fd, EVIOCGID, &id) == 0 && (id.bustype == BUS_BLUETOOTH || id.bustype == BUS_VIRTUAL)) {
		plog("%s is a %s input device; use a physical button", dev,
		     id.bustype == BUS_BLUETOOTH ? "Bluetooth" : "virtual");
		close(fd);
		return -1;
	}
	if (grab && ioctl(fd, EVIOCGRAB, 1) < 0)
		plog("%s: exclusive access failed (%s); other programs still see the button",
		     dev, strerror(errno));
	return fd;
}

static int list_buttons(void)
{
	const char *dir = "/dev/input/by-path";
	struct dirent *d;
	DIR *dp = opendir(dir);

	if (!dp) {
		dp = opendir(dir = "/dev/input");
		if (!dp) {
			perror("/dev/input");
			return 1;
		}
	}
	while ((d = readdir(dp))) {
		unsigned long keys[KEY_MAX / BITS_LONG + 1];
		char path[PATH_MAX], name[128] = "?";
		struct input_id id;
		int fd, k, shown = 0;

		if (d->d_name[0] == '.' || (strcmp(dir, "/dev/input") == 0 && strncmp(d->d_name, "event", 5)))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, d->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGNAME(sizeof(name)), name);
		memset(keys, 0, sizeof(keys));
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
		if (ioctl(fd, EVIOCGID, &id) < 0)
			id.bustype = 0;
		printf("%s  (%s%s)\n", path, name, id.bustype == BUS_BLUETOOTH ? ", Bluetooth: not usable" : "");
		for (k = 0; k < KEY_MAX && shown < 12; k++) {
			if (!TEST_BIT(k, keys))
				continue;
			printf("    key %d%s%s\n", k, key_name(k) ? " " : "", key_name(k) ? key_name(k) : "");
			shown++;
		}
		close(fd);
	}
	closedir(dp);
	return 0;
}

static void pairing_usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole pairing --button DEVICE[:KEY] [options]\n"
		"       btconsole pairing --now [options]\n"
		"       btconsole pairing --list-buttons\n"
		"\n"
		"  -b, --button DEV[:KEY]  input device (e.g. /dev/input/by-path/platform-gpio-keys-event)\n"
		"                          and key (name or number; default: any key on that device)\n"
		"      --hold SECONDS      how long to hold the button (default 3)\n"
		"      --no-grab           don't take exclusive access to the button device\n"
		"      --now               open pairing mode now, once, and exit\n"
		"  -w, --window SECONDS    how long pairing mode stays open (default 120)\n"
		"  -l, --led NAME          blink /sys/class/leds/NAME while open\n"
		"  -i, --adapter ADAPTER   only this adapter, hciN or its address (default: every\n"
		"                          adapter there is when pairing mode opens)\n"
		"      --list-buttons      show input devices and their keys\n");
}

int pairing_main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "button", required_argument, NULL, 'b' },
		{ "hold", required_argument, NULL, 'H' },
		{ "no-grab", no_argument, NULL, 'G' },
		{ "now", no_argument, NULL, 'N' },
		{ "window", required_argument, NULL, 'w' },
		{ "led", required_argument, NULL, 'l' },
		{ "adapter", required_argument, NULL, 'i' },
		{ "list-buttons", no_argument, NULL, 'L' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	struct pairing p = { .window = 120, .hold_ms = 3000, .button_fd = -1, .key = -1, .mgmt_fd = -1, .mg_fd = -1 };
	char adapter[18] = "", *button = NULL, *colon = NULL, keydesc[32] = "", *end;
	int grab = 1, opt, r, sfd, i;
	sigset_t sigs;

	while ((opt = getopt_long(argc, argv, "b:w:l:i:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'b':
			button = optarg;
			break;
		case 'H':
			p.hold_ms = (unsigned)(atof(optarg) * 1000);
			break;
		case 'G':
			grab = 0;
			break;
		case 'N':
			p.once = 1;
			break;
		case 'w':
			p.window = atoi(optarg);
			break;
		case 'l':
			snprintf(p.led, sizeof(p.led), "/sys/class/leds/%s", optarg);
			break;
		case 'i':
			/* hciN, or an address (colons or dashes; kept with colons, as BlueZ has it) */
			if (!strncmp(optarg, "hci", 3) && strlen(optarg) < sizeof(adapter)) {
				strtoul(optarg + 3, &end, 10);
				if (end == optarg + 3 || *end)
					goto bad_adapter;
				strcpy(adapter, optarg);
				break;
			}
			if (strlen(optarg) != 17)
				goto bad_adapter;
			for (i = 0; i < 17; i++) {
				if (i % 3 == 2 ? (optarg[i] != ':' && optarg[i] != '-') : !isxdigit((unsigned char)optarg[i]))
					goto bad_adapter;
				adapter[i] = i % 3 == 2 ? ':' : toupper((unsigned char)optarg[i]);
			}
			adapter[17] = 0;
			break;
		bad_adapter:
			plog("--adapter %s: not hciN or an address", optarg);
			return 2;
		case 'L':
			return list_buttons();
		case 'h':
			pairing_usage(stdout);
			return 0;
		default:
			pairing_usage(stderr);
			return 2;
		}
	}
	if ((!button && !p.once) || p.window < 10 || p.window > 3600) {
		pairing_usage(stderr);
		return 2;
	}
	p.adapter = adapter[0] ? adapter : NULL;
	if (p.led[0] && access(p.led, W_OK) < 0) {
		plog("LED %s: %s", p.led, strerror(errno));
		p.led[0] = 0;
	}

	if (button && !p.once) {
		/* DEVICE[:KEY]; by-path names can contain colons themselves, so only split off a
		 * suffix that is a key, or that isn't part of an existing path. */
		colon = strrchr(button, ':');
		if (colon && (parse_key(colon + 1) >= 0 || access(button, F_OK) < 0)) {
			p.key = parse_key(colon + 1);
			if (p.key < 0) {
				plog("unknown key %s (use a number; see --list-buttons)", colon + 1);
				return 2;
			}
			*colon = 0;
		}
		p.button_fd = open_button(button, grab);
		if (p.button_fd < 0)
			return 1;
	}

	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);

	/* without a system bus there is no bluetoothd either: btconsole serve, then, or nothing */
	r = BUS(sd_bus_open_system(&p.bus), -ENOSYS);
	if (r < 0 && !control_own_backend()) {
		plog(HAVE_BLUETOOTHD ? "system bus: %s" : "btconsole serve isn't running%.0s", strerror(-r));
		return 1;
	}
	if (r < 0) {
		p.bus = NULL;
	}
#ifdef HAVE_SDBUS
	else {
		sd_bus_add_object_vtable(p.bus, NULL, AGENT_PATH, "org.bluez.Agent1", agent_vtable, &p);
		sd_bus_match_signal(p.bus, NULL, "org.bluez", NULL, "org.freedesktop.DBus.Properties",
				    "PropertiesChanged", on_props_changed, &p);
	}
#endif
	if (p.button_fd >= 0) {
		if (p.key >= 0)
			snprintf(keydesc, sizeof(keydesc), " key %s",
				 key_name(p.key) ? key_name(p.key) : colon + 1);
		plog("hold %s%s for %.1f s to open pairing mode", button, keydesc, p.hold_ms / 1000.0);
	}
	if (p.once)
		open_window(&p);

#ifdef HAVE_SDBUS
	p.mgmt_fd = mgmt_open();	/* without it: no hints, that is all */
#endif
	run(&p, sfd);
	close_window(&p, "stopping");
#ifdef HAVE_SDBUS
	if (p.bus)
		sd_bus_flush_close_unref(p.bus);
#endif
	return p.exit_code;
}
