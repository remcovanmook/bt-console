// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Scanning and names for the LE client, from bluetoothd over D-Bus: an LE scan needs privileges a
 * user doesn't have, and bluetoothd runs one for anyone. Where no bluetoothd runs, nearby.c scans.
 * The connection itself doesn't go through bluetoothd (gatt.c).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "ble.h"
#include "devices.h"
#include "nearby.h"
#include "sdbus.h"
#include "util.h"

#define MAX_ADAPTERS 8

struct found {
	struct ble_dev d;
	char adapter[64];
	int le;		/* has an address type: bluetoothd knows it as an LE device */
};

static int quiet;	/* ble_known: no bluetoothd is no error */

/* Is this adapter (object path, Address) the one -i asked for? */
static int adapter_wanted(const char *want, const char *path, const char *address)
{
	const char *base = strrchr(path, '/');

	if (!want)
		return 1;
	if (strncmp(want, "hci", 3))
		return !strcasecmp(address, want);
	return base && !strcmp(base + 1, want);
}

/* One object's Device1 properties. */
static int read_device(sd_bus_message *m, struct found *f)
{
	const char *key, *s;
	int b, r;
	int16_t rssi;

	if ((r = sd_bus_message_enter_container(m, 'a', "{sv}")) < 0)
		return r;
	while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
		if ((r = sd_bus_message_read(m, "s", &key)) < 0)
			return r;
		if (!strcmp(key, "Address") && sd_bus_message_read(m, "v", "s", &s) >= 0)
			snprintf(f->d.address, sizeof(f->d.address), "%s", s);
		else if (!strcmp(key, "AddressType") && sd_bus_message_read(m, "v", "s", &s) >= 0) {
			f->d.random = !strcmp(s, "random");
			f->le = 1;
		} else if (!strcmp(key, "Alias") && sd_bus_message_read(m, "v", "s", &s) >= 0) {
			/* what a device calls itself, from anyone in range: for a terminal, so cleaned */
			if (!f->d.name[0]) {
				snprintf(f->d.name, sizeof(f->d.name), "%s", s);
				text_clean(f->d.name);
			}
		} else if (!strcmp(key, "Name") && sd_bus_message_read(m, "v", "s", &s) >= 0) {
			snprintf(f->d.name, sizeof(f->d.name), "%s", s);
			text_clean(f->d.name);
		}
		else if (!strcmp(key, "Adapter") && sd_bus_message_read(m, "v", "o", &s) >= 0)
			snprintf(f->adapter, sizeof(f->adapter), "%s", s);
		else if (!strcmp(key, "Connected") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			f->d.connected = b;
		else if (!strcmp(key, "Paired") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			f->d.paired = b;
		else if (!strcmp(key, "RSSI") && sd_bus_message_read(m, "v", "n", &rssi) >= 0)
			f->d.rssi = rssi;
		else if (!strcmp(key, "UUIDs") && sd_bus_message_enter_container(m, 'v', "as") >= 0) {
			if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
				while (sd_bus_message_read(m, "s", &s) > 0)
					if (!f->d.profile)
						f->d.profile = ble_profile_for_service(s);
				sd_bus_message_exit_container(m);
			}
			sd_bus_message_exit_container(m);
		} else
			sd_bus_message_skip(m, "v");
		sd_bus_message_exit_container(m);
	}
	return sd_bus_message_exit_container(m);
}

/*
 * bluetoothd's objects: the devices into DEVS, and the wanted adapters' paths into ADAPTERS (if
 * not NULL). Number of devices, or -1.
 */
static int objects(sd_bus *bus, const char *want, struct found *devs, int max, char adapters[][64], int *n_adapters)
{
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	const char *path, *iface, *key, *s;
	int n = 0, r;

	r = sd_bus_call_method(bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
			       &e, &m, "");
	if (r < 0) {
		if (!quiet)
			fprintf(stderr, "btconsole: bluetoothd doesn't answer: %s\n", e.message ? e.message : strerror(-r));
		sd_bus_error_free(&e);
		return -1;
	}
	if (sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}") < 0)
		goto out;
	while (sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
		if (sd_bus_message_read(m, "o", &path) < 0 || sd_bus_message_enter_container(m, 'a', "{sa{sv}}") < 0)
			break;
		while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
			if (sd_bus_message_read(m, "s", &iface) < 0)
				break;
			if (!strcmp(iface, "org.bluez.Device1") && n < max) {
				memset(&devs[n], 0, sizeof(devs[n]));
				devs[n].d.random = -1;
				if (read_device(m, &devs[n]) >= 0 && devs[n].d.address[0])
					n++;
			} else if (!strcmp(iface, "org.bluez.Adapter1") && adapters &&
				   sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
				char address[18] = "";

				while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
					if (sd_bus_message_read(m, "s", &key) >= 0 && !strcmp(key, "Address") &&
					    sd_bus_message_read(m, "v", "s", &s) >= 0)
						snprintf(address, sizeof(address), "%s", s);
					else
						sd_bus_message_skip(m, "v");
					sd_bus_message_exit_container(m);
				}
				sd_bus_message_exit_container(m);
				if (*n_adapters < MAX_ADAPTERS && adapter_wanted(want, path, address))
					snprintf(adapters[(*n_adapters)++], 64, "%s", path);
			} else {
				sd_bus_message_skip(m, "a{sv}");
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
		sd_bus_message_exit_container(m);
	}
out:
	sd_bus_message_unref(m);
	return n;
}

static int on_adapter(const struct found *f, char adapters[][64], int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (!strcmp(f->adapter, adapters[i]))
			return 1;
	return 0;
}

/* Start (or stop) an LE discovery on each adapter; the number it started on. */
static int discovery(sd_bus *bus, char adapters[][64], int n, int start)
{
	int i, ok = 0;

	for (i = 0; i < n; i++) {
		sd_bus_error e = SD_BUS_ERROR_NULL;

		if (start)
			sd_bus_call_method(bus, "org.bluez", adapters[i], "org.bluez.Adapter1", "SetDiscoveryFilter",
					   NULL, NULL, "a{sv}", 1, "Transport", "s", "le");
		if (sd_bus_call_method(bus, "org.bluez", adapters[i], "org.bluez.Adapter1",
				       start ? "StartDiscovery" : "StopDiscovery", &e, NULL, "") >= 0)
			ok++;
		else if (start)
			fprintf(stderr, "btconsole: %s: no scan: %s\n", strrchr(adapters[i], '/') + 1,
				e.message ? e.message : "?");
		sd_bus_error_free(&e);
	}
	return ok;
}

static int open_bus(sd_bus **bus)
{
	int r = sd_bus_open_system(bus);

	if (r < 0)
		fprintf(stderr, "btconsole: system bus: %s\n", strerror(-r));
	return r;
}

static int by_rssi(const void *a, const void *b)
{
	return ((const struct ble_dev *)b)->rssi - ((const struct ble_dev *)a)->rssi;
}

/* ---- without bluetoothd (nearby.c) ---- */

struct heard {
	struct found *f;
	int n, max;
	const char *who;	/* ble_find: stop at this one */
	int hit;
};

static int match(const struct found *f, int n, const char *who);

static int on_heard(void *ud, const char *address, int random, int rssi, const uint8_t *data, size_t len)
{
	struct heard *h = ud;
	struct found *f;
	int i;

	for (i = 0; i < h->n && strcmp(h->f[i].d.address, address); i++)
		;
	if (i == h->max)
		return 0;
	f = &h->f[i];
	if (i == h->n) {
		memset(f, 0, sizeof(*f));
		snprintf(f->d.address, sizeof(f->d.address), "%s", address);
		f->le = 1;
		h->n++;
	}
	f->d.random = random;
	if (rssi != 127)	/* 127: not known */
		f->d.rssi = rssi;
	nearby_read(data, len, &f->d);
	if (!h->who || !f->d.name[0])
		return 0;
	h->hit = match(h->f, h->n, h->who);
	return h->hit != -1;
}

int ble_scan(const char *adapter, int seconds, int all, struct ble_dev *devs, int max)
{
	static struct found f[256];
	char adapters[MAX_ADAPTERS][64];
	int n_adapters = 0, n, i, out = 0;
	sd_bus *bus;

	if (no_bluetoothd()) {
		struct heard h = { .f = f, .max = 256 };
		char from[18];

		if (nearby_scan(adapter, seconds, on_heard, &h, from) < 0)
			return -1;
		for (i = 0; i < h.n && out < max; i++)
			if (all || f[i].d.profile)
				devs[out++] = f[i].d;
		qsort(devs, out, sizeof(devs[0]), by_rssi);
		return out;
	}
	if (open_bus(&bus) < 0)
		return -1;
	n = objects(bus, adapter, f, 256, adapters, &n_adapters);
	if (n >= 0 && !n_adapters)
		fprintf(stderr, "btconsole: no Bluetooth adapter%s%s\n", adapter ? " " : "", adapter ? adapter : "");
	if (n < 0 || !n_adapters || !discovery(bus, adapters, n_adapters, 1)) {
		sd_bus_unref(bus);
		return -1;
	}
	sleep(seconds);
	n_adapters = 0;
	n = objects(bus, adapter, f, 256, adapters, &n_adapters);
	discovery(bus, adapters, n_adapters, 0);
	sd_bus_flush_close_unref(bus);
	/* RSSI is only there for what this scan saw. */
	for (i = 0; i < n && out < max; i++)
		if (f[i].le && f[i].d.rssi && on_adapter(&f[i], adapters, n_adapters) && (all || f[i].d.profile))
			devs[out++] = f[i].d;
	qsort(devs, out, sizeof(devs[0]), by_rssi);
	return out;
}

/* Case-insensitive substring. */
static int contains(const char *hay, const char *needle)
{
	size_t n = strlen(needle);

	for (; *hay; hay++)
		if (!strncasecmp(hay, needle, n))
			return 1;
	return 0;
}

/* The LE device called WHO, or the only one with WHO (3+ characters) in its name: index, -1, -2. */
static int match(const struct found *f, int n, const char *who)
{
	int i, hit = -1, hits = 0;

	for (i = 0; i < n; i++)
		if (f[i].le && !strcasecmp(f[i].d.name, who))
			return i;
	if (strlen(who) < 3)
		return -1;
	for (i = 0; i < n; i++)
		if (f[i].le && contains(f[i].d.name, who) && (hit < 0 || strcmp(f[i].d.address, f[hit].d.address))) {
			hit = i;
			hits++;
		}
	if (hits > 1) {
		fprintf(stderr, "btconsole: \"%s\" matches several devices:", who);
		for (i = 0; i < n; i++)
			if (f[i].le && contains(f[i].d.name, who))
				fprintf(stderr, " \"%s\"", f[i].d.name);
		fprintf(stderr, "\n");
		return -2;
	}
	return hit;
}

int ble_find(const char *adapter, const char *who, int seconds, struct ble_dev *out)
{
	static struct found f[256];
	char adapters[MAX_ADAPTERS][64];
	int n_adapters = 0, n, i, hit, started;
	sd_bus *bus;

	if (no_bluetoothd()) {
		struct heard h = { .f = f, .max = 256, .who = who, .hit = -1 };
		char from[18];

		if (nearby_scan(adapter, seconds, on_heard, &h, from) < 0)
			return -2;
		if (h.hit < 0)
			return h.hit;
		*out = f[h.hit].d;
		snprintf(out->from, sizeof(out->from), "%s", from);
		return 0;
	}
	if (open_bus(&bus) < 0)
		return -2;
	/* What bluetoothd already knows, then what turns up in a scan: looked at twice a second. */
	n = objects(bus, adapter, f, 256, adapters, &n_adapters);
	hit = n < 0 ? -2 : match(f, n, who);
	if (hit == -1 && n_adapters) {
		started = discovery(bus, adapters, n_adapters, 1);
		for (i = 0; started && hit == -1 && i < seconds * 2; i++) {
			usleep(500000);
			n = objects(bus, adapter, f, 256, NULL, NULL);
			hit = n < 0 ? -2 : match(f, n, who);
		}
		discovery(bus, adapters, n_adapters, 0);
	}
	sd_bus_flush_close_unref(bus);
	if (hit < 0)
		return hit;
	*out = f[hit].d;
	return 0;
}

int ble_known(const char *address, struct ble_dev *out)
{
	static struct found f[256];
	sd_bus *bus;
	int n, i;

	if (no_bluetoothd() || sd_bus_open_system(&bus) < 0)	/* (asking an absent one could start it) */
		return -1;
	quiet = 1;
	n = objects(bus, NULL, f, 256, NULL, NULL);
	quiet = 0;
	sd_bus_flush_close_unref(bus);
	for (i = 0; i < n; i++)
		if (f[i].le && !strcasecmp(f[i].d.address, address)) {
			*out = f[i].d;
			return 0;
		}
	return -1;
}
