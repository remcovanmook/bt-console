// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole for Windows: connect to a btconsole server, an RFCOMM serial port or a BLE serial
 * adapter, and use it as a terminal, in Windows Terminal or the console host (Windows 10 1809 or later).
 *
 *   btconsole [options] NAME|ADDRESS [channel]   "~." at the start of a line quits
 *   btconsole ping [-c N] NAME|ADDRESS           is the console there? (no login)
 *   btconsole -L LOCAL:REMOTE[/udp] NAME         forward ports to the box's localhost (forward.c)
 *   btconsole scan, btconsole --list             the devices Windows knows; and the hosts file
 *
 * Two transports. RFCOMM through Winsock's Bluetooth sockets (AF_BTH), straight to a channel (22,
 * as for "btconsole serve"), no COM port involved; and the GATT service (gatt.c) through Windows'
 * GATT functions, which reach only devices added in Settings and offer no scan and no LE L2CAP
 * channel. So nothing races: RFCOMM, or the GATT service when no classic address is known or with
 * --no-rfcomm; no fallback from one to the other (candidates() says why). A serial adapter
 * (profile= in the hosts file, or an option for LE only) is LE only.
 *
 * %USERPROFILE%\.btconsole\hosts has a line per box, "name key=value ...": classic=ADDRESS,
 * channel=N, le=ADDRESS[/public|/random], profile=NAME, last=rfcomm|gatt, rfcomm_ms=N (the time
 * to connect, smoothed). Keys this client doesn't use are kept. The older forms are read too:
 * "name ADDRESS [channel]" here, and "name ADDRESS [profile]" in %USERPROFILE%\.bleconsole\hosts
 * (read only; an entry here wins, and takes the fields it lacks from there).
 *
 * The terminal is wincon.c: the console in its VT modes, terminal size as in src/term.h.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2bth.h>
#include <windows.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/clientauth.h"
#include "../src/link.h"
#include "forward.h"
#include "gatt.h"
#include "wincon.h"

#ifndef VERSION
#define VERSION "0.1"
#endif
#define DEFAULT_CHANNEL 22
#define PING_MARKER	"\033]btconsole;ping\007"
#define KMSG_REPLAY_MARKER	"\033]btconsole;kmsg-replay\007"	/* src/kmsg.h */
#define PING_REPLY_MS	3000
#define CHECK_MS	2000	/* GATT: how often to look whether the device is still connected */
#define MAX_DEVICES	64

enum { T_RFCOMM = 1, T_GATT };

static int verbose;	/* 1 (-v): what happens; 2 (-vv): how */
static ULONGLONG t_start;

static void vlog(const char *fmt, ...)
{
	va_list ap;

	if (verbose < 2)
		return;
	fprintf(stderr, "[btconsole] %5llu ms: ", GetTickCount64() - t_start);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---- addresses ---- */

static int is_address(const char *s)
{
	int i;

	for (i = 0; i < 17; i++)
		if (!s[i] || (i % 3 == 2 ? (s[i] != ':' && s[i] != '-') : !isxdigit((unsigned char)s[i])))
			return 0;
	return s[17] == 0 || s[17] == '/';
}

/* AA:BB:CC:DD:EE:FF from an address (and what follows it: le=ADDRESS/public). */
static void norm_address(char out[18], const char *s)
{
	int i;

	for (i = 0; i < 17; i++)
		out[i] = s[i] == '-' ? ':' : (char)toupper((unsigned char)s[i]);
	out[17] = 0;
}

static BTH_ADDR parse_address(const char *s)
{
	BTH_ADDR a = 0;
	int i;

	for (i = 0; i < 17; i++)
		if (i % 3 != 2)
			a = (a << 4) | (BTH_ADDR)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower((unsigned char)s[i]) - 'a' + 10));
	return a;
}

static void format_address(BTH_ADDR a, char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", (unsigned)(a >> 40) & 0xff, (unsigned)(a >> 32) & 0xff,
		 (unsigned)(a >> 24) & 0xff, (unsigned)(a >> 16) & 0xff, (unsigned)(a >> 8) & 0xff, (unsigned)a & 0xff);
}

/* ---- the hosts files ---- */

struct host {
	char name[128];
	char classic[18];	/* "" if not known */
	int channel;		/* 0: not given */
	char le[64];		/* as written: ADDRESS or ADDRESS/public|random */
	char profile[40];
	char last[16];
	long rfcomm_ms;		/* 0: not known */
	char user[33];		/* who logs in; "": the local user */
	char identity[8][260];	/* identity=FILE or USER:FILE: a key to offer first, as written (ca_identity()) */
	int nidentity;
	int box;		/* box=btconsole: it sent a link report, so it takes a key login */
	char extra[512];	/* the keys this client doesn't use, as they were, each with a space before it */
	char comment[256];	/* a trailing "# comment", without the # */
};

static void home_path(char *buf, size_t len, const char *dir, const char *file)
{
	const char *home = getenv("USERPROFILE");

	if (!home || !*home)
		home = getenv("HOME");
	snprintf(buf, len, "%s\\%s%s%s", home ? home : ".", dir, file ? "\\" : "", file ? file : "");
}

static void append(char *out, size_t len, const char *fmt, ...)
{
	size_t n = strlen(out);
	va_list ap;

	if (n >= len)
		return;
	va_start(ap, fmt);
	vsnprintf(out + n, len - n, fmt, ap);
	va_end(ap);
}

/* One line of a hosts file: 1 and *h if it is an entry. BLE: the old %USERPROFILE%\.bleconsole form. */
static int parse_line(const char *line, struct host *h, int ble)
{
	char buf[4096], *tok[32], *p;
	int n = 0, i, kv = 0;

	memset(h, 0, sizeof(*h));
	snprintf(buf, sizeof(buf), "%s", line);
	buf[strcspn(buf, "\r\n")] = 0;
	for (p = buf; *p; p++)
		if (*p == '#' && (p == buf || isspace((unsigned char)p[-1]))) {
			*p++ = 0;
			while (*p == ' ')
				p++;
			snprintf(h->comment, sizeof(h->comment), "%s", p);
			break;
		}
	for (p = strtok(buf, " \t"); p && n < 32; p = strtok(NULL, " \t"))
		tok[n++] = p;
	if (n < 2)
		return 0;
	snprintf(h->name, sizeof(h->name), "%s", tok[0]);
	for (i = 1; i < n; i++)
		if (strchr(tok[i], '='))
			kv = 1;
	if (kv) {
		for (i = 1; i < n; i++) {
			char *v = strchr(tok[i], '=');

			if (v)
				*v++ = 0;
			if (v && !strcmp(tok[i], "classic") && is_address(v))
				norm_address(h->classic, v);
			else if (v && !strcmp(tok[i], "channel"))
				h->channel = atoi(v);
			else if (v && !strcmp(tok[i], "le"))
				snprintf(h->le, sizeof(h->le), "%s", v);
			else if (v && !strcmp(tok[i], "profile"))
				snprintf(h->profile, sizeof(h->profile), "%s", v);
			else if (v && !strcmp(tok[i], "last"))
				snprintf(h->last, sizeof(h->last), "%s", v);
			else if (v && !strcmp(tok[i], "rfcomm_ms"))
				h->rfcomm_ms = atol(v);
			else if (v && !strcmp(tok[i], "user") && strlen(v) < sizeof(h->user))
				snprintf(h->user, sizeof(h->user), "%s", v);
			else if (v && !strcmp(tok[i], "identity") && strlen(v) < sizeof(h->identity[0]) &&
				 h->nidentity < (int)(sizeof(h->identity) / sizeof(h->identity[0])))
				snprintf(h->identity[h->nidentity++], sizeof(h->identity[0]), "%s", v);
			else if (v && !strcmp(tok[i], "box") && !strcmp(v, "btconsole"))
				h->box = 1;
			else
				append(h->extra, sizeof(h->extra), v ? " %s=%s" : " %s", tok[i], v);
		}
		return 1;
	}
	if (!is_address(tok[1]) || tok[1][17])
		return 0;
	if (!ble) {
		norm_address(h->classic, tok[1]);
		if (n > 2)
			h->channel = atoi(tok[2]);
		return 1;
	}
	norm_address(h->le, tok[1]);
	i = 2;
	if (n > 2 && (!strcmp(tok[2], "public") || !strcmp(tok[2], "random")))
		append(h->le, sizeof(h->le), "/%s", tok[i++]);
	if (n > i)
		snprintf(h->profile, sizeof(h->profile), "%s", tok[i]);
	return 1;
}

static void format_host(const struct host *h, char *out, size_t len)
{
	snprintf(out, len, "%-16s", h->name);
	if (h->classic[0])
		append(out, len, " classic=%s", h->classic);
	if (h->channel)
		append(out, len, " channel=%d", h->channel);
	if (h->le[0])
		append(out, len, " le=%s", h->le);
	if (h->profile[0])
		append(out, len, " profile=%s", h->profile);
	if (h->last[0])
		append(out, len, " last=%s", h->last);
	if (h->rfcomm_ms > 0)
		append(out, len, " rfcomm_ms=%ld", h->rfcomm_ms);
	if (h->box)
		append(out, len, " box=btconsole");
	if (h->user[0])
		append(out, len, " user=%s", h->user);
	for (int i = 0; i < h->nidentity; i++)
		append(out, len, " identity=%s", h->identity[i]);
	append(out, len, "%s", h->extra);
	if (h->comment[0])
		append(out, len, "    # %s", h->comment);
}

/* NAME's entry in one hosts file (NULL: print them all); 1 if found. */
static int hosts_read(const char *dir, int ble, const char *name, struct host *h)
{
	char path[MAX_PATH], line[4096], out[4096];
	struct host e;
	int found = 0;
	FILE *f;

	home_path(path, sizeof(path), dir, "hosts");
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (!name)
		printf("%s:\n", path);
	while (fgets(line, sizeof(line), f)) {
		if (!parse_line(line, &e, ble))
			continue;
		if (!name) {
			format_host(&e, out, sizeof(out));
			printf("  %s\n", out);
			found++;
		} else if (!_stricmp(e.name, name)) {
			*h = e;
			found = 1;
			break;
		}
	}
	fclose(f);
	if (!name && !found)
		printf("  (none)\n");
	return found;
}

static int hosts_find(const char *who, struct host *h)
{
	struct host old;
	char name[sizeof(h->name)];
	size_t i;
	int here, there;

	/* as it was saved: a name's spaces are "-" in the file */
	for (i = 0; who[i] && i < sizeof(name) - 1; i++)
		name[i] = isspace((unsigned char)who[i]) || who[i] == '#' ? '-' : who[i];
	name[i] = 0;
	here = hosts_read(".btconsole", 0, name, h);
	there = hosts_read(".bleconsole", 1, name, &old);

	if (!here && there)
		*h = old;
	if (here && there) {
		if (!h->le[0])
			snprintf(h->le, sizeof(h->le), "%s", old.le);
		if (!h->profile[0])
			snprintf(h->profile, sizeof(h->profile), "%s", old.profile);
	}
	return here || there;
}

/* H's line in %USERPROFILE%\.btconsole\hosts: replaced where it was, or added. */
static void hosts_save(const struct host *h)
{
	char dir[MAX_PATH], path[MAX_PATH], tmp[MAX_PATH + 8], line[4096], out[4096];
	struct host e;
	int done = 0;
	FILE *f, *t;

	home_path(dir, sizeof(dir), ".btconsole", NULL);
	CreateDirectoryA(dir, NULL);
	home_path(path, sizeof(path), ".btconsole", "hosts");
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	format_host(h, out, sizeof(out));
	t = fopen(tmp, "w");
	if (!t)
		return;
	f = fopen(path, "r");
	if (!f)
		fputs("# btconsole hosts: name  classic=ADDRESS channel=N le=ADDRESS profile=NAME last=rfcomm|gatt ...\n"
		      "# \"btconsole NAME\" connects to it. A name found among the devices Windows knows is added here.\n", t);
	while (f && fgets(line, sizeof(line), f)) {
		if (parse_line(line, &e, 0) && !_stricmp(e.name, h->name)) {
			if (!done)
				fprintf(t, "%s\n", out);
			done = 1;
			continue;
		}
		fputs(line, t);
		if (!strchr(line, '\n'))
			fputc('\n', t);
	}
	if (f)
		fclose(f);
	if (!done)
		fprintf(t, "%s\n", out);
	if (fclose(t) || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		fprintf(stderr, "btconsole: couldn't write %s: %s\n", path, win_error((int)GetLastError()));
		DeleteFileA(tmp);
	}
}

/* ---- paired classic devices, through bthprops.cpl (loaded at run time: no import library needed) ---- */

typedef struct {
	DWORD dwSize;
	BOOL fReturnAuthenticated, fReturnRemembered, fReturnUnknown, fReturnConnected, fIssueInquiry;
	UCHAR cTimeoutMultiplier;
	HANDLE hRadio;
} bt_search_params;

typedef struct {
	DWORD dwSize;
	BTH_ADDR Address;
	ULONG ulClassofDevice;
	BOOL fConnected, fRemembered, fAuthenticated;
	SYSTEMTIME stLastSeen, stLastUsed;
	WCHAR szName[248];
} bt_device_info;

typedef HANDLE(WINAPI *find_first_fn)(const bt_search_params *, bt_device_info *);
typedef BOOL(WINAPI *find_next_fn)(HANDLE, bt_device_info *);
typedef BOOL(WINAPI *find_close_fn)(HANDLE);

struct paired {
	char address[18];
	char name[248 * 3];
};

/* The paired classic devices, up to max; -1 if Bluetooth isn't available. */
static int paired_devices(struct paired *out, int max)
{
	static HMODULE lib;
	find_first_fn first;
	find_next_fn next;
	find_close_fn done;
	bt_search_params p;
	bt_device_info d;
	HANDLE h;
	int n = 0, i;

	if (!lib)
		lib = LoadLibraryExA("bthprops.cpl", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);	/* Windows' own, not one beside the exe */
	if (!lib)
		return -1;
	first = (find_first_fn)(void *)GetProcAddress(lib, "BluetoothFindFirstDevice");
	next = (find_next_fn)(void *)GetProcAddress(lib, "BluetoothFindNextDevice");
	done = (find_close_fn)(void *)GetProcAddress(lib, "BluetoothFindDeviceClose");
	if (!first || !next || !done)
		return -1;
	memset(&p, 0, sizeof(p));
	p.dwSize = sizeof(p);
	p.fReturnAuthenticated = TRUE;
	p.fReturnRemembered = TRUE;
	p.fReturnConnected = TRUE;
	memset(&d, 0, sizeof(d));
	d.dwSize = sizeof(d);
	h = first(&p, &d);
	if (!h)
		return 0;
	do {
		char a[18];

		if (!d.fAuthenticated)
			continue;
		format_address(d.Address, a);
		for (i = 0; i < n && strcmp(out[i].address, a); i++)
			;
		if (i < n || n == max)
			continue;
		memcpy(out[n].address, a, sizeof(a));
		WideCharToMultiByte(CP_UTF8, 0, d.szName, -1, out[n].name, sizeof(out[n].name), NULL, NULL);
		out[n].name[sizeof(out[n].name) - 1] = 0;
		plain_name(out[n].name);
		n++;
	} while (next(h, &d));
	done(h);
	return n;
}

/* ---- what Windows knows ---- */

static struct paired classic_dev[MAX_DEVICES];
static struct ledev le_dev[MAX_DEVICES];
static int n_classic, n_le, devices_read;

static void read_devices(void)
{
	if (devices_read)
		return;
	devices_read = 1;
	n_classic = paired_devices(classic_dev, MAX_DEVICES);
	n_le = gatt_devices(le_dev, MAX_DEVICES);
}

static int classic_index(const char *address)
{
	int i;

	for (i = 0; i < n_classic; i++)
		if (!strcmp(classic_dev[i].address, address))
			return i;
	return -1;
}

static int le_index(const char *address)
{
	int i;

	for (i = 0; i < n_le; i++)
		if (!strcmp(le_dev[i].address, address))
			return i;
	return -1;
}

/* The one name in NAMES that is WHO (or has it as a unique part of 3+ characters): its index, -1 none, -2 several. */
static int match_name(const char *who, const char **names, int n)
{
	int i, hit = -1;

	for (i = 0; i < n; i++)
		if (!_stricmp(names[i], who))
			return i;
	if (strlen(who) < 3)
		return -1;
	for (i = 0; i < n; i++)
		if (win_contains(names[i], who)) {
			if (hit >= 0)
				return -2;
			hit = i;
		}
	return hit;
}

static int print_matches(const char *who, const char **names, int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (win_contains(names[i], who))
			fprintf(stderr, " \"%s\"", names[i]);
	return n;
}

/* scan: a line per device Windows knows, the classic and the LE device with one address as one box. */
static int scan(void)
{
	int i, j, shown = 0;

	read_devices();
	if (n_classic < 0 && n_le < 0) {
		printf("  (Bluetooth isn't available)\n");
		return 1;
	}
	for (i = 0; i < n_classic; i++) {
		j = le_index(classic_dev[i].address);
		printf("  %-24s %s  rfcomm", classic_dev[i].name, classic_dev[i].address);
		if (j >= 0) {
			const char *p = gatt_device_profile(&le_dev[j]);

			printf(" gatt%s%s%s%s", p ? "(" : "", p ? p : "", p ? ")" : "",
			       gatt_connected(&le_dev[j]) == 1 ? "  connected" : "");
		}
		printf("\n");
		shown++;
	}
	for (i = 0; i < n_le; i++) {
		const char *p;

		if (classic_index(le_dev[i].address) >= 0)
			continue;
		p = gatt_device_profile(&le_dev[i]);
		printf("  %-24s %s  gatt%s%s%s%s\n", le_dev[i].name[0] ? le_dev[i].name : "-", le_dev[i].address,
		       p ? "(" : "", p ? p : "", p ? ")" : "", gatt_connected(&le_dev[i]) == 1 ? "  connected" : "");
		shown++;
	}
	if (!shown)
		printf("  (none: add it in Settings > Bluetooth & devices > Add device > Bluetooth > Show all devices;\n"
		       "   a btconsole box while it is in pairing mode)\n");
	return 0;
}

static int list_hosts(void)
{
	char path[MAX_PATH];

	if (!hosts_read(".btconsole", 0, NULL, NULL)) {
		home_path(path, sizeof(path), ".btconsole", "hosts");
		if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
			printf("%s: (none)\n", path);
	}
	hosts_read(".bleconsole", 1, NULL, NULL);
	printf("known to Windows (connect by name, or a unique part of it):\n");
	scan();
	return 0;
}

/* ---- options and the box ---- */

struct opts {
	int no_rfcomm, no_ble, le_only, channel, dmesg, no_cr;
	struct gatt_want want;
};

struct target {
	struct host h;		/* what is known of the box, to be saved; h.name "" for an address */
	char classic[18];	/* the RFCOMM candidate's address, or "" */
	int le;			/* le_dev's index of the GATT candidate, or -1 */
	int channel;
};

/* WHO: an address, a name in the hosts files, or a device Windows knows (by name). 0, or -1 having said why. */
static int resolve(const char *who, const struct opts *o, struct target *t)
{
	const char *names[MAX_DEVICES];
	char la[18] = "";
	int i, c, l, found;

	memset(t, 0, sizeof(*t));
	t->le = -1;
	read_devices();
	if (is_address(who) && !who[17]) {
		char a[18];

		norm_address(a, who);
		t->le = le_index(a);
		/* an address Windows knows only as an LE device has no RFCOMM */
		if (classic_index(a) >= 0 || t->le < 0)
			memcpy(t->classic, a, sizeof(a));
		goto done;
	}
	found = hosts_find(who, &t->h) && (t->h.classic[0] || t->h.le[0]);
	if (!found) {
		for (i = 0; i < n_classic; i++)
			names[i] = classic_dev[i].name;
		c = match_name(who, names, n_classic > 0 ? n_classic : 0);
		if (c == -2) {
			fprintf(stderr, "btconsole: \"%s\" matches several paired devices:", who);
			print_matches(who, names, n_classic);
			fprintf(stderr, "\n");
			return -1;
		}
		for (i = 0; i < n_le; i++)
			names[i] = le_dev[i].name;
		l = match_name(who, names, n_le > 0 ? n_le : 0);
		if (l == -2) {
			fprintf(stderr, "btconsole: \"%s\" matches several Bluetooth LE devices:", who);
			print_matches(who, names, n_le);
			fprintf(stderr, "\n");
			return -1;
		}
		if (c < 0 && l < 0) {
			fprintf(stderr, "btconsole: don't know \"%s\": not an address, not in the hosts file, not a device Windows knows\n"
				"  (add it in Settings > Bluetooth & devices > Add device > Bluetooth > Show all devices, a btconsole box while it\n"
				"   is in pairing mode; btconsole --list shows what is known)\n", who);
			return -1;
		}
		for (i = 0; who[i] && i < (int)sizeof(t->h.name) - 1; i++)
			t->h.name[i] = isspace((unsigned char)who[i]) || who[i] == '#' ? '-' : who[i];
		t->h.channel = o->channel;
		if (c >= 0) {
			memcpy(t->h.classic, classic_dev[c].address, 18);
			snprintf(t->h.comment, sizeof(t->h.comment), "%s", classic_dev[c].name);
			if (verbose)
				fprintf(stderr, "[btconsole] %s: %s (%s), paired\n", who, classic_dev[c].name, classic_dev[c].address);
		}
		if (l >= 0) {
			snprintf(t->h.le, sizeof(t->h.le), "%s", le_dev[l].address);
			if (!t->h.comment[0])
				snprintf(t->h.comment, sizeof(t->h.comment), "%s", le_dev[l].name);
			if (verbose)
				fprintf(stderr, "[btconsole] %s: %s (%s), Bluetooth LE\n", who, le_dev[l].name, le_dev[l].address);
		}
		hosts_save(&t->h);
		if (verbose)
			fprintf(stderr, "[btconsole] saved as \"%s\" in the hosts file\n", t->h.name);
	}
	/* The box's LE address is its public classic address: each finds the other. */
	if (is_address(t->h.le))
		norm_address(la, t->h.le);
	if (t->h.classic[0])
		memcpy(t->classic, t->h.classic, 18);
	else if (la[0] && !t->h.profile[0] && classic_index(la) >= 0)
		memcpy(t->classic, la, 18);
	if (la[0])
		t->le = le_index(la);
	if (t->le < 0 && t->h.classic[0])
		t->le = le_index(t->h.classic);
done:
	t->channel = o->channel ? o->channel : t->h.channel ? t->h.channel : DEFAULT_CHANNEL;
	if (t->h.profile[0] || o->le_only)
		t->classic[0] = 0;
	return 0;
}

/*
 * Which transports to try: T_RFCOMM and T_GATT bits; 0 having said why there are none. The GATT
 * service only where RFCOMM isn't one, ping --all included: an LE link Windows opens to a box it
 * paired over classic only is unencrypted and refused, and when it drops, bluetoothd on the box
 * forgets the device, classic key and all.
 */
static int candidates(const char *who, const struct opts *o, const struct target *t)
{
	int m = 0;

	if (t->classic[0] && !o->no_rfcomm)
		m |= 1 << T_RFCOMM;
	if (t->le >= 0 && !o->no_ble && !m)
		m |= 1 << T_GATT;
	if (m)
		return m;
	if (o->no_ble)
		fprintf(stderr, "btconsole: %s: no RFCOMM: no classic address is known%s\n", who,
			t->h.profile[0] ? ", and it is a BLE serial adapter (profile= in the hosts file)" : "");
	else
		fprintf(stderr, "btconsole: Windows doesn't know %s as a Bluetooth LE device\n"
			"  (add it in Settings > Bluetooth & devices > Add device > Bluetooth > Show all devices, a btconsole box while it\n"
			"   is in pairing mode; btconsole --list shows what is known)\n",
			t->h.le[0] ? t->h.le : t->h.classic[0] ? t->h.classic : who);
	return 0;
}

/* After a connection: what was learned, the transport and its time. */
static void remember(struct target *t, int transport, long ms)
{
	if (!t->h.name[0])
		return;
	if (transport == T_RFCOMM) {
		memcpy(t->h.classic, t->classic, 18);
		t->h.rfcomm_ms = t->h.rfcomm_ms > 0 ? (3 * t->h.rfcomm_ms + ms) / 4 : ms;
	}
	if (t->le >= 0 && !t->h.le[0])
		snprintf(t->h.le, sizeof(t->h.le), "%s", le_dev[t->le].address);
	snprintf(t->h.last, sizeof(t->h.last), "%s", transport == T_RFCOMM ? "rfcomm" : "gatt");
	hosts_save(&t->h);
}

/* ---- the link ---- */

static int transport;
static SOCKET sk = INVALID_SOCKET;
static CRITICAL_SECTION send_lock;
static const struct ledev *link_dev;
static ULONGLONG checked;
static int was_connected;

static SOCKET rfcomm_connect(const char *address, int channel, int *err)
{
	SOCKADDR_BTH addr;
	ULONG on = TRUE;
	SOCKET s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);

	if (s == INVALID_SOCKET) {
		*err = WSAGetLastError();
		return s;
	}
	/* The server only talks to bonded devices over an encrypted link. */
	setsockopt(s, SOL_RFCOMM, SO_BTH_ENCRYPT, (const char *)&on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.addressFamily = AF_BTH;
	addr.btAddr = parse_address(address);
	addr.port = channel;
	if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
		*err = WSAGetLastError();
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

static const char *rfcomm_hint(int e)
{
	switch (e) {
	case WSAETIMEDOUT:
	case WSAEHOSTDOWN:
	case WSAEHOSTUNREACH:
		return "\n  (out of range, or the device isn't connectable)";
	case WSAECONNREFUSED:
		return "\n  (nothing listens on that channel)";
	case WSAEACCES:
	case WSAECONNRESET:
	case WSAECONNABORTED:
		return "\n  (pair the devices first)";
	case WSAENETDOWN:
		return "\n  (Bluetooth is off)";
	}
	return "";
}

/* Is the box there at all? An SDP query for Serial Port records; 0 and the count, or -WSA error. */
static int sdp_ping(const char *address, int *records)
{
	static GUID spp = { 0x00001101, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };
	char ctx[24], buf[2048];
	WSAQUERYSETA qs;
	HANDLE h;
	DWORD len;
	int n = 0;

	memset(&qs, 0, sizeof(qs));
	qs.dwSize = sizeof(qs);
	qs.dwNameSpace = NS_BTH;
	qs.lpServiceClassId = &spp;
	snprintf(ctx, sizeof(ctx), "(%s)", address);
	qs.lpszContext = ctx;
	/* LUP_FLUSHCACHE: ask the device now, not Windows' cache of an earlier query */
	if (WSALookupServiceBeginA(&qs, LUP_FLUSHCACHE | LUP_RETURN_NAME, &h) == SOCKET_ERROR)
		return -WSAGetLastError();
	for (;;) {
		len = sizeof(buf);
		if (WSALookupServiceNextA(h, LUP_RETURN_NAME, &len, (WSAQUERYSETA *)buf) == SOCKET_ERROR)
			break;
		n++;
	}
	WSALookupServiceEnd(h);
	*records = n;
	return 0;
}

/*
 * Open a link over the transport in MASK: RFCOMM or the GATT service. The
 * transport, and the time to connect in *MS; or -1 having said why. PING: say it on stdout.
 */
static int open_link(const char *who, const struct opts *o, struct target *t, int mask, long *ms, int ping)
{
	char why[400] = "";
	ULONGLONG t0;
	int e = 0, records;

	if (mask & (1 << T_RFCOMM)) {
		vlog("RFCOMM to %s channel %d", t->classic, t->channel);
		t0 = GetTickCount64();
		sk = rfcomm_connect(t->classic, t->channel, &e);
		*ms = (long)(GetTickCount64() - t0);
		if (sk != INVALID_SOCKET) {
			vlog("RFCOMM connected in %ld ms", *ms);
			link_dev = NULL;
			return transport = T_RFCOMM;
		}
		snprintf(why, sizeof(why), "connect to %s channel %d: %s%s", t->classic, t->channel, win_error(e),
			 ping ? "" : rfcomm_hint(e));
		vlog("RFCOMM failed after %ld ms: %s", *ms, win_error(e));
		if (ping) {
			t0 = GetTickCount64();
			if (sdp_ping(t->classic, &records) == 0)
				printf("%s (%s): the box answers (SDP in %llu ms, %d Serial Port record%s), but channel %d doesn't: %s\n",
				       who, t->classic, GetTickCount64() - t0, records, records == 1 ? "" : "s", t->channel,
				       win_error(e));
			else
				printf("no answer from %s (%s) over RFCOMM: %s\n", who, t->classic, win_error(e));
		} else if (!(mask & (1 << T_GATT))) {
			fprintf(stderr, "btconsole: %s\n", why);
		}
	}
	if (mask & (1 << T_GATT)) {
		link_dev = &le_dev[t->le];
		vlog("the GATT service of %s (%s)", link_dev->name, link_dev->address);
		t0 = GetTickCount64();
		/*
		 * Not asked of Windows up front, also for a box this client knows: a write that asks for
		 * an encrypted link before the box has demanded one comes back "cancelled" (seen with a
		 * bonded box, whose subscription had in fact arrived). The box demands it, and the write
		 * is made again with the flag then (gatt.c); --encrypt asks from the start.
		 */
		if (gatt_open(link_dev, &o->want, t->h.profile) == 0) {
			*ms = (long)(GetTickCount64() - t0);
			vlog("GATT connected in %ld ms (%s)", *ms, gatt_profile());
			checked = GetTickCount64();
			was_connected = 0;
			return transport = T_GATT;
		}
		vlog("GATT failed after %llu ms", GetTickCount64() - t0);
		if (why[0] && !ping)
			fprintf(stderr, "btconsole: and over RFCOMM: %s\n", why);
	}
	return -1;
}

static int link_send(const void *buf, size_t n)
{
	const char *p = buf;
	int r = 0;

	if (transport == T_GATT)
		return gatt_send(buf, n);
	EnterCriticalSection(&send_lock);
	while (n > 0) {
		int w = send(sk, p, (int)n, 0);

		if (w <= 0) {
			r = -1;
			break;
		}
		p += w;
		n -= w;
	}
	LeaveCriticalSection(&send_lock);
	return r;
}

/* What arrived, up to LEN, waiting up to MS (INFINITE: until something does): its length, 0, or -1 when the link is gone. */
static int link_recv(void *buf, size_t len, DWORD ms)
{
	if (transport == T_GATT) {
		size_t n = gatt_receive(buf, len, ms < 500 ? ms : 500);

		/* Nothing tells us the device went away: ask now and then, once Windows has said it was there. */
		if (GetTickCount64() - checked >= CHECK_MS) {
			int c = gatt_connected(link_dev);

			checked = GetTickCount64();
			if (c == 1)
				was_connected = 1;
			else if (c == 0 && was_connected)
				return -1;
		}
		return (int)n;
	} else {
		fd_set rd;
		struct timeval tv = { (long)(ms / 1000), (long)(ms % 1000) * 1000 };
		int r;

		FD_ZERO(&rd);
		FD_SET(sk, &rd);
		r = select(0, &rd, NULL, NULL, ms == INFINITE ? NULL : &tv);
		if (r == SOCKET_ERROR)
			return -1;
		if (r == 0)
			return 0;
		r = recv(sk, buf, (int)len, 0);
		return r > 0 ? r : -1;
	}
}

/* A Bluetooth socket blocked in select() or recv() doesn't always wake up on shutdown: close it. */
static void link_hangup(void)
{
	if (transport == T_GATT)
		gatt_hangup();
	else
		closesocket(sk);
}

static void link_close(void)
{
	if (transport == T_GATT) {
		gatt_close();
	} else if (sk != INVALID_SOCKET) {
		closesocket(sk);
		sk = INVALID_SOCKET;
	}
	transport = 0;
}

/* ---- btconsole ping (see ping_check in src/btconsole.c) ---- */

/* One round: 1 for a pong, and the time to connect in *MS. */
static int ping_once(const char *who, const struct opts *o, struct target *t, int mask, int save, long *ms)
{
	char line[512], desc[512], *pong;
	int len = 0, n, tr;
	ULONGLONG t1;

	tr = open_link(who, o, t, mask, ms, 1);
	if (tr < 0)
		return 0;
	t1 = GetTickCount64();
	if (tr == T_RFCOMM)
		printf("connected to %s (%s) channel %d in %ld ms\n", who, t->classic, t->channel, *ms);
	else
		printf("connected to %s (%s, GATT %s) in %ld ms\n", link_dev->name, link_dev->address, gatt_profile(), *ms);
	if (save)
		remember(t, tr, *ms);
	link_send(PING_MARKER, sizeof(PING_MARKER) - 1);
	line[0] = 0;
	while (GetTickCount64() - t1 < PING_REPLY_MS && len < (int)sizeof(line) - 1) {
		n = link_recv(line + len, sizeof(line) - 1 - len, 100);
		if (n < 0)
			break;
		len += n;
		line[len] = 0;
		if ((pong = strstr(line, "btconsole-pong")) && strchr(pong, '\n')) {
			struct link_info none = LINK_UNKNOWN;

			describe_pong(pong, desc, sizeof(desc));
			printf("  pong in %llu ms: %s\n", GetTickCount64() - t1, desc);
			link_ping_line(pong, &none);
			link_close();
			return 1;
		}
		if (strstr(line, "too many sessions"))
			break;
	}
	link_close();
	if (strstr(line, "too many sessions"))
		printf("  btconsole answers, but all its sessions are in use\n");
	else if (tr == T_RFCOMM)
		printf("  no pong within %d s: an older btconsole, or another service on that channel\n", PING_REPLY_MS / 1000);
	else
		printf("  no pong within %d s: not a btconsole server (a serial adapter doesn't answer a ping)\n",
		       PING_REPLY_MS / 1000);
	return 0;
}

/* COUNT rounds a second apart, each its own connection. */
static int ping_rounds(const char *who, const struct opts *o, struct target *t, int mask, int count, int save)
{
	long ms, min = -1, max = 0, sum = 0;
	int k, pongs = 0;

	for (k = 0; k < count; k++) {
		if (k)
			Sleep(1000);
		if (ping_once(who, o, t, mask, save, &ms)) {
			pongs++;
			sum += ms;
			if (min < 0 || ms < min)
				min = ms;
			if (ms > max)
				max = ms;
		}
	}
	if (count > 1) {
		printf("%d pings, %d pongs", count, pongs);
		if (pongs)
			printf(", connect min/avg/max %ld/%ld/%ld ms", min, sum / pongs, max);
		printf("\n");
	}
	return pongs;
}

/* ---- main ---- */

/* ---- the key login (clientauth.h) ---- */

static struct client_auth cauth;
static int cauth_on;
static struct target *cur_target;

/*
 * The forwards logged in before the console took the keyboard: their login is this console's too,
 * by the token the box gave them (a box from 0.7.2), presented once, when the box has had our own
 * keys (all refused, or there were none) and hasn't logged us in by one.
 */
static int cauth_in, via_sent;

static void console_via(void)
{
	char osc[80];
	int n;

	if (!cauth_on || !cauth.done || cauth_in || via_sent || !fwd_token())
		return;
	via_sent = 1;
	n = snprintf(osc, sizeof(osc), LINK_AUTH_OSC "via=%s\a", fwd_token());
	if (n > 0 && (size_t)n < sizeof(osc))
		link_send(osc, (size_t)n);
}

/* The console's: the box's messages, answered in AUTH_OSC as they came. */
static void console_auth(const char *msg)
{
	char reply[1100], osc[1200];
	int n;

	if (!cauth_on)
		return;
	switch (ca_answer(&cauth, msg, reply, sizeof(reply))) {
	case CA_REPLY:
		if (!strcmp(reply, "none") && cauth.hint[0])
			fprintf(stderr, "\r\n[btconsole] %s\r\n", cauth.hint);
		n = snprintf(osc, sizeof(osc), LINK_AUTH_OSC "%s\a", reply);
		if (n > 0 && (size_t)n < sizeof(osc))
			link_send(osc, (size_t)n);
		console_via();	/* after "none": the forwards' token */
		break;
	case CA_OK:
		cauth_in = 1;
		if (verbose)
			fprintf(stderr, "\r\n[btconsole] logged in as %s with %s\r\n", cauth.user, reply);
		ca_wipe(&cauth);
		break;
	case CA_OFF:
		console_via();	/* a box that takes no keys still takes the forwards' token */
		break;
	default:
		break;
	}
}

/* A link report: it's btconsole serve, so the next connection logs in with a key (the hosts file's box=). */
static void saw_report(void)
{
	if (cur_target && cur_target->h.name[0] && !cur_target->h.box) {
		cur_target->h.box = 1;
		hosts_save(&cur_target->h);
	}
}

/* -I, or the hosts file's identity= for USER (~/ for the home directory); NULL: none. */
static const char *login_identity(const char *given, const struct host *h, const char *user)
{
	static char path[MAX_PATH + 300];
	const char *home = getenv("USERPROFILE");
	const char *ids[8], *id;
	int i;

	if (given)
		return given;
	for (i = 0; i < h->nidentity; i++)
		ids[i] = h->identity[i];
	id = ca_identity(ids, h->nidentity, user);
	if (id && (!strncmp(id, "~/", 2) || !strncmp(id, "~\\", 2)) && home) {
		char *c;

		snprintf(path, sizeof(path), "%s\\%s", home, id + 2);
		for (c = path; *c; c++)		/* one kind of separator, as Windows shows paths */
			if (*c == '/')
				*c = '\\';
		return path;
	}
	return id;
}

static void usage(FILE *f)
{
	fprintf(f, "usage: btconsole [options] NAME|ADDRESS [channel]   connect (\"~.\" at the start of a line quits)\n"
		   "       btconsole ping [-c N] [options] NAME|ADDRESS [channel]   is the console there? (no login)\n"
		   "       btconsole -L LOCAL:REMOTE[/udp] [-R BOX:LOCAL] [...] [-N] NAME|ADDRESS   the console, and\n"
		   "                                          ports forwarded to the box's localhost (-L) or from it\n"
		   "                                          to this computer's (-R); -N: the forwards only\n"
		   "       btconsole scan                     the devices Windows knows, and over what\n"
		   "       btconsole --list                   the hosts file, and the devices Windows knows\n"
		   "       btconsole --profiles               the BLE serial adapters it knows\n"
		   "       btconsole --version\n"
		   "Add the device first: Settings > Bluetooth & devices > Add device > Bluetooth > Show all devices\n"
		   "(a btconsole box while it is in pairing mode). It connects over RFCOMM (channel %d unless\n"
		   "given), or the GATT service when no classic address is known or with --no-rfcomm.\n"
		   "Logging in, as ssh (the box checks the user's ~/.ssh/authorized_keys):\n"
		   "  USER@NAME, -l, --login USER\n"
		   "                       log in as USER (default: the hosts file's user=, else your own name,\n"
		   "                       and the box's login prompt if no key works)\n"
		   "  -I, --identity FILE  offer this key first (default: the hosts file's identity=), then\n"
		   "                       ssh-agent's keys (OpenSSH for Windows), then ~/.ssh/id_ed25519 and\n"
		   "                       id_ecdsa. Ed25519 and ECDSA P-256; an encrypted key file through the agent\n"
		   "options:\n"
		   "  -k, --dmesg          a server run with --kmsg: start with the kernel log it has buffered\n"
		   "  --no-cr              don't send a CR on connecting\n"
		   "  --no-rfcomm          only the GATT service;  --no-ble: only RFCOMM\n"
		   "  --no-channel         LE through the service only (the only way here)\n"
		   "  -v, --verbose        say what it connected to and how (-vv: what is tried, when, and why\n"
		   "                       it failed; also BTCONSOLE_DEBUG=1). Keys typed are never shown, unless\n"
		   "                       BTCONSOLE_DEBUG_KEYS=1 is set: that shows passwords too\n"
		   "  -c, --count N        ping: N rounds (--all is taken, but here a box has one transport)\n"
		   "options for LE only (imply --no-rfcomm):\n"
		   "  -p, --profile NAME   the adapter's kind (default: found by its services)\n"
		   "  --service UUID --write UUID --notify UUID\n"
		   "                       an adapter it doesn't know: its service and characteristics\n"
		   "  -b, --baud N         Airconsole: set the serial line to N baud, 8N1\n"
		   "  --raw                Airconsole: plain bytes, no Telnet\n"
		   "  --pace MS            wait MS after each packet sent, for an adapter that drops pasted text\n"
		   "  --encrypt            ask for an encrypted link\n"
		   "  -r, --random         a random address (Windows knows the address type itself)\n"
		   "-L LOCAL:REMOTE: listen on 127.0.0.1 port LOCAL and carry each connection (or each UDP\n"
		   "sender) to port REMOTE on the box's localhost, as ssh -L does; /udp for UDP; PORT alone\n"
		   "for the same port at both ends; LOCAL 0 for a free port. Each one's port is on stderr\n"
		   "(127.0.0.1:PORT -> ...) before the console starts; they end with it. -N, --no-console:\n"
		   "the forwards only, until interrupted (Ctrl-C), each -L's local port on stdout once they're up.\n"
		   "The box's access list must give -L's port to this computer (btconsole devices allow --forward).\n"
		   "-R BOX:LOCAL: have the box listen on its localhost port BOX (1024 and up) and carry each\n"
		   "connection there to port LOCAL on this computer's localhost, as ssh -R does, e.g. a proxy for\n"
		   "the box's package manager; TCP only; PORT alone for the same port at both ends. If BOX is in\n"
		   "use on the box, btconsole stops and says so. Forwards go over RFCOMM only.\n"
		   "--forward-channel N: the box's RFCOMM channel for them, if it isn't %d.\n", DEFAULT_CHANNEL, DEFAULT_FORWARD_CHANNEL);
}

int main(int argc, char **argv)
{
	struct opts o;
	struct target t;
	struct fwd_listener fl[FWD_MAX_SPECS];
	struct fwd_spec rf[FWD_MAX_SPECS];
	int nrf = 0;
	const char *who = NULL, *chan = NULL, *s = NULL, *w = NULL, *n = NULL, *user = NULL, *identity = NULL;
	static char whobuf[256];
	int explicit;
	int i = 1, do_ping = 0, all = 0, count = 1, nfl = 0, no_console = 0, fchannel = DEFAULT_FORWARD_CHANNEL, received = 0, mask, tr;
	char buf[4096];
	static const char refused[] = "\r\nbtconsole: refused: ";
	char first[sizeof(refused) - 1];	/* the start of what came: a refusal is a failure */
	size_t nfirst = 0;
	WSADATA wsa;
	long ms;

	t_start = GetTickCount64();
	memset(&o, 0, sizeof(o));
	wincon_utf8(argc, &argv);
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) {
		printf("btconsole %s (Windows client)\n", VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "--list") || (!strcmp(argv[1], "-l") && argc == 2))	/* -l USER: the login */
		return list_hosts();
	if (!strcmp(argv[1], "--profiles")) {
		gatt_print_profiles(stdout);
		return 0;
	}
	if (!strcmp(argv[1], "scan")) {
		/* -a and -t SECONDS are the other platforms' scan options: Windows lists what it knows */
		for (i = 2; i < argc; i++)
			if (!strcmp(argv[i], "-t") && i + 1 < argc)
				i++;
			else if (strcmp(argv[i], "-a") && strcmp(argv[i], "--all")) {
				fprintf(stderr, "usage: btconsole scan\n");
				return 2;
			}
		return scan();
	}
	if (!strcmp(argv[1], "ping")) {
		do_ping = 1;
		i = 2;
	}
	for (; i < argc; i++) {
		const char *a = argv[i], **value = NULL;

		if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(stdout);
			return 0;
		} else if (a[0] == '-' && a[1] && a[1] != '-' && a[2] && strspn(a + 1, "kvN") == strlen(a + 1)) {
			/* -vv, -kv: short options that take no value, together */
			const char *q;

			for (q = a + 1; *q; q++)
				if (*q == 'v')
					verbose++;
				else if (*q == 'k')
					o.dmesg = 1;
				else if (!do_ping)
					no_console = 1;
				else {
					usage(stderr);
					return 2;
				}
			continue;
		}
		if (!strcmp(a, "-p") || !strcmp(a, "--profile"))
			value = &o.want.profile;
		else if (!strcmp(a, "--service"))
			value = &s;
		else if (!strcmp(a, "--write"))
			value = &w;
		else if (!strcmp(a, "--notify"))
			value = &n;
		else if ((!strcmp(a, "-b") || !strcmp(a, "--baud")) && i + 1 < argc)
			o.want.baud = atol(argv[++i]), o.le_only = 1;
		else if (!strcmp(a, "--pace") && i + 1 < argc)
			o.want.pace_ms = atoi(argv[++i]), o.le_only = 1;
		else if (!strcmp(a, "--raw"))
			o.want.raw = o.le_only = 1;
		else if (!strcmp(a, "--encrypt"))
			o.want.encrypt = o.le_only = 1;
		else if (!strcmp(a, "-r") || !strcmp(a, "--random"))
			o.le_only = 1;
		else if (!strcmp(a, "--no-rfcomm"))
			o.no_rfcomm = 1;
		else if (!strcmp(a, "--no-ble"))
			o.no_ble = 1;
		else if (!strcmp(a, "--no-channel"))
			;	/* the GATT service is the only way to LE here */
		else if (!strcmp(a, "--no-cr"))
			o.no_cr = 1;
		else if (!strcmp(a, "-k") || !strcmp(a, "--dmesg"))
			o.dmesg = 1;
		else if (!strcmp(a, "-v") || !strcmp(a, "--verbose"))
			verbose++;
		else if (!strcmp(a, "-vv"))
			verbose += 2;
		else if (do_ping && (!strcmp(a, "-c") || !strcmp(a, "--count"))) {
			if (++i >= argc || (count = atoi(argv[i])) < 1) {
				fprintf(stderr, "btconsole: --count takes a number, 1 or more\n");
				return 2;
			}
		} else if (do_ping && !strcmp(a, "--all"))
			all = 1;
		else if (!do_ping && (!strcmp(a, "-L") || !strcmp(a, "--forward")) && i + 1 < argc) {
			if (nfl == FWD_MAX_SPECS || fwd_parse(argv[++i], &fl[nfl++].spec) < 0) {
				fprintf(stderr, "btconsole: -L %s: LOCAL:REMOTE, LOCAL:REMOTE/udp or PORT (%d at most)\n", argv[i],
					FWD_MAX_SPECS);
				return 2;
			}
		} else if (!do_ping && (!strcmp(a, "-R") || !strcmp(a, "--reverse")) && i + 1 < argc) {
			if (nrf == FWD_MAX_SPECS || fwd_parse_reverse(argv[++i], &rf[nrf++]) < 0) {
				fprintf(stderr, "btconsole: -R %s: BOX:LOCAL or PORT, TCP, BOX 1024 and up (%d at most)\n", argv[i],
					FWD_MAX_SPECS);
				return 2;
			}
		} else if (!do_ping && (!strcmp(a, "-l") || !strcmp(a, "--login")) && i + 1 < argc) {
			user = argv[++i];
			if (!*user || strlen(user) > 32 || strchr(user, ' ')) {
				fprintf(stderr, "btconsole: -l %s: a user name\n", user);
				return 2;
			}
		} else if (!do_ping && (!strcmp(a, "-I") || !strcmp(a, "--identity")) && i + 1 < argc) {
			identity = argv[++i];
		} else if (!do_ping && (!strcmp(a, "-N") || !strcmp(a, "--no-console"))) {
			no_console = 1;
		} else if (!do_ping && !strcmp(a, "--forward-channel") && i + 1 < argc) {
			fchannel = atoi(argv[++i]);
			if (fchannel < 1 || fchannel > 30) {
				fprintf(stderr, "btconsole: --forward-channel: 1-30\n");
				return 2;
			}
		} else if (a[0] == '-' || (who && chan)) {
			usage(stderr);
			return 2;
		} else if (!who)
			who = a;
		else
			chan = a;
		if (value) {
			if (++i >= argc) {
				usage(stderr);
				return 2;
			}
			*value = argv[i];
			o.le_only = 1;
		}
	}
	if (!who) {
		if (do_ping)
			fprintf(stderr, "btconsole: ping which box? btconsole ping [-c N] NAME|ADDRESS\n"
				"  (btconsole --list shows the names)\n");
		else
			usage(stderr);
		return 2;
	}
	if (!do_ping && strchr(who, '@') && !is_address(who)) {	/* USER@NAME */
		const char *at = strrchr(who, '@');

		if (at == who || at - who > 32 || !at[1] || strlen(at + 1) >= sizeof(whobuf)) {
			fprintf(stderr, "btconsole: %s: USER@NAME\n", who);
			return 2;
		}
		snprintf(whobuf, sizeof(whobuf), "%s", at + 1);
		if (!user) {
			static char ubuf[33];

			snprintf(ubuf, sizeof(ubuf), "%.*s", (int)(at - who), who);
			user = ubuf;
		}
		who = whobuf;
	}
	if (chan) {
		o.channel = atoi(chan);
		if (o.channel < 1 || o.channel > 30) {
			fprintf(stderr, "btconsole: channel must be 1-30\n");
			return 2;
		}
	}
	if (o.le_only)
		o.no_rfcomm = 1;
	if (o.no_rfcomm && o.no_ble) {
		fprintf(stderr, "btconsole: --no-rfcomm and --no-ble leave nothing%s\n",
			o.le_only ? " (an option for LE only implies --no-rfcomm)" : "");
		return 2;
	}
	if (o.want.profile && !gatt_profile_exists(o.want.profile)) {
		fprintf(stderr, "btconsole: no profile \"%s\" (btconsole --profiles lists them)\n", o.want.profile);
		return 2;
	}
	if (o.want.pace_ms < 0 || o.want.pace_ms > 1000 || o.want.baud < 0) {
		fprintf(stderr, "btconsole: --pace takes 0-1000 ms, --baud a speed\n");
		return 2;
	}
	if (s || w || n) {
		if (!s || (!w && !n)) {
			fprintf(stderr, "btconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)\n");
			return 2;
		}
		if (gatt_parse_uuid(s, &o.want.service) < 0 || gatt_parse_uuid(w ? w : n, &o.want.write) < 0 ||
		    gatt_parse_uuid(n ? n : w, &o.want.notify) < 0) {
			fprintf(stderr, "btconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)\n");
			return 2;
		}
		o.want.custom = 1;
	}
	if (no_console && !nfl && !nrf) {
		fprintf(stderr, "btconsole: -N is for forwards only: it needs -L or -R\n");
		return 2;
	}
	if (no_console && (chan || o.dmesg)) {
		fprintf(stderr, "btconsole: -N goes on its own channel (--forward-channel), with no console for -k\n");
		return 2;
	}
	if (getenv("BTCONSOLE_DEBUG") || getenv("BLECONSOLE_DEBUG"))
		verbose = 2;
	gatt_verbose = verbose >= 2;
	/* what is typed, passwords too: never with -vv, only when asked for by name */
	wincon_debug = getenv("BTCONSOLE_DEBUG_KEYS") != NULL;
	client_verbose = wincon_verbose = verbose;
	setvbuf(stdout, NULL, _IONBF, 0);
	InitializeCriticalSection(&send_lock);
	if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
		fprintf(stderr, "btconsole: Winsock didn't start\n");
		return 1;
	}
	if (resolve(who, &o, &t) < 0)
		return 2;
	if ((nfl || nrf) && !t.classic[0]) {
		if (o.le_only)
			fprintf(stderr, "btconsole: -L and -R need a btconsole server over RFCOMM, not a BLE serial adapter\n");
		else
			fprintf(stderr, "btconsole: -L and -R forward over RFCOMM, and no classic address is known for %s\n", who);
		return 2;
	}
	cur_target = &t;
	if (!user && t.h.user[0])
		user = t.h.user;
	explicit = user != NULL;
	identity = login_identity(identity, &t.h, user);
	if (nfl || nrf)
		fwd_login(user, explicit, identity, t.classic);
	fwd_reverse(rf, nrf);
	if (no_console)
		return fwd_main(parse_address(t.classic), who, fchannel, fl, nfl);
	if ((nfl || nrf) && fwd_listen(fl, nfl))		/* the ports first: a taken one stops it here */
		return 1;
	mask = candidates(who, &o, &t);
	if (!mask)
		return 2;
	if (do_ping) {
		int pongs = 0;

		if (!all)
			return ping_rounds(who, &o, &t, mask, count, 1) ? 0 : 1;
		for (tr = T_RFCOMM; tr <= T_GATT; tr++)
			if (mask & (1 << tr)) {
				printf("over %s:\n", tr == T_RFCOMM ? "RFCOMM" : "the GATT service");
				pongs += ping_rounds(who, &o, &t, 1 << tr, count, 0);
			}
		return pongs ? 0 : 1;
	}

	tr = open_link(who, &o, &t, mask, &ms, 0);
	if (tr < 0)
		return 1;
	remember(&t, tr, ms);
	if (!verbose)
		;
	else if (tr == T_RFCOMM)
		fprintf(stderr, "[btconsole] connected to %s channel %d; ~. to quit\r\n", t.classic, t.channel);
	else
		fprintf(stderr, "[btconsole] connected to %s (%s, GATT %s); ~. to quit\r\n", link_dev->name,
			link_dev->address, gatt_profile());
	/* the console's key login, for btconsole serve: one that sent a link report before (box=), or when a
	 * user was named; not a serial adapter's, which would put it on its serial line. First the login, then
	 * the kernel log's marker, then the wake-up CR: the box takes them in that order. */
	if (!o.le_only && !t.h.profile[0] && (t.h.box || explicit)) {
		char first[1100], osc[1200];
		int k;

		ca_init(&cauth, user, explicit, t.classic, t.le >= 0 ? le_dev[t.le].address : NULL, "console", identity);
		cauth_on = 1;
		ca_first(&cauth, first, sizeof(first));
		k = snprintf(osc, sizeof(osc), LINK_AUTH_OSC "%s%s\a", first, nfl || nrf ? " forward=1" : "");
		if (k > 0 && (size_t)k < sizeof(osc))
			link_send(osc, (size_t)k);
	}
	wincon_auth = console_auth;
	wincon_report = saw_report;
	if (o.dmesg)
		link_send(KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	if (cauth_on)	/* ^U: a box before 0.7 takes the login as a typed user name; this kills it (sshkey.h AUTH_KILL) */
		link_send("\025", 1);
	if (!o.no_cr)
		link_send("\r", 1);
	if (nfl || nrf) {	/* beside the console: over RFCOMM, whichever way the console went (Windows has no LE channels) */
		/* they log in first: a password is asked before the console takes the keyboard */
		if (!fwd_start(parse_address(t.classic), who, fchannel, 1)) {
			fwd_announce(who, 0);
			console_via();	/* with no key to offer, the box is waiting for this already */
		}
	}
	wincon_setup("btconsole", link_send, link_hangup);
	if (wincon_start_input() < 0) {
		fprintf(stderr, "btconsole: no input thread\n");
		return 1;
	}
	for (;;) {
		int k = link_recv(buf, sizeof(buf), wincon_held() ? WINCON_FLUSH_MS : INFINITE);

		if (k < 0)
			break;
		if (k > 0) {
			size_t take = sizeof(first) - nfirst < (size_t)k ? sizeof(first) - nfirst : (size_t)k;

			memcpy(first + nfirst, buf, take);
			nfirst += take;
			received = 1;
			wincon_receive(buf, k);
		} else if (wincon_held()) {	/* an unfinished escape sequence: it wasn't one of ours */
			wincon_flush();
		}
	}
	if (wincon_quit)	/* the input thread is exiting the process */
		Sleep(INFINITE);
	wincon_restore();
	fprintf(stderr, verbose ? "\r\n[btconsole] connection closed\r\n" : "\r\n");
	/* as the Linux client: RFCOMM's a btconsole server, and nothing from it is a failure; a refusal is too */
	if (!received && tr == T_RFCOMM)
		fprintf(stderr, "  (before any output: is this computer paired with the server? Its log says why)\n");
	link_close();
	ExitProcess((received || tr != T_RFCOMM) && !(nfirst == sizeof(first) && !memcmp(first, refused, sizeof(first))) ? 0 : 1);
}
