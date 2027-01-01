// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Paired devices, by name instead of by address (bluetoothd over D-Bus).
 *
 * Server side:
 *   btconsole devices                      list paired devices: who has console access, who's trusted
 *   btconsole devices untrust WHO...|--all take away trust (other profiles without asking)
 *   btconsole devices remove [--yes] WHO...  delete the bond: no more console access
 *   btconsole devices enrol WHO...         enrol without the passkey (enrol.c)
 *   btconsole devices allow WHO... [--users LIST] [--key] [--sc] [--mitm] [--nopasswd] [--noconsole]
 *                                  [--forward PORTS] [--command CMD]
 *   btconsole devices deny WHO...          the access list (access.c): who gets which console
 *   btconsole devices unlist WHO...
 * WHO is a number from the list, a name or a unique part of one, or an address. man/btconsole-devices.8
 * documents them.
 *
 * Client side: dbus_find_paired() resolves a name to an address from this machine's paired devices,
 * and dbus_paired_adapters() says which local adapter(s) hold the pairing, to connect from.
 *
 * On a box without bluetoothd, the devices are read from the files btconsole serve keeps there
 * as bluetoothd does (/var/lib/bluetooth/<adapter>/<device>/info), and btconsole serve removes
 * them, over its control socket: also without a system bus.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "sdbus.h"

#include "access.h"
#include "bt.h"
#include "devices.h"
#include "enrol.h"
#include "linkkey.h"
#include "util.h"

#define MAX_DEVICES 64

struct bt_device {
	char path[128];
	char adapter[64];
	char address[18];
	char name[128];
	int paired, bonded, trusted, connected;	/* -1: unknown */
};

static int read_props(sd_bus_message *m, struct bt_device *d)
{
	const char *key, *s;
	int b, r;

	r = sd_bus_message_enter_container(m, 'a', "{sv}");
	if (r < 0)
		return r;
	while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
		if ((r = sd_bus_message_read(m, "s", &key)) < 0)
			return r;
		if (!strcmp(key, "Address") && sd_bus_message_read(m, "v", "s", &s) >= 0)
			snprintf(d->address, sizeof(d->address), "%s", s);
		else if (!strcmp(key, "Alias") && sd_bus_message_read(m, "v", "s", &s) >= 0)
			snprintf(d->name, sizeof(d->name), "%s", s), text_clean(d->name);	/* the device chose it */
		else if (!strcmp(key, "Adapter") && sd_bus_message_read(m, "v", "o", &s) >= 0)
			snprintf(d->adapter, sizeof(d->adapter), "%s", s);
		else if (!strcmp(key, "Paired") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			d->paired = b;
		else if (!strcmp(key, "Bonded") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			d->bonded = b;
		else if (!strcmp(key, "Trusted") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			d->trusted = b;
		else if (!strcmp(key, "Connected") && sd_bus_message_read(m, "v", "b", &b) >= 0)
			d->connected = b;
		else if ((r = sd_bus_message_skip(m, "v")) < 0)
			return r;
		sd_bus_message_exit_container(m);
	}
	return sd_bus_message_exit_container(m);
}

static int by_name(const void *a, const void *b)
{
	const struct bt_device *x = a, *y = b;
	int c = strcasecmp(x->name, y->name);

	return c ? c : strcmp(x->address, y->address);
}

#ifndef BT_STORAGE
#define BT_STORAGE	"/var/lib/bluetooth"
#endif
#define SHARE_STORAGE	"/var/lib/btshare"
#define NAMES_DIR	"/var/lib/btconsole/names"

/* One value of a device's info file, as btconsole serve and bluetoothd keep it; 0 or -1. */
static int info_value(const char *path, const char *group, const char *key, char *out, size_t len)
{
	char line[1024], sect[64] = "";
	size_t kl = strlen(key);
	int found = -1;
	FILE *f = fopen(path, "re");

	if (!f)
		return -1;
	while (found < 0 && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0] == '[')
			sscanf(line, "[%63[^]]", sect);
		else if (!strcmp(sect, group) && !strncmp(line, key, kl) && line[kl] == '=') {
			snprintf(out, len, "%s", line + kl + 1);
			found = 0;
		}
	}
	fclose(f);
	return found;
}

/*
 * Without bluetoothd: the devices in the files with a key, from every adapter's directory or the one
 * whose address is ADAPTER. Paired and bonded mean a stored key, as for bluetoothd; whether one
 * is connected isn't known.
 */
/* A device's name where the key file has none: what the daemon noted when it connected (share.c). */
static int noted_name(const char *address, char *out, size_t len)
{
	char path[128];
	FILE *f;

	snprintf(path, sizeof(path), NAMES_DIR "/%s", address);
	f = fopen(path, "re");
	if (!f)
		return -1;
	if (!fgets(out, (int)len, f))
		out[0] = 0;
	fclose(f);
	out[strcspn(out, "\r\n")] = 0;
	return out[0] ? 0 : -1;
}

static int list_store(const char *root, const char *adapter, struct bt_device *devs, int n, int max);

/* The daemon's control socket (control.c); weak, so that the unit tests link without it. */
int control_request(const char *given, const char *line, char *why, size_t len) __attribute__((weak));
int control_read_line(int fd, char *buf, size_t len) __attribute__((weak));
int control_daemon(void) __attribute__((weak));
/* The given keys' command (keycmd.c), weak for the same reason */
int key_main(int argc, char **argv, const char *adapter) __attribute__((weak));
void key_forget(const char *address) __attribute__((weak));

/*
 * The key files are root's: btconsole serve reads them for the members of its --control-group. As
 * list_stored; -1 if it doesn't.
 */
static int ask_devices(const char *adapter, struct bt_device *devs, int max)
{
	char line[400], why[256];
	int fd = control_request ? control_request(NULL, "devices\n", why, sizeof(why)) : -1, n = 0, ok = 0;

	if (fd < 0)
		return -1;
	while (control_read_line(fd, line, sizeof(line)) > 0) {
		struct bt_device d = { .paired = 1, .connected = -1 };
		int at = 0;

		if (!strcmp(line, "devices")) {
			ok = 1;
			continue;
		}
		if (!ok)
			break;	/* an error, or a server that doesn't know the request */
		if (sscanf(line, "device %17s %17s %d %d %n", d.address, d.adapter, &d.bonded, &d.trusted, &at) != 4 || !at)
			continue;
		if (n == max || (adapter && strcasecmp(adapter, d.adapter)))
			continue;
		snprintf(d.name, sizeof(d.name), "%.127s", line + at);
		text_clean(d.name);
		devs[n++] = d;
	}
	close(fd);
	return ok ? n : -1;
}

/*
 * Two directories: the one that btshare's programs keep their keys in (the daemon's share
 * backend), then bluetoothd's. A device in both is listed once, from the first, as btshare loads it.
 */
static int denied;	/* list_store: a directory that only root can read */

static int list_stored(const char *adapter, struct bt_device *devs, int max)
{
	int n, m;

	denied = 0;
	n = list_store(SHARE_STORAGE, adapter, devs, 0, max);
	m = list_store(BT_STORAGE, adapter, devs, n < 0 ? 0 : n, max);
	if (denied) {
		static int said;
		int k = ask_devices(adapter, devs, max);

		if (k >= 0)
			return k;
		if (!said++)
			fprintf(stderr, "btconsole: the paired devices: only root can read them (sudo), or a user in "
				"btconsole serve's --control-group\n");
		return m < 0 ? n : m;
	}
	if (m < 0 && n < 0) {
		fprintf(stderr, "btconsole: %s: %s\n", BT_STORAGE, strerror(errno));
		return -1;
	}
	return m < 0 ? n : m;
}

static int list_store(const char *root, const char *adapter, struct bt_device *devs, int n, int max)
{
	DIR *top = opendir(root), *d;
	struct dirent *a, *e;
	char path[600], v[64];
	int k;

	if (!top) {
		denied |= errno == EACCES;
		return -1;
	}
	while ((a = readdir(top))) {
		if (strlen(a->d_name) != 17 || (adapter && strcasecmp(adapter, a->d_name)))
			continue;
		snprintf(path, sizeof(path), "%s/%s", root, a->d_name);
		if (!(d = opendir(path))) {
			denied |= errno == EACCES;
			continue;
		}
		while ((e = readdir(d)) && n < max) {
			struct bt_device dv = { .connected = -1 };

			if (strlen(e->d_name) != 17 || e->d_name[2] != ':')
				continue;
			for (k = 0; k < n; k++)
				if (!strcasecmp(devs[k].address, e->d_name) && !strcasecmp(devs[k].adapter, a->d_name))
					break;
			if (k < n)
				continue;	/* listed from the directory before this one */
			snprintf(path, sizeof(path), "%s/%s/%s/info", root, a->d_name, e->d_name);
			dv.bonded = info_value(path, "LinkKey", "Key", v, sizeof(v)) == 0 ||
				    info_value(path, "LongTermKey", "Key", v, sizeof(v)) == 0 ||
				    info_value(path, "PeripheralLongTermKey", "Key", v, sizeof(v)) == 0 ||
				    info_value(path, "SlaveLongTermKey", "Key", v, sizeof(v)) == 0;
			if (!dv.bonded)
				continue;
			/* in btshare's directory, a key that another program's pairing made: no console */
			if (!strcmp(root, SHARE_STORAGE) && !pairing_ours(a->d_name, e->d_name))
				dv.bonded = 0;
			dv.paired = 1;
			dv.trusted = info_value(path, "General", "Trusted", v, sizeof(v)) == 0 && !strcmp(v, "true");
			snprintf(dv.address, sizeof(dv.address), "%s", e->d_name);
			snprintf(dv.adapter, sizeof(dv.adapter), "%s", a->d_name);
			/* as bluetoothd's Alias: the alias, the name, or the address with dashes */
			if ((info_value(path, "General", "Alias", dv.name, sizeof(dv.name)) < 0 || !dv.name[0]) &&
			    (info_value(path, "General", "Name", dv.name, sizeof(dv.name)) < 0 || !dv.name[0]) &&
			    noted_name(e->d_name, dv.name, sizeof(dv.name)) < 0) {
				char *c;

				snprintf(dv.name, sizeof(dv.name), "%s", e->d_name);
				for (c = dv.name; (c = strchr(c, ':')); )
					*c = '-';
			}
			text_clean(dv.name);
			devs[n++] = dv;
		}
		closedir(d);
	}
	closedir(top);
	return n;
}

/* Without bluetoothd the devices are in the files, and btconsole serve has the controller. */
int no_bluetoothd(void)
{
	sd_bus *b = NULL;
	sd_bus_message *m = NULL;
	int owned = 0;

	if (sd_bus_open_system(&b) >= 0 &&
	    sd_bus_call_method(b, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			       "NameHasOwner", NULL, &m, "s", "org.bluez") >= 0)
		sd_bus_message_read(m, "b", &owned);
	sd_bus_message_unref(m);
	sd_bus_unref(b);
	return !owned;
}

/* Without bluetoothd: ADAPTER, /org/bluez/hciN as bluetoothd names it, as an address into addr. */
static const char *adapter_addr(const char *adapter, char addr[18])
{
	struct hci_dev_info di;
	int fd, r;

	if (!adapter || strncmp(adapter, "/org/bluez/hci", 14))
		return adapter;
	memset(&di, 0, sizeof(di));
	di.dev_id = atoi(adapter + 14);
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	r = fd < 0 ? -1 : ioctl(fd, HCIGETDEVINFO, &di);
	if (fd >= 0)
		close(fd);
	if (r < 0)
		return "none";
	ba2str(&di.bdaddr, addr);
	return addr;
}

/* Paired devices known to bluetoothd (or in its files), sorted by name, optionally on one adapter only. */
static int list_paired(sd_bus *bus, const char *adapter, struct bt_device *devs, int max)
{
	int n = 0;

	if (!bus || no_bluetoothd()) {
		char addr[18];

		n = list_stored(adapter_addr(adapter, addr), devs, max);
		if (n > 0)
			qsort(devs, n, sizeof(*devs), by_name);
		return n;
	}
	sd_bus_error e = SD_BUS_ERROR_NULL;
	sd_bus_message *m = NULL;
	const char *path, *iface;
	int r = sd_bus_call_method(bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
			       "GetManagedObjects", &e, &m, "");
	if (r < 0) {
		fprintf(stderr, "btconsole: can't reach bluetoothd: %s\n", e.message ? e.message : strerror(-r));
		sd_bus_error_free(&e);
		return -1;
	}
	r = sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}");
	while (r >= 0 && sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
		struct bt_device d = { .paired = -1, .bonded = -1, .trusted = -1, .connected = -1 };
		int is_dev = 0;

		sd_bus_message_read(m, "o", &path);
		snprintf(d.path, sizeof(d.path), "%s", path);
		sd_bus_message_enter_container(m, 'a', "{sa{sv}}");
		while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
			sd_bus_message_read(m, "s", &iface);
			if (!strcmp(iface, "org.bluez.Device1")) {
				is_dev = 1;
				r = read_props(m, &d);
			} else {
				r = sd_bus_message_skip(m, "a{sv}");
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
		sd_bus_message_exit_container(m);
		if (is_dev && d.paired == 1 && n < max && (!adapter || !strcmp(d.adapter, adapter)))
			devs[n++] = d;
	}
	sd_bus_message_unref(m);
	if (r < 0) {
		fprintf(stderr, "btconsole: reading bluetoothd's devices: %s\n", strerror(-r));
		return -1;
	}
	qsort(devs, n, sizeof(*devs), by_name);
	return n;
}

static int is_address(const char *s)
{
	int i;

	if (strlen(s) != 17)
		return 0;
	for (i = 0; i < 17; i++)
		if (i % 3 == 2 ? (s[i] != ':' && s[i] != '-') : !isxdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

static int same_address(const char *a, const char *b)
{
	int i;

	for (i = 0; i < 17; i++)
		if (i % 3 != 2 && toupper((unsigned char)a[i]) != toupper((unsigned char)b[i]))
			return 0;
	return 1;
}

/*
 * Pick a device: list number, address, exact name (case-insensitive), or a unique part of a name.
 * Returns the index, -1 if nothing matches, -2 if ambiguous (and says which ones).
 */
static int select_device(const struct bt_device *devs, int n, const char *who, int quiet)
{
	char *end;
	long long num = strtol(who, &end, 10);
	int i, found = -1, count = 0;

	if (*who && !*end)
		return (num >= 1 && num <= n) ? (int)num - 1 : -1;
	for (i = 0; i < n; i++)
		if (is_address(who) && same_address(who, devs[i].address))
			return i;
	/* a name is the device's own word: two may have the same, and then it takes the address */
	for (i = 0; i < n; i++)
		if (!strcasecmp(who, devs[i].name)) {
			found = i;
			count++;
		}
	if (count == 1)
		return found;
	if (count > 1) {
		if (!quiet) {
			fprintf(stderr, "btconsole: %d devices are called \"%s\": say which by its address or number:\n", count, who);
			for (i = 0; i < n; i++)
				if (!strcasecmp(who, devs[i].name))
					fprintf(stderr, "  %d  %s  %s\n", i + 1, devs[i].name, devs[i].address);
		}
		return -2;
	}
	found = -1;
	if (strlen(who) < 3)
		return -1;	/* too short to pick a device by part of its name */
	for (i = 0; i < n; i++)
		if (strcasestr(devs[i].name, who)) {
			found = i;
			count++;
		}
	if (count > 1) {
		if (!quiet) {
			fprintf(stderr, "btconsole: \"%s\" matches several devices:\n", who);
			for (i = 0; i < n; i++)
				if (strcasestr(devs[i].name, who))
					fprintf(stderr, "  %d  %s\n", i + 1, devs[i].name);
		}
		return -2;
	}
	return found;
}

static const char *yesno(int v)
{
	return v < 0 ? "?" : v ? "yes" : "no";
}

/* Console access: bonded, and enrolled if a passkey is set. */
static const char *console_state(const struct bt_device *d, int passkey)
{
	if (d->bonded == 0)
		return "no";
	if (passkey && !enrol_check(d->address))
		return "passkey";
	return yesno(d->bonded);
}

/* Characters, not bytes: names are UTF-8 ("Kim’s MacBook"). */
static int utf8_len(const char *s)
{
	int n = 0;

	for (; *s; s++)
		n += ((unsigned char)*s & 0xC0) != 0x80;
	return n;
}

static void print_devices(const struct bt_device *devs, int n)
{
	static char acc[MAX_DEVICES][300];
	int i, w = 4, list = 0, aw = 6;

	for (i = 0; i < n; i++) {
		if (utf8_len(devs[i].name) > w)
			w = utf8_len(devs[i].name);
		if (access_describe(ACCESS_FILE, devs[i].address, acc[i], sizeof(acc[i])))
			list = 1;
		else
			acc[i][0] = 0;
		if ((int)strlen(acc[i]) > aw)
			aw = strlen(acc[i]);
	}
	int passkey = enrol_required(), waiting = 0;

	printf(" #  %-*s  %-17s  console  trusted  connected%s%s\n", w, "name", "address",
	       list ? "  " : "", list ? "access" : "");
	for (i = 0; i < n; i++)
		printf("%2d  %s%*s  %-17s  %-7s  %-7s  %-9s%s%s\n", i + 1, devs[i].name,
		       w - utf8_len(devs[i].name), "", devs[i].address,
		       console_state(&devs[i], passkey), yesno(devs[i].trusted), yesno(devs[i].connected),
		       list ? "  " : "", acc[i]);
	for (i = 0; i < n; i++)
		waiting += !strcmp(console_state(&devs[i], passkey), "passkey");
	if (waiting)
		printf("(passkey: paired, but enters the enrolment passkey on its first connection)\n");
	if (list)
		printf("(access: the users this device may log in as, from %s; one per line of it)\n", ACCESS_FILE);
	if (list && access_old_forwards(ACCESS_FILE))
		printf("(%s: a forward= on a \"-\" line grants nothing since 0.7: make it \"DEVICE USER noconsole forward=...\";\n"
		       " a user logs in for forwards)\n", ACCESS_FILE);
}

static void devices_usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole devices [--adapter hciN]            list paired devices\n"
		"       btconsole devices untrust WHO... | --all       take away trust\n"
		"       btconsole devices remove [--yes] WHO...        delete the bond: no more console access\n"
		"       btconsole devices enrol WHO...                 enrol without the passkey\n"
		"       btconsole devices allow WHO... [--users LIST] [--key] [--sc] [--mitm] [--given]\n"
		"                                   [--nopasswd] [--noconsole] [--forward PORTS] [--command CMD]\n"
		"       btconsole devices deny WHO...                  no console, no forwards\n"
		"       btconsole devices unlist WHO...                take its lines out of the access list\n"
		"       btconsole devices key ...                      keys given to both sides, without pairing (key --help)\n"
		"\n"
		"WHO is a number from the list, an address, a name, or a unique part of a name\n"
		"(3 characters or more). remove asks first when run at a terminal.\n"
		"console: has a stored key, so \"btconsole serve\" lets it in.\n"
		"trusted: may use this machine's other Bluetooth profiles (audio, input, ...) without\n"
		"         asking; btconsole doesn't need it.\n"
		"\n"
		"The access list, " ACCESS_FILE ", says which paired device gets which console.\n"
		"Without it every paired device gets the usual login; with it, only the devices it\n"
		"lets in. allow, deny and unlist write it; WHO can also be an address of a device that\n"
		"hasn't paired yet, \"@NAME\": every device that has the given key NAME, or \"*\": the\n"
		"lines for every device without lines of its own.\n"
		"A device can have a line per user: allow sets the line for exactly --users LIST (a\n"
		"new one, or the one with that list); deny and unlist change all of its lines.\n"
		"  --users LIST   who it may log in as: * (anyone: the usual login), names (only those;\n"
		"                 one name: that user, no name prompt), !names (anyone but those),\n"
		"                 e.g. \"*,!root\". Default *.\n"
		"  --key          these users log in with a key only (their ~/.ssh/authorized_keys),\n"
		"                 never a password\n"
		"  --sc           only over a link paired with Secure Connections\n"
		"  --mitm         only over a link with authenticated pairing (not Just Works)\n"
		"  --given        only over a link with a given key (btconsole devices key)\n"
		"  --nopasswd     logged in as its one user (--users NAME) without a password\n"
		"  --noconsole    forwards only, no console\n"
		"  --forward PORTS  the ports on this machine's localhost these users may reach with\n"
		"                 btconsole -L, e.g. 22/tcp,51820/udp, once logged in (key or password)\n"
		"  --command CMD  its sessions run CMD (one argument; {pty} for the pty) instead of a login\n");
}

/* btconsole devices allow|deny|unlist WHO...: the access list (access.c). */
static int access_main(const char *cmd, int argc, char **argv, const char *adapter)
{
	struct bt_device devs[MAX_DEVICES];
	const char *users = "*", *command = NULL, *forward = NULL;
	char options[600] = "", *who[MAX_DEVICES];
	sd_bus *bus = NULL;
	int i, n = -1, r, rc = 0, nwho = 0, sc = 0, mitm = 0, nopasswd = 0, key = 0, noconsole = 0, given = 0;
	int allow = !strcmp(cmd, "allow");

	for (i = 0; i < argc; i++) {
		if (allow && !strcmp(argv[i], "--users") && i + 1 < argc)
			users = argv[++i];
		else if (allow && !strcmp(argv[i], "--command") && i + 1 < argc)
			command = argv[++i];
		else if (allow && !strcmp(argv[i], "--forward") && i + 1 < argc)
			forward = argv[++i];
		else if (allow && !strcmp(argv[i], "--sc"))
			sc = 1;
		else if (allow && !strcmp(argv[i], "--mitm"))
			mitm = 1;
		else if (allow && !strcmp(argv[i], "--given"))
			given = 1;
		else if (allow && !strcmp(argv[i], "--nopasswd"))
			nopasswd = 1;
		else if (allow && !strcmp(argv[i], "--key"))
			key = 1;
		else if (allow && !strcmp(argv[i], "--noconsole"))
			noconsole = 1;
		else if (argv[i][0] == '-' && argv[i][1]) {
			devices_usage(stderr);
			return 2;
		} else if (nwho < MAX_DEVICES)
			who[nwho++] = argv[i];
	}
	if (!nwho) {
		devices_usage(stderr);
		return 2;
	}
	if (forward && access_valid_forward(forward) < 0) {
		fprintf(stderr, "btconsole: --forward \"%s\": PORT/tcp and PORT/udp, comma separated (22/tcp,51820/udp)\n", forward);
		return 2;
	}
	/* in the file's order: flags, forward=, then command=, which takes the rest of the line */
	snprintf(options, sizeof(options), "%s%s%s%s%s%s%s%s", sc ? " sc" : "", mitm ? " mitm" : "", given ? " given" : "", key ? " key" : "",
		 nopasswd ? " nopasswd" : "", noconsole ? " noconsole" : "", forward ? " forward=" : "", forward ? forward : "");
	memmove(options, options + (options[0] == ' '), strlen(options));
	if (command)
		snprintf(options + strlen(options), sizeof(options) - strlen(options), "%scommand=", options[0] ? " " : "");
	if (command)
		snprintf(options + strlen(options), sizeof(options) - strlen(options), "%s", command);

	for (i = 0; i < nwho; i++) {
		char addr[40], name[200];
		int k;

		if (!strcmp(who[i], "*")) {
			snprintf(addr, sizeof(addr), "*");
			snprintf(name, sizeof(name), "every device without a line of its own");
		} else if (who[i][0] == '@') {
			if (!key_main || !lk_name_ok(who[i] + 1)) {
				fprintf(stderr, "btconsole: %s: not a key's name\n", who[i]);
				rc = 1;
				continue;
			}
			snprintf(addr, sizeof(addr), "%s", who[i]);
			snprintf(name, sizeof(name), "devices with the key %s", who[i] + 1);
		} else if (is_address(who[i])) {
			for (k = 0; k < 17; k++)
				addr[k] = k % 3 == 2 ? ':' : toupper((unsigned char)who[i][k]);
			addr[17] = 0;
			snprintf(name, sizeof(name), "%s", addr);
		} else {
			if (n < 0) {
				r = no_bluetoothd() ? 0 : sd_bus_open_system(&bus);
				n = r < 0 ? -1 : list_paired(bus, adapter, devs, MAX_DEVICES);
				if (n < 0) {
					fprintf(stderr, "btconsole: to find \"%s\" by name, bluetoothd or btconsole serve has to run; or give its address\n",
						who[i]);
					rc = 1;
					continue;
				}
			}
			k = select_device(devs, n, who[i], 0);
			if (k == -1)
				fprintf(stderr, "btconsole: no paired device \"%s\" (see btconsole devices; or give its address)\n", who[i]);
			if (k < 0) {
				rc = 1;
				continue;
			}
			snprintf(addr, sizeof(addr), "%s", devs[k].address);
			snprintf(name, sizeof(name), "%s (%s)", devs[k].name, devs[k].address);
		}
		if (!strcmp(cmd, "unlist")) {
			r = access_unset(ACCESS_FILE, addr);
			if (r < 0) {
				fprintf(stderr, "btconsole: %s: %s\n", ACCESS_FILE, strerror(errno));
				rc = 1;
			} else {
				printf("%s: %s\n", name, r ? "taken out of the access list" : "wasn't on the access list");
			}
			continue;
		}
		if (access_set(ACCESS_FILE, addr, allow ? users : "-", options) < 0) {
			if (errno != EINVAL)
				fprintf(stderr, "btconsole: %s: %s\n", ACCESS_FILE, strerror(errno));
			rc = 1;
			continue;
		}
		if (forward)
			printf("%s: %s%s may reach %s on localhost%s%s\n", name, !strcmp(users, "*") ? "anyone" : users,
			       key ? " (with a key)" : "", forward, sc || mitm ? ", only with " : "",
			       sc || mitm ? (sc && mitm ? "sc mitm" : sc ? "sc" : "mitm") : "");
		if (!allow || !strcmp(users, "-")) {
			char line[60], answer[128] = "";
			int fd;

			/* and not only from now on: what it has open ends, as for a device that is removed */
			snprintf(line, sizeof(line), "drop %s\n", addr);
			fd = control_request ? control_request(NULL, line, answer, sizeof(answer)) : -1;
			if (fd >= 0) {
				if (control_read_line && control_read_line(fd, answer, sizeof(answer)) > 0) { }
				close(fd);
			}
			printf("%s: no console, no forwards%s\n", name,
			       !strncmp(answer, "dropped", 7) ? "; its open sessions and forwards are ended" : "");
		}
		else if (noconsole)
			printf("%s: no console for %s\n", name, users);
		else if (command)
			printf("%s: runs %s%s%s\n", name, command, sc || mitm ? ", only with " : "", options[0] && (sc || mitm) ? (sc && mitm ? "sc mitm" : sc ? "sc" : "mitm") : "");
		else if (nopasswd)
			printf("%s: logged in as %s without a password%s%s\n", name, users, sc || mitm ? ", only with " : "",
			       sc || mitm ? (sc && mitm ? "sc mitm" : sc ? "sc" : "mitm") : "");
		else
			printf("%s: %s%s%s%s%s\n", name, !strcmp(users, "*") ? "the usual login" : "may log in as ",
			       !strcmp(users, "*") ? "" : users, key ? ", with a key only" : "", sc || mitm ? ", only with " : "",
			       sc || mitm ? (sc && mitm ? "sc mitm" : sc ? "sc" : "mitm") : "");
	}
	sd_bus_unref(bus);
	return rc;
}

int devices_main(int argc, char **argv)
{
	struct bt_device devs[MAX_DEVICES];
	char adapter[64] = "";
	sd_bus *bus = NULL;
	int n, i, r, rc = 0, all = 0, yes = 0, argi = 1, own, via_daemon;
	const char *cmd = "list";

	if (argi + 1 < argc && (!strcmp(argv[argi], "--adapter") || !strcmp(argv[argi], "-i"))) {
		snprintf(adapter, sizeof(adapter), "/org/bluez/%s", argv[argi + 1]);
		argi += 2;
	}
	if (argi < argc)
		cmd = argv[argi++];
	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
		devices_usage(stdout);
		return 0;
	}
	if (!strcmp(cmd, "allow") || !strcmp(cmd, "deny") || !strcmp(cmd, "unlist"))
		return access_main(cmd, argc - argi, argv + argi, adapter[0] ? adapter : NULL);
	if (!strcmp(cmd, "key") && key_main)
		return key_main(argc - argi, argv + argi, adapter[0] ? adapter + strlen("/org/bluez/") : NULL);
	if (strcmp(cmd, "list") && strcmp(cmd, "untrust") && strcmp(cmd, "remove") && strcmp(cmd, "enrol")) {
		devices_usage(stderr);
		return 2;
	}
	if (argi < argc && (!strcmp(argv[argi], "--yes") || !strcmp(argv[argi], "-y"))) {
		yes = 1;
		argi++;
	}
	if (argi < argc && !strcmp(argv[argi], "--all") && !strcmp(cmd, "untrust"))
		all = 1;
	if (strcmp(cmd, "list") && !all && argi >= argc) {
		devices_usage(stderr);
		return 2;
	}

	own = no_bluetoothd();	/* then no D-Bus: the files, and btconsole serve's control socket */
	/* the daemon ends the device's sessions and links first, under either backend */
	via_daemon = control_daemon && control_daemon();
	r = own ? 0 : sd_bus_open_system(&bus);
	if (r < 0) {
		fprintf(stderr, "btconsole: system bus: %s\n", strerror(-r));
		return 1;
	}
	n = list_paired(bus, adapter[0] ? adapter : NULL, devs, MAX_DEVICES);
	if (n < 0) {
		sd_bus_unref(bus);
		return 1;
	}

	if (!strcmp(cmd, "list")) {
		if (n)
			print_devices(devs, n);
		else
			printf("no paired devices\n");
		sd_bus_unref(bus);
		return 0;
	}

	for (i = all ? 0 : argi; all ? i < n : i < argc; i++) {
		sd_bus_error e = SD_BUS_ERROR_NULL;
		char answer[160] = "";	/* btconsole serve's, which e may point at */
		int k = all ? i : select_device(devs, n, argv[i], 0);

		if (k == -1) {
			fprintf(stderr, "btconsole: no paired device \"%s\" (see btconsole devices)\n", argv[i]);
			rc = 1;
			continue;
		}
		if (k < 0) {
			rc = 1;
			continue;
		}
		if (!strcmp(cmd, "enrol")) {
			if (enrol_add(devs[k].address, devs[k].name) < 0) {
				fprintf(stderr, "btconsole: enrol %s: %s\n", devs[k].name, strerror(errno));
				rc = 1;
			} else {
				printf("%s (%s): enrolled\n", devs[k].name, devs[k].address);
			}
			continue;
		}
		if (!strcmp(cmd, "untrust") && own) {
			/* btconsole serve trusts nobody; bluetoothd's Trusted is left for bluetoothd */
			printf("%s: %s\n", devs[k].name, devs[k].trusted ? "trusted by bluetoothd; btconsole serve trusts nobody: "
			       "untrust it while bluetoothd runs" : "not trusted");
			continue;
		}
		if (!strcmp(cmd, "untrust")) {
			if (devs[k].trusted == 0) {
				if (!all)
					printf("%s: not trusted\n", devs[k].name);
				continue;
			}
			r = sd_bus_set_property(bus, "org.bluez", devs[k].path, "org.bluez.Device1",
						"Trusted", &e, "b", 0);
		} else {
			if (!yes && !isatty(STDIN_FILENO)) {
				fprintf(stderr, "btconsole: not removing %s without --yes (no terminal to ask)\n",
					devs[k].name);
				rc = 1;
				continue;
			}
			if (!yes) {
				char yn[16] = "";

				printf("remove %s (%s)? It loses console access until it pairs again. [y/N] ",
				       devs[k].name, devs[k].address);
				fflush(stdout);
				if (!fgets(yn, sizeof(yn), stdin) || (yn[0] != 'y' && yn[0] != 'Y'))
					continue;
			}
			if (key_forget)		/* or a key it was given comes back */
				key_forget(devs[k].address);
			if (own || (!strcmp(cmd, "remove") && via_daemon)) {
				char line[40];
				int fd;

				snprintf(line, sizeof(line), "remove %s\n", devs[k].address);
				fd = control_request ? control_request(NULL, line, answer, sizeof(answer)) : -1;
				r = fd >= 0 && control_read_line(fd, answer, sizeof(answer)) > 0 && !strncmp(answer, "removed", 7) ? 0 : -EIO;
				if (fd >= 0)
					close(fd);
				if (r < 0)
					sd_bus_error_set_const(&e, "btconsole serve", answer[0] ? answer : "no answer");
			}
			else {
				r = sd_bus_call_method(bus, "org.bluez", devs[k].adapter, "org.bluez.Adapter1",
						       "RemoveDevice", &e, NULL, "o", devs[k].path);
			}
		}
		if (r < 0) {
			fprintf(stderr, "btconsole: %s %s: %s\n", cmd, devs[k].name,
				e.message ? e.message : strerror(-r));
			rc = 1;
		} else {
			if (!strcmp(cmd, "remove")) {
				enrol_remove(devs[k].address);
				if (access_unset(ACCESS_FILE, devs[k].address) > 0)
					printf("%s: taken out of the access list\n", devs[k].name);
			}
			printf("%s (%s): %s\n", devs[k].name, devs[k].address,
			       !strcmp(cmd, "untrust") ? "no longer trusted" : "removed, no console access");
		}
		sd_bus_error_free(&e);
	}
	sd_bus_unref(bus);
	return rc;
}

/* One entry per address: a device paired with two local adapters is still one device to a client. */
static int unique_addresses(struct bt_device *devs, int n)
{
	int i, j, k = 0;

	for (i = 0; i < n; i++) {
		for (j = 0; j < k && strcasecmp(devs[j].address, devs[i].address); j++)
			;
		if (j == k)
			devs[k++] = devs[i];
	}
	return k;
}

/* Client side: find a paired device by name. 0 found, -1 not found or no bluetoothd, -2 ambiguous. */
int dbus_find_paired(const char *who, char address[18], char *name, size_t namelen)
{
	struct bt_device devs[MAX_DEVICES];
	sd_bus *bus = NULL;
	int n, k;

	if (sd_bus_open_system(&bus) < 0)
		bus = NULL;	/* the files, then */
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	sd_bus_unref(bus);
	n = n > 0 ? unique_addresses(devs, n) : n;
	if (n <= 0)
		return -1;
	k = select_device(devs, n, who, 0);
	if (k < 0)
		return k;
	snprintf(address, 18, "%s", devs[k].address);
	snprintf(name, namelen, "%s", devs[k].name);
	return 0;
}

static int by_adapter(const void *a, const void *b)
{
	const struct bt_device *x = a, *y = b;
	size_t lx = strlen(x->adapter), ly = strlen(y->adapter);

	return lx != ly ? (lx > ly) - (lx < ly) : strcmp(x->adapter, y->adapter);	/* hci2 before hci10 */
}

/*
 * Client side: the addresses of the local adapters paired with ADDRESS, hci0 first. With a second
 * adapter plugged in, the kernel connects from whichever it lists first (the newest), which may
 * have no pairing with the server or not reach it.
 */
int dbus_paired_adapters(const char *address, char adapters[][18], int max)
{
	struct bt_device devs[MAX_DEVICES];
	sd_bus *bus = NULL;
	int n, i, k = 0;

	if (sd_bus_open_system(&bus) < 0)
		bus = NULL;	/* the files, then: there .adapter is the address */
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	if (n > 0)
		qsort(devs, n, sizeof(*devs), by_adapter);
	for (i = 0; i < n && k < max; i++) {
		sd_bus_error e = SD_BUS_ERROR_NULL;
		char *a = NULL;

		if (strcasecmp(devs[i].address, address))
			continue;
		/*
		 * From the files: it has a key there. That .bonded can be 0 all the same says that the
		 * key wasn't made in this box's pairing mode (btclient -P made it, say): such a device
		 * gets no console here, but the key is as good for connecting to it.
		 */
		if (strlen(devs[i].adapter) == 17 && devs[i].adapter[2] == ':') {
			snprintf(adapters[k++], 18, "%s", devs[i].adapter);
			continue;
		}
		if (devs[i].bonded == 0)
			continue;
		if (sd_bus_get_property_string(bus, "org.bluez", devs[i].adapter, "org.bluez.Adapter1",
					       "Address", &e, &a) >= 0 && a) {
			snprintf(adapters[k++], 18, "%s", a);
			free(a);
		}
		sd_bus_error_free(&e);
	}
	sd_bus_unref(bus);
	return k;
}

int dbus_remove(const char *address, const char *local)
{
	struct bt_device devs[MAX_DEVICES];
	char addr[18];
	sd_bus *bus;
	int n, i, r = -1;

	if (sd_bus_open_system(&bus) < 0)
		return -1;
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	for (i = 0; i < n; i++)
		if (same_address(devs[i].address, address) && !strcasecmp(adapter_addr(devs[i].adapter, addr), local) &&
		    sd_bus_call_method(bus, "org.bluez", devs[i].adapter, "org.bluez.Adapter1", "RemoveDevice", NULL, NULL, "o",
				       devs[i].path) >= 0)
			r = 0;
	sd_bus_unref(bus);
	return r;
}

int dbus_print_paired(void)
{
	struct bt_device devs[MAX_DEVICES];
	sd_bus *bus = NULL;
	int n, i;

	if (sd_bus_open_system(&bus) < 0)
		bus = NULL;
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	sd_bus_unref(bus);
	if (n > 0)
		n = unique_addresses(devs, n);
	if (n < 0)
		return -1;
	for (i = 0; i < n; i++)
		printf("  %-24s %s\n", devs[i].name, devs[i].address);
	return n;
}

/* Bonded devices and the adapter (its object path) each is bonded with: the same list, for the daemon. */
int bonded_on(char addrs[][18], char adapters[][64], int max)
{
	struct bt_device devs[MAX_DEVICES];
	sd_bus *bus = NULL;
	int n, i, k = 0;

	if (sd_bus_open_system(&bus) < 0)
		return -1;
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	sd_bus_unref(bus);
	if (n < 0)
		return -1;
	for (i = 0; i < n && k < max; i++) {
		if (devs[i].bonded == 0)
			continue;
		snprintf(addrs[k], 18, "%s", devs[i].address);
		snprintf(adapters[k], 64, "%s", devs[i].adapter);
		k++;
	}
	return k;
}

void devices_say(void (*say)(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3))), void *ud)
{
	struct bt_device devs[MAX_DEVICES];
	int n = list_stored(NULL, devs, MAX_DEVICES), i;

	say(ud, "devices");
	for (i = 0; i < n; i++)
		say(ud, "device %s %s %d %d %s", devs[i].address, devs[i].adapter, devs[i].bonded, devs[i].trusted, devs[i].name);
}

/* Bonded devices on any adapter, for "btconsole passkey set". */
int bonded_devices(char addrs[][18], char names[][128], int max)
{
	struct bt_device devs[MAX_DEVICES];
	sd_bus *bus = NULL;
	int n, i, k = 0;

	if (sd_bus_open_system(&bus) < 0)
		bus = NULL;
	n = list_paired(bus, NULL, devs, MAX_DEVICES);
	sd_bus_unref(bus);
	for (i = 0; i < n && k < max; i++) {
		if (devs[i].bonded == 0)
			continue;
		snprintf(addrs[k], 18, "%s", devs[i].address);
		snprintf(names[k], 128, "%s", devs[i].name);
		k++;
	}
	return k;
}
