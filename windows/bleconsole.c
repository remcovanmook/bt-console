// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * bleconsole for Windows: connect to a BLE serial adapter (an Airconsole, an HM-10, anything with
 * a Nordic UART Service, ...) or to a "bleconsole serve" box, and use it as a terminal.
 *
 *   bleconsole [options] NAME|ADDRESS    "~." at the start of a line quits
 *   bleconsole ping [-c N] NAME|ADDRESS  is a bleconsole server there? (no login)
 *   bleconsole --list                    %USERPROFILE%\.bleconsole\hosts and the devices Windows knows
 *
 * Add the device in Settings > Bluetooth & devices first: this uses Windows' GATT functions for
 * desktop programs (BluetoothGATT*, Windows 8 and later), which only reach devices Windows has
 * added, each service through a device interface of its own. There is no scan here for that
 * reason, and no say over the packet size: writes are 20 bytes, which every device takes.
 *
 * The profiles are those of src/ble-profiles.inc, Telnet for the Airconsole is src/telnet.c, and
 * the terminal is wincon.c, as for btconsole.exe.
 *
 * Build (on any host, with zig): see tools/cross-build.sh, or
 *   zig cc -target x86_64-windows-gnu -Os -s -o bleconsole.exe windows/bleconsole.c windows/wincon.c \
 *       src/term.c src/telnet.c -lsetupapi -lbluetoothapis -lcfgmgr32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpropdef.h>
#include <bthledef.h>
#include <bluetoothleapis.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/ble-profiles.h"
#include "../src/link.h"
#include "../src/telnet.h"
#include "wincon.h"

#ifndef VERSION
#define VERSION "0.1"
#endif
#define PING_MARKER	"\033]btconsole;ping\007"
#define KMSG_REPLAY_MARKER	"\033]btconsole;kmsg-replay\007"	/* src/kmsg.h */
#define PING_REPLY_MS	3000
#define CHUNK		20	/* ATT's default MTU less 3: the size the API doesn't tell us */
#define CHECK_MS	2000	/* how often to look whether the device is still connected */

static const struct ble_profile profiles[] = {
#include "../src/ble-profiles.inc"
};
#define N_PROFILES (sizeof(profiles) / sizeof(profiles[0]))

/* "Is connected", as Device Manager and Settings show it for a Bluetooth device. */
DEFINE_DEVPROPKEY(KEY_IS_CONNECTED, 0x83da6326, 0x97a6, 0x4088, 0x94, 0x53, 0xa1, 0x92, 0x3f, 0x57, 0x3b, 0x29, 15);

static const GUID base_uuid = { 0, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };

static HANDLE service = INVALID_HANDLE_VALUE;
static BLUETOOTH_GATT_EVENT_HANDLE notify_ev;	/* subscribe's registration, for close_console */
static BTH_LE_GATT_CHARACTERISTIC write_char, notify_char;
static ULONG write_flags;
static CRITICAL_SECTION send_lock, q_lock;
static HANDLE q_event;
static uint8_t q[65536];
static size_t q_len;
static struct telnet telnet;
static int use_telnet, debug;
static char profile_name[40];

/* ---- UUIDs ---- */

/* 4 or 8 hex digits for a Bluetooth SIG UUID, or the long form; 0 or -1. */
static int parse_uuid(const char *s, GUID *out)
{
	uint8_t b[16];
	int n = 0, hi = -1;
	const char *p;

	for (p = s; *p; p++) {
		int v;

		if (*p == '-')
			continue;
		if (!isxdigit((unsigned char)*p) || n == 16)
			return -1;
		v = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
		if (hi < 0) {
			hi = v;
		} else {
			b[n++] = (uint8_t)(hi << 4 | v);
			hi = -1;
		}
	}
	if (hi >= 0 || (n != 2 && n != 4 && n != 16))
		return -1;
	if (n < 16) {
		*out = base_uuid;
		out->Data1 = n == 2 ? (ULONG)(b[0] << 8 | b[1]) : (ULONG)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
		return 0;
	}
	out->Data1 = (ULONG)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	out->Data2 = (USHORT)(b[4] << 8 | b[5]);
	out->Data3 = (USHORT)(b[6] << 8 | b[7]);
	memcpy(out->Data4, b + 8, 8);
	return 0;
}

static GUID le_guid(const BTH_LE_UUID *u)
{
	GUID g = base_uuid;

	if (!u->IsShortUuid)
		return u->Value.LongUuid;
	g.Data1 = u->Value.ShortUuid;
	return g;
}

static int same(const BTH_LE_UUID *u, const GUID *g)
{
	GUID a = le_guid(u);

	return !memcmp(&a, g, sizeof(a));
}

static const char *guid_str(const GUID *g)
{
	static char buf[40];

	snprintf(buf, sizeof(buf), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1, g->Data2,
		 g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6],
		 g->Data4[7]);
	return buf;
}

static const char *hr_text(HRESULT hr)
{
	static char buf[300];

	switch ((unsigned long)hr) {
	case 0x80070079:	/* ERROR_SEM_TIMEOUT */
	case 0x8007048f:	/* ERROR_DEVICE_NOT_CONNECTED */
	case 0x80650081:	/* E_BLUETOOTH_ATT_UNKNOWN_ERROR: what a device that isn't there gives */
		return "no answer from the device (out of range, switched off, or connected to someone else)";
	case 0x80650005:
	case 0x8065000f:
	case 0x80650008:
		return "the device wants an encrypted link: remove it in Settings and add it again";
	}
	if ((hr & 0xffff0000) == 0x80070000)
		return win_error(hr & 0xffff);
	snprintf(buf, sizeof(buf), "error 0x%08lx", (unsigned long)hr);
	return buf;
}

/* ---- the LE devices Windows knows ---- */

struct ledev {
	char address[18];	/* AA:BB:CC:DD:EE:FF */
	char hex[13];		/* aabbccddeeff, as it appears in device paths */
	char name[256];
	char path[512];
	DEVINST inst;
};

static int le_devices(struct ledev *out, int max)
{
	HDEVINFO set = SetupDiGetClassDevsA(&GUID_BLUETOOTHLE_DEVICE_INTERFACE, NULL, NULL,
					    DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	SP_DEVICE_INTERFACE_DATA ifd;
	int n = 0;
	DWORD i;

	if (set == INVALID_HANDLE_VALUE)
		return -1;
	ifd.cbSize = sizeof(ifd);
	for (i = 0; n < max && SetupDiEnumDeviceInterfaces(set, NULL, &GUID_BLUETOOTHLE_DEVICE_INTERFACE, i, &ifd); i++) {
		union {
			SP_DEVICE_INTERFACE_DETAIL_DATA_A d;
			char space[sizeof(DWORD) + 512];
		} detail;
		SP_DEVINFO_DATA info;
		struct ledev *d = &out[n];
		WCHAR wname[256];
		char id[256], *p;
		int k;

		detail.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
		info.cbSize = sizeof(info);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &ifd, &detail.d, sizeof(detail), NULL, &info))
			continue;
		/* BTHLE\DEV_AABBCCDDEEFF\... */
		if (!SetupDiGetDeviceInstanceIdA(set, &info, id, sizeof(id), NULL))
			continue;
		p = strstr(id, "DEV_");
		if (!p)
			p = strstr(id, "Dev_");
		if (!p || strlen(p + 4) < 12)
			continue;
		for (k = 0; k < 12 && isxdigit((unsigned char)p[4 + k]); k++)
			d->hex[k] = (char)tolower((unsigned char)p[4 + k]);
		if (k < 12)
			continue;
		d->hex[12] = 0;
		snprintf(d->address, sizeof(d->address), "%.2s:%.2s:%.2s:%.2s:%.2s:%.2s", d->hex, d->hex + 2, d->hex + 4,
			 d->hex + 6, d->hex + 8, d->hex + 10);
		for (k = 0; d->address[k]; k++)
			d->address[k] = (char)toupper((unsigned char)d->address[k]);
		d->name[0] = 0;
		if (SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_FRIENDLYNAME, NULL, (BYTE *)wname, sizeof(wname), NULL))
			WideCharToMultiByte(CP_UTF8, 0, wname, -1, d->name, sizeof(d->name), NULL, NULL);
		snprintf(d->path, sizeof(d->path), "%s", detail.d.DevicePath);
		d->inst = info.DevInst;
		n++;
	}
	SetupDiDestroyDeviceInfoList(set);
	return n;
}

/* 1 connected, 0 not, -1 Windows doesn't say. */
static int is_connected(DEVINST inst)
{
	DEVPROPTYPE type;
	BYTE v[8];
	ULONG size = sizeof(v);

	if (CM_Get_DevNode_PropertyW(inst, &KEY_IS_CONNECTED, &type, v, &size, 0) != CR_SUCCESS || type != DEVPROP_TYPE_BOOLEAN)
		return -1;
	return v[0] != 0;
}

static HANDLE open_path(const char *path)
{
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			       0, NULL);

	if (h == INVALID_HANDLE_VALUE)
		h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	return h;
}

/* The device interface of one service of DEV: what characteristics are read and written through. */
static HANDLE open_service(const struct ledev *dev, const GUID *uuid)
{
	HDEVINFO set = SetupDiGetClassDevsA(uuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	SP_DEVICE_INTERFACE_DATA ifd;
	HANDLE h = INVALID_HANDLE_VALUE;
	DWORD i;

	if (set == INVALID_HANDLE_VALUE)
		return h;
	ifd.cbSize = sizeof(ifd);
	for (i = 0; h == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, NULL, uuid, i, &ifd); i++) {
		union {
			SP_DEVICE_INTERFACE_DETAIL_DATA_A d;
			char space[sizeof(DWORD) + 512];
		} detail;

		detail.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
		if (SetupDiGetDeviceInterfaceDetailA(set, &ifd, &detail.d, sizeof(detail), NULL, NULL) &&
		    win_contains(detail.d.DevicePath, dev->hex))
			h = open_path(detail.d.DevicePath);
	}
	SetupDiDestroyDeviceInfoList(set);
	return h;
}

static int device_services(const struct ledev *dev, BTH_LE_GATT_SERVICE *out, USHORT max, HRESULT *hr)
{
	HANDLE h = open_path(dev->path);
	USHORT n = 0;

	if (h == INVALID_HANDLE_VALUE) {
		*hr = HRESULT_FROM_WIN32(GetLastError());
		return -1;
	}
	*hr = BluetoothGATTGetServices(h, max, out, &n, BLUETOOTH_GATT_FLAG_NONE);
	CloseHandle(h);
	return FAILED(*hr) ? -1 : n;
}

/* ---- %USERPROFILE%\.bleconsole\hosts: "name address [profile]" ---- */

static void ble_dir(char *buf, size_t len)
{
	const char *home = getenv("USERPROFILE");

	if (!home || !*home)
		home = getenv("HOME");
	snprintf(buf, len, "%s\\.bleconsole", home ? home : ".");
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

/* The hosts file's entry for NAME (NULL: print them all); 1 if found. */
static int hosts_lookup(const char *want, char address[18], char *profile, size_t plen)
{
	char path[MAX_PATH], line[512], name[128], addr[32], prof[40];
	int n, found = 0, i;
	FILE *f;

	ble_dir(path, sizeof(path) - 8);
	strcat(path, "\\hosts");
	f = fopen(path, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');

		if (hash)
			*hash = 0;
		prof[0] = 0;
		n = sscanf(line, "%127s %31s %39s", name, addr, prof);
		if (n < 2 || !is_address(addr))
			continue;
		if (!want) {
			printf("  %-24s %s  %s\n", name, addr, prof);
			found++;
		} else if (!_stricmp(name, want)) {
			for (i = 0; i < 17; i++)
				address[i] = addr[i] == '-' ? ':' : (char)toupper((unsigned char)addr[i]);
			address[17] = 0;
			snprintf(profile, plen, "%s", prof);
			found = 1;
			break;
		}
	}
	fclose(f);
	return found;
}

static void hosts_add(const char *name, const char *addr, const char *comment)
{
	char dir[MAX_PATH], path[MAX_PATH + 8], clean[128];
	FILE *f;
	int i, fresh;

	for (i = 0; name[i] && i < 127; i++)
		clean[i] = isspace((unsigned char)name[i]) ? '-' : name[i];
	clean[i] = 0;
	ble_dir(dir, sizeof(dir));
	CreateDirectoryA(dir, NULL);
	snprintf(path, sizeof(path), "%s\\hosts", dir);
	fresh = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
	f = fopen(path, "a");
	if (!f)
		return;
	if (fresh)
		fputs("# bleconsole hosts: name  address  [profile]\n"
		      "# \"bleconsole NAME\" connects to ADDRESS. A name found among Windows' devices is added here.\n", f);
	fprintf(f, "%-16s %s    # %s\n", clean, addr, comment);
	fclose(f);
	fprintf(stderr, "[bleconsole] saved as \"%s\" in %s\n", clean, path);
}

static const struct ble_profile *profile_named(const char *name)
{
	size_t i;

	for (i = 0; i < N_PROFILES; i++)
		if (!_stricmp(profiles[i].name, name))
			return &profiles[i];
	return NULL;
}

static int list(void)
{
	static struct ledev dev[64];
	static BTH_LE_GATT_SERVICE svc[64];
	char dir[MAX_PATH];
	int n, i, k;
	size_t p;

	ble_dir(dir, sizeof(dir));
	printf("%s\\hosts:\n", dir);
	if (!hosts_lookup(NULL, NULL, NULL, 0))
		printf("  (none)\n");
	printf("Bluetooth LE devices Windows knows (connect by name, or a unique part of it):\n");
	n = le_devices(dev, 64);
	if (n <= 0)
		printf("  (none: add the device in Settings > Bluetooth & devices)\n");
	for (i = 0; i < n; i++) {
		const char *prof = "-";
		HRESULT hr;
		int m = device_services(&dev[i], svc, 64, &hr), c = is_connected(dev[i].inst);

		for (p = 0; p < N_PROFILES && *prof == '-'; p++) {
			GUID g;

			parse_uuid(profiles[p].service, &g);
			for (k = 0; k < m; k++)
				if (same(&svc[k].ServiceUuid, &g))
					prof = profiles[p].name;
		}
		printf("  %-24s %s  %-10s %s\n", dev[i].name[0] ? dev[i].name : "-", dev[i].address, prof,
		       c == 1 ? "connected" : "");
	}
	return 0;
}

/* WHO: an address, a name from the hosts file, or the name of a device Windows knows. */
static int resolve(const char *who, struct ledev *out, char *profile, size_t plen)
{
	static struct ledev dev[64];
	char address[18] = "";
	int n = le_devices(dev, 64), i, hit = -1, hits = 0;

	profile[0] = 0;
	if (is_address(who)) {
		for (i = 0; i < 17; i++)
			address[i] = who[i] == '-' ? ':' : (char)toupper((unsigned char)who[i]);
		address[17] = 0;
	} else {
		hosts_lookup(who, address, profile, plen);
	}
	if (address[0]) {
		for (i = 0; i < n; i++)
			if (!strcmp(dev[i].address, address)) {
				*out = dev[i];
				return 0;
			}
		fprintf(stderr, "bleconsole: Windows doesn't know a Bluetooth LE device %s\n"
			"  (add it in Settings > Bluetooth & devices; bleconsole --list shows what is known)\n", address);
		return -1;
	}
	for (i = 0; i < n; i++)
		if (!_stricmp(dev[i].name, who)) {
			hit = i;
			hits = 1;
			break;
		}
	if (!hits && strlen(who) >= 3)
		for (i = 0; i < n; i++)
			if (win_contains(dev[i].name, who)) {
				hit = i;
				hits++;
			}
	if (hits > 1) {
		fprintf(stderr, "bleconsole: \"%s\" matches several devices:", who);
		for (i = 0; i < n; i++)
			if (win_contains(dev[i].name, who))
				fprintf(stderr, " \"%s\"", dev[i].name);
		fprintf(stderr, "\n");
		return -1;
	}
	if (hits == 1) {
		*out = dev[hit];
		fprintf(stderr, "[bleconsole] %s: %s (%s)\n", who, dev[hit].name, dev[hit].address);
		hosts_add(who, dev[hit].address, dev[hit].name);
		return 0;
	}
	fprintf(stderr, "bleconsole: don't know \"%s\": not an address, not in the hosts file, not a device Windows knows\n"
		"  (add it in Settings > Bluetooth & devices; bleconsole --list shows what is known)\n", who);
	return -1;
}

/* ---- the serial service ---- */

struct want {
	const char *profile;
	GUID service, write, notify;
	int custom, raw;
	long baud;
};

/* The characteristics W and N of the service open as H; 1 if it has both. */
static int characteristics(HANDLE h, const GUID *w, const GUID *n, int guess)
{
	static BTH_LE_GATT_CHARACTERISTIC c[32];
	USHORT count = 0, i;
	int nw = 0, nn = 0;

	if (FAILED(BluetoothGATTGetCharacteristics(h, NULL, 32, c, &count, BLUETOOTH_GATT_FLAG_NONE)))
		return 0;
	for (i = 0; i < count; i++) {
		int writable = c[i].IsWritable || c[i].IsWritableWithoutResponse;
		int notifies = c[i].IsNotifiable || c[i].IsIndicatable;

		if (debug) {
			GUID g = le_guid(&c[i].CharacteristicUuid);

			fprintf(stderr, "[bleconsole]   characteristic %s%s%s\n", guid_str(&g), writable ? " writable" : "",
				notifies ? " notifies" : "");
		}
		if (writable && (guess || same(&c[i].CharacteristicUuid, w))) {
			write_char = c[i];
			nw++;
		}
		if (notifies && (guess || same(&c[i].CharacteristicUuid, n))) {
			notify_char = c[i];
			nn++;
		}
	}
	return guess ? nw == 1 && nn == 1 : nw && nn;
}

static int try_service(const struct ledev *dev, const GUID *s, const GUID *w, const GUID *n, int guess)
{
	HANDLE h = open_service(dev, s);

	if (h == INVALID_HANDLE_VALUE)
		return 0;
	if (characteristics(h, w, n, guess)) {
		service = h;
		return 1;
	}
	CloseHandle(h);
	return 0;
}

/* Find the serial service and its two characteristics; 0, or -1 having said why. */
static int find_service(const struct ledev *dev, const struct want *want, unsigned *flags)
{
	static BTH_LE_GATT_SERVICE svc[64];
	HRESULT hr;
	int n = device_services(dev, svc, 64, &hr), i;
	size_t p;

	*flags = 0;
	if (want->custom) {
		if (try_service(dev, &want->service, &want->write, &want->notify, 0)) {
			snprintf(profile_name, sizeof(profile_name), "custom");
			return 0;
		}
		fprintf(stderr, "bleconsole: %s has no service %s with those characteristics\n", dev->name,
			guid_str(&want->service));
		return -1;
	}
	for (p = 0; p < N_PROFILES; p++) {
		GUID s, w, nt;

		if (want->profile && _stricmp(want->profile, profiles[p].name))
			continue;
		parse_uuid(profiles[p].service, &s);
		parse_uuid(profiles[p].write, &w);
		parse_uuid(profiles[p].notify, &nt);
		if (try_service(dev, &s, &w, &nt, 0)) {
			snprintf(profile_name, sizeof(profile_name), "%s", profiles[p].name);
			*flags = profiles[p].flags;
			return 0;
		}
	}
	if (want->profile) {
		fprintf(stderr, "bleconsole: %s doesn't have the \"%s\" service\n", dev->name, want->profile);
		return -1;
	}
	/* An adapter we don't know: a service of its own with one characteristic to write to and one that notifies. */
	for (i = 0; i < n; i++) {
		GUID g = le_guid(&svc[i].ServiceUuid);

		if (svc[i].ServiceUuid.IsShortUuid && (g.Data1 == 0x1800 || g.Data1 == 0x1801))
			continue;
		if (try_service(dev, &g, NULL, NULL, 1)) {
			fprintf(stderr, "[bleconsole] an adapter it doesn't know: trying its service %s\n", guid_str(&g));
			snprintf(profile_name, sizeof(profile_name), "guessed");
			return 0;
		}
	}
	if (n < 0) {
		fprintf(stderr, "bleconsole: %s: listing its services failed: %s\n", dev->name, hr_text(hr));
		return -1;
	}
	fprintf(stderr, "bleconsole: no serial service found on %s. It has:", dev->name);
	for (i = 0; i < n; i++) {
		GUID g = le_guid(&svc[i].ServiceUuid);

		fprintf(stderr, " %s", guid_str(&g));
	}
	fprintf(stderr, "\n  If one of those is it, name it with --service, --write and --notify\n");
	return -1;
}

/* ---- sending and receiving ---- */

static int raw_send(const uint8_t *buf, size_t n)
{
	union {
		BTH_LE_GATT_CHARACTERISTIC_VALUE v;
		uint8_t space[sizeof(ULONG) + CHUNK];
	} val;
	HRESULT hr = S_OK;

	EnterCriticalSection(&send_lock);
	while (n > 0 && SUCCEEDED(hr)) {
		size_t k = n < CHUNK ? n : CHUNK;

		val.v.DataSize = (ULONG)k;
		memcpy(val.v.Data, buf, k);
		hr = BluetoothGATTSetCharacteristicValue(service, &write_char, &val.v, 0, write_flags);
		buf += k;
		n -= k;
	}
	LeaveCriticalSection(&send_lock);
	if (FAILED(hr) && debug)
		fprintf(stderr, "[bleconsole] write: %s\r\n", hr_text(hr));
	return FAILED(hr) ? -1 : 0;
}

static int ble_send(const void *buf, size_t n)
{
	const uint8_t *p = buf;
	uint8_t enc[1024];
	int r = 0;

	if (!use_telnet)
		return raw_send(p, n);
	while (n > 0 && !r) {
		size_t k = n < sizeof(enc) / 2 ? n : sizeof(enc) / 2;

		size_t e;

		EnterCriticalSection(&q_lock);	/* the Telnet state is shared with the receiving side */
		e = telnet_encode(&telnet, p, k, enc);
		LeaveCriticalSection(&q_lock);
		r = raw_send(enc, e);
		p += k;
		n -= k;
	}
	return r;
}

static void hangup(void)
{
	if (service != INVALID_HANDLE_VALUE)
		CloseHandle(service);
}

/* Done with this connection, to open it again (ping -c): notifications off, the service closed, the queue empty. */
static void close_console(void)
{
	if (notify_ev) {
		BluetoothGATTUnregisterEvent(notify_ev, BLUETOOTH_GATT_FLAG_NONE);
		notify_ev = NULL;
	}
	if (service != INVALID_HANDLE_VALUE) {
		CloseHandle(service);
		service = INVALID_HANDLE_VALUE;
	}
	EnterCriticalSection(&q_lock);
	q_len = 0;
	ResetEvent(q_event);
	LeaveCriticalSection(&q_lock);
}

/* Called by Windows on a thread of its own for each notification. */
static VOID CALLBACK on_value(BTH_LE_GATT_EVENT_TYPE type, PVOID param, PVOID ctx)
{
	const BLUETOOTH_GATT_VALUE_CHANGED_EVENT *e = param;
	size_t n;

	(void)ctx;
	if (type != CharacteristicValueChangedEvent || !e || !e->CharacteristicValue)
		return;
	n = e->CharacteristicValue->DataSize;
	EnterCriticalSection(&q_lock);
	if (n > sizeof(q) - q_len)
		n = sizeof(q) - q_len;	/* the terminal is 64 kB behind: drop */
	memcpy(q + q_len, e->CharacteristicValue->Data, n);
	q_len += n;
	LeaveCriticalSection(&q_lock);
	SetEvent(q_event);
}

/* Bytes that arrived, up to LEN, Telnet taken out; waits up to MS for the first. */
static size_t receive(uint8_t *buf, size_t len, DWORD ms)
{
	uint8_t reply[3 * 4096];
	size_t n, nreply = 0;

	WaitForSingleObject(q_event, ms);
	EnterCriticalSection(&q_lock);
	n = q_len < len ? q_len : len;
	memcpy(buf, q, n);
	memmove(q, q + n, q_len - n);
	q_len -= n;
	if (!q_len)
		ResetEvent(q_event);
	if (use_telnet && n)
		n = telnet_decode(&telnet, buf, n, reply, &nreply);
	LeaveCriticalSection(&q_lock);
	if (nreply)
		raw_send(reply, nreply);
	return n;
}

/* Turn notifications on, which is also what makes Windows connect. 0, or -1 having said why. */
static int subscribe(const struct ledev *dev)
{
	static BTH_LE_GATT_DESCRIPTOR desc[16];
	BLUETOOTH_GATT_VALUE_CHANGED_EVENT_REGISTRATION reg;
	BTH_LE_GATT_DESCRIPTOR_VALUE v;
	BLUETOOTH_GATT_EVENT_HANDLE ev;
	USHORT n = 0, i;
	HRESULT hr;

	reg.NumCharacteristics = 1;
	reg.Characteristics[0] = notify_char;
	hr = BluetoothGATTRegisterEvent(service, CharacteristicValueChangedEvent, &reg, on_value, NULL, &ev,
					BLUETOOTH_GATT_FLAG_NONE);
	if (FAILED(hr)) {
		fprintf(stderr, "bleconsole: %s: no notifications: %s\n", dev->name, hr_text(hr));
		return -1;
	}
	notify_ev = ev;
	hr = BluetoothGATTGetDescriptors(service, &notify_char, 16, desc, &n, BLUETOOTH_GATT_FLAG_NONE);
	for (i = 0; SUCCEEDED(hr) && i < n; i++)
		if (desc[i].DescriptorType == ClientCharacteristicConfiguration)
			break;
	if (FAILED(hr) || i == n) {
		fprintf(stderr, "bleconsole: %s: its notifying characteristic can't be switched on: %s\n", dev->name,
			FAILED(hr) ? hr_text(hr) : "no configuration descriptor");
		return -1;
	}
	memset(&v, 0, sizeof(v));
	v.DescriptorType = ClientCharacteristicConfiguration;
	if (notify_char.IsNotifiable)
		v.ClientCharacteristicConfiguration.IsSubscribeToNotification = TRUE;
	else
		v.ClientCharacteristicConfiguration.IsSubscribeToIndication = TRUE;
	hr = BluetoothGATTSetDescriptorValue(service, &desc[i], &v, BLUETOOTH_GATT_FLAG_NONE);
	if ((unsigned long)hr == 0x80650005 || (unsigned long)hr == 0x8065000f || (unsigned long)hr == 0x80650008)
		hr = BluetoothGATTSetDescriptorValue(service, &desc[i], &v, BLUETOOTH_GATT_FLAG_CONNECTION_ENCRYPTED);
	if (FAILED(hr)) {
		fprintf(stderr, "bleconsole: %s: turning notifications on failed: %s\n"
			"  (a bleconsole server has to be in pairing mode when Windows adds it; its log says why)\n",
			dev->name, hr_text(hr));
		return -1;
	}
	return 0;
}

static int open_console(const char *who, const struct want *want, struct ledev *dev)
{
	char saved[40];
	struct want w = *want;
	unsigned flags;
	uint8_t hello[64];

	if (resolve(who, dev, saved, sizeof(saved)) < 0)
		return -1;
	if (!w.profile && !w.custom && saved[0] && profile_named(saved))
		w.profile = saved;
	if (find_service(dev, &w, &flags) < 0)
		return -1;
	write_flags = write_char.IsWritableWithoutResponse && !((flags & BLE_WRITE_RSP) && write_char.IsWritable)
			      ? BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE : BLUETOOTH_GATT_FLAG_NONE;
	use_telnet = (flags & BLE_TELNET) && !w.raw;
	if (debug)
		fprintf(stderr, "[bleconsole] profile %s, write %s response%s\n", profile_name,
			write_flags ? "without" : "with", use_telnet ? ", Telnet" : "");
	if (subscribe(dev) < 0)
		return -1;
	if (use_telnet)
		raw_send(hello, telnet_start(&telnet, w.baud, hello));
	return 0;
}

/* One round: connect, ask, wait for the pong. 1 and the time to connect in MS if it answered, else 0. */
static int ping_once(const char *who, const struct want *want, long *ms)
{
	struct ledev dev;
	char line[512], desc[512], *pong;
	uint8_t buf[256];
	size_t len = 0, n;
	ULONGLONG t0 = GetTickCount64(), t1;

	if (open_console(who, want, &dev) < 0)
		return 0;
	t1 = GetTickCount64();
	*ms = (long)(t1 - t0);
	printf("connected to %s (%s, %s) in %llu ms\n", dev.name, dev.address, profile_name, t1 - t0);
	ble_send(PING_MARKER, sizeof(PING_MARKER) - 1);
	line[0] = 0;
	while (GetTickCount64() - t1 < PING_REPLY_MS && len < sizeof(line) - 1) {
		n = receive(buf, sizeof(buf) < sizeof(line) - 1 - len ? sizeof(buf) : sizeof(line) - 1 - len, 100);
		memcpy(line + len, buf, n);
		len += n;
		line[len] = 0;
		if ((pong = strstr(line, "btconsole-pong")) && strchr(pong, '\n')) {
			struct link_info none = LINK_UNKNOWN;

			describe_pong(pong, desc, sizeof(desc));
			printf("  pong in %llu ms: %s\n", GetTickCount64() - t1, desc);
			link_ping_line(pong, &none);
			return 1;
		}
	}
	printf("  no pong within %d s: not a bleconsole server (a serial adapter doesn't answer a ping)\n",
	       PING_REPLY_MS / 1000);
	return 0;
}

/* COUNT rounds a second apart, each its own connection, as bleconsole ping on Linux and macOS. */
static int ping(const char *who, const struct want *want, int count)
{
	long ms, min = -1, max = 0, sum = 0;
	int k, pongs = 0;

	for (k = 0; k < count; k++) {
		if (k)
			Sleep(1000);
		if (ping_once(who, want, &ms)) {
			pongs++;
			sum += ms;
			if (min < 0 || ms < min)
				min = ms;
			if (ms > max)
				max = ms;
		}
		close_console();
	}
	if (count > 1) {
		printf("%d pings, %d pongs", count, pongs);
		if (pongs)
			printf(", connect min/avg/max %ld/%ld/%ld ms", min, sum / pongs, max);
		printf("\n");
	}
	return pongs ? 0 : 1;
}

static void usage(FILE *f)
{
	fprintf(f, "usage: bleconsole [options] NAME|ADDRESS   connect (\"~.\" at the start of a line quits)\n"
		   "       bleconsole ping [-c N] NAME|ADDRESS is a bleconsole server there? (no login)\n"
		   "       bleconsole --list                   the hosts file and the devices Windows knows\n"
		   "       bleconsole --profiles               the adapters it knows\n"
		   "       bleconsole --version\n"
		   "Add the device in Settings > Bluetooth & devices first.\n"
		   "options:\n"
		   "  -p, --profile NAME   the adapter's kind (default: found by its services)\n"
		   "  --service UUID --write UUID --notify UUID\n"
		   "                       an adapter it doesn't know: its service and characteristics\n"
		   "  -b, --baud N         Airconsole: set the serial line to N baud, 8N1\n"
		   "  --raw                Airconsole: plain bytes, no Telnet\n"
		   "  --no-cr              don't send a CR on connecting\n"
		   "  -k, --dmesg          a bleconsole server run with --kmsg: start with the kernel\n"
		   "                       log it has buffered, not only new messages\n");
}

int main(int argc, char **argv)
{
	struct want want;
	struct ledev dev;
	const char *who = NULL, *s = NULL, *w = NULL, *n = NULL;
	int i = 1, do_ping = 0, count = 1, cr = 1, dmesg = 0, received = 0, was_connected = 0;
	ULONGLONG checked;
	uint8_t buf[4096];
	size_t k;

	memset(&want, 0, sizeof(want));
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) {
		printf("bleconsole %s (Windows client)\n", VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "--list") || !strcmp(argv[1], "-l") || !strcmp(argv[1], "scan"))
		return list();
	if (!strcmp(argv[1], "--profiles")) {
		for (k = 0; k < N_PROFILES; k++)
			printf("%-11s %s\n            service %s\n", profiles[k].name, profiles[k].what, profiles[k].service);
		return 0;
	}
	if (!strcmp(argv[1], "ping")) {
		do_ping = 1;
		i = 2;
	}
	for (; i < argc; i++) {
		const char *a = argv[i], **value = NULL;

		if (!strcmp(a, "-p") || !strcmp(a, "--profile"))
			value = &want.profile;
		else if (!strcmp(a, "--service"))
			value = &s;
		else if (!strcmp(a, "--write"))
			value = &w;
		else if (!strcmp(a, "--notify"))
			value = &n;
		else if (!strcmp(a, "-b") || !strcmp(a, "--baud")) {
			if (++i < argc)
				want.baud = atol(argv[i]);
		} else if (!strcmp(a, "--raw"))
			want.raw = 1;
		else if (!strcmp(a, "--no-cr"))
			cr = 0;
		else if (!strcmp(a, "-k") || !strcmp(a, "--dmesg"))
			dmesg = 1;
		else if (do_ping && (!strcmp(a, "-c") || !strcmp(a, "--count"))) {
			if (++i >= argc || (count = atoi(argv[i])) < 1) {
				fprintf(stderr, "bleconsole: --count takes a number, 1 or more\n");
				return 2;
			}
		}
		else if (a[0] == '-' || who) {
			usage(stderr);
			return 2;
		} else
			who = a;
		if (value) {
			if (++i >= argc) {
				usage(stderr);
				return 2;
			}
			*value = argv[i];
		}
	}
	if (!who || i > argc) {
		usage(stderr);
		return 2;
	}
	if (want.profile && !profile_named(want.profile)) {
		fprintf(stderr, "bleconsole: no profile \"%s\" (bleconsole --profiles lists them)\n", want.profile);
		return 2;
	}
	if (s || w || n) {
		if (!s || (!w && !n)) {
			fprintf(stderr, "bleconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)\n");
			return 2;
		}
		if (parse_uuid(s, &want.service) < 0 || parse_uuid(w ? w : n, &want.write) < 0 ||
		    parse_uuid(n ? n : w, &want.notify) < 0) {
			fprintf(stderr, "bleconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)\n");
			return 2;
		}
		want.custom = 1;
	}
	debug = wincon_debug = getenv("BLECONSOLE_DEBUG") != NULL;
	InitializeCriticalSection(&send_lock);
	InitializeCriticalSection(&q_lock);
	q_event = CreateEventA(NULL, TRUE, FALSE, NULL);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (do_ping)
		return ping(who, &want, count);

	if (open_console(who, &want, &dev) < 0)
		return 1;
	fprintf(stderr, "[bleconsole] connected to %s (%s, %s); ~. to quit\r\n", dev.name, dev.address, profile_name);
	wincon_setup("bleconsole", ble_send, hangup);
	if (dmesg)
		ble_send(KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	if (cr)
		ble_send("\r", 1);
	if (wincon_start_input() < 0) {
		fprintf(stderr, "bleconsole: no input thread\n");
		return 1;
	}
	checked = GetTickCount64();
	for (;;) {
		k = receive(buf, sizeof(buf), wincon_held() ? WINCON_FLUSH_MS : 500);
		if (k) {
			received = 1;
			wincon_receive(buf, k);
		} else if (wincon_held()) {	/* an unfinished escape sequence: it wasn't one of ours */
			wincon_flush();
		}
		/* Nothing tells us the device went away: ask now and then, once Windows has said it was there. */
		if (GetTickCount64() - checked >= CHECK_MS) {
			int c = is_connected(dev.inst);

			checked = GetTickCount64();
			if (c == 1)
				was_connected = 1;
			else if (c == 0 && was_connected)
				break;
		}
	}
	if (wincon_quit)	/* the input thread is exiting the process */
		Sleep(INFINITE);
	wincon_restore();
	fprintf(stderr, "\r\n[bleconsole] connection closed\r\n");
	if (!received)
		fprintf(stderr, "  (before any output: a bleconsole server only talks to a device paired in its pairing mode; its log says why)\n");
	ExitProcess(received ? 0 : 1);
}
