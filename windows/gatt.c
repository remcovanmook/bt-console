// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole for Windows, Bluetooth LE (gatt.h): a BLE serial adapter (an Airconsole, an HM-10,
 * anything with a Nordic UART Service, ...) or a "btconsole serve" box through its GATT service.
 *
 * Windows' GATT functions for desktop programs (BluetoothGATT*, Windows 8 and later) only reach
 * devices Windows has added, each service through a device interface of its own. There is no scan
 * for that reason, and no say over the packet size: writes are 20 bytes, which every device takes.
 *
 * The profiles are those of src/ble-profiles.inc, Telnet for the Airconsole is src/telnet.c.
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
#include <string.h>

#include "../src/ble-profiles.h"
#include "../src/telnet.h"
#include "gatt.h"
#include "wincon.h"

#define CHUNK	20	/* ATT's default MTU less 3: the size the API doesn't tell us */

static const struct ble_profile profiles[] = {
#include "../src/ble-profiles.inc"
};
#define N_PROFILES (sizeof(profiles) / sizeof(profiles[0]))

/* "Is connected", as Device Manager and Settings show it for a Bluetooth device. */
DEFINE_DEVPROPKEY(KEY_IS_CONNECTED, 0x83da6326, 0x97a6, 0x4088, 0x94, 0x53, 0xa1, 0x92, 0x3f, 0x57, 0x3b, 0x29, 15);

static const GUID base_uuid = { 0, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };

int gatt_verbose;

static HANDLE service = INVALID_HANDLE_VALUE;
static BLUETOOTH_GATT_EVENT_HANDLE notify_ev;	/* subscribe's registration, for gatt_close */
static BTH_LE_GATT_CHARACTERISTIC write_char, notify_char;
static ULONG write_flags, flags_encrypted;
static int pace_ms;
static CRITICAL_SECTION send_lock, q_lock;
static HANDLE q_event;
static uint8_t q[65536];
static size_t q_len;
static struct telnet telnet;
static int use_telnet;
static char profile_name[40];

/* ---- UUIDs ---- */

int gatt_parse_uuid(const char *s, GUID *out)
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

static int no_answer(HRESULT hr)
{
	return (unsigned long)hr == 0x80070079 || (unsigned long)hr == 0x8007048f || (unsigned long)hr == 0x80650081;
}

static int needs_encryption(HRESULT hr)
{
	return (unsigned long)hr == 0x80650005 || (unsigned long)hr == 0x8065000f || (unsigned long)hr == 0x80650008;
}

static const char *hr_text(HRESULT hr)
{
	static char buf[300];

	switch ((unsigned long)hr) {
	case 0x80070079:	/* ERROR_SEM_TIMEOUT */
	case 0x8007048f:	/* ERROR_DEVICE_NOT_CONNECTED */
	case 0x80650081:	/* E_BLUETOOTH_ATT_UNKNOWN_ERROR: what a device that isn't there gives */
		return "no answer from the device (out of range, switched off, or connected to someone else)";
	}
	if (needs_encryption(hr))
		return "the device wants an encrypted link: remove it in Settings and add it again";
	if ((hr & 0xffff0000) == 0x80070000)
		return win_error(hr & 0xffff);
	snprintf(buf, sizeof(buf), "error 0x%08lx", (unsigned long)hr);
	return buf;
}

/* ---- profiles ---- */

static const struct ble_profile *profile_named(const char *name)
{
	size_t i;

	for (i = 0; i < N_PROFILES; i++)
		if (!_stricmp(profiles[i].name, name))
			return &profiles[i];
	return NULL;
}

int gatt_profile_exists(const char *name)
{
	return profile_named(name) != NULL;
}

void gatt_print_profiles(FILE *f)
{
	size_t k;

	for (k = 0; k < N_PROFILES; k++)
		fprintf(f, "%-11s %s\n            service %s\n", profiles[k].name, profiles[k].what, profiles[k].service);
}

/* ---- the LE devices Windows knows ---- */

int gatt_devices(struct ledev *out, int max)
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
		d->name[sizeof(d->name) - 1] = 0;
		plain_name(d->name);
		snprintf(d->path, sizeof(d->path), "%s", detail.d.DevicePath);
		d->inst = info.DevInst;
		n++;
	}
	SetupDiDestroyDeviceInfoList(set);
	return n;
}

int gatt_connected(const struct ledev *dev)
{
	DEVPROPTYPE type;
	BYTE v[8];
	ULONG size = sizeof(v);

	if (CM_Get_DevNode_PropertyW(dev->inst, &KEY_IS_CONNECTED, &type, v, &size, 0) != CR_SUCCESS ||
	    type != DEVPROP_TYPE_BOOLEAN)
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

#ifndef BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_CACHE
#define BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_CACHE 0x00000008
#endif

/* FLAGS: BLUETOOTH_GATT_FLAG_NONE asks the device when Windows has nothing cached, which opens a
 * link to it; BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_CACHE never does. */
static int device_services(const struct ledev *dev, BTH_LE_GATT_SERVICE *out, USHORT max, ULONG flags,
			   HRESULT *hr)
{
	HANDLE h = open_path(dev->path);
	USHORT n = 0;

	if (h == INVALID_HANDLE_VALUE) {
		*hr = HRESULT_FROM_WIN32(GetLastError());
		return -1;
	}
	*hr = BluetoothGATTGetServices(h, max, out, &n, flags);
	CloseHandle(h);
	return FAILED(*hr) ? -1 : n;
}

/*
 * What Windows has cached only: a link to the device just to label it would be opened and dropped,
 * and bluetoothd forgets a device paired over classic only when its LE link drops.
 */
const char *gatt_device_profile(const struct ledev *dev)
{
	static BTH_LE_GATT_SERVICE svc[64];
	HRESULT hr;
	int m = device_services(dev, svc, 64, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_CACHE, &hr), k;
	size_t p;

	for (p = 0; p < N_PROFILES; p++) {
		GUID g;

		gatt_parse_uuid(profiles[p].service, &g);
		for (k = 0; k < m; k++)
			if (same(&svc[k].ServiceUuid, &g))
				return profiles[p].name;
	}
	return NULL;
}

/* ---- the serial service ---- */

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

		if (gatt_verbose) {
			GUID g = le_guid(&c[i].CharacteristicUuid);

			fprintf(stderr, "[btconsole]   characteristic %s%s%s\n", guid_str(&g), writable ? " writable" : "",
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
static int find_service(const struct ledev *dev, const struct gatt_want *want, unsigned *flags)
{
	static BTH_LE_GATT_SERVICE svc[64];
	HRESULT hr;
	int n = device_services(dev, svc, 64, BLUETOOTH_GATT_FLAG_NONE, &hr), i;
	size_t p;

	*flags = 0;
	if (want->custom) {
		if (try_service(dev, &want->service, &want->write, &want->notify, 0)) {
			snprintf(profile_name, sizeof(profile_name), "custom");
			return 0;
		}
		fprintf(stderr, "btconsole: %s has no service %s with those characteristics\n", dev->name,
			guid_str(&want->service));
		return -1;
	}
	for (p = 0; p < N_PROFILES; p++) {
		GUID s, w, nt;

		if (want->profile && _stricmp(want->profile, profiles[p].name))
			continue;
		gatt_parse_uuid(profiles[p].service, &s);
		gatt_parse_uuid(profiles[p].write, &w);
		gatt_parse_uuid(profiles[p].notify, &nt);
		if (try_service(dev, &s, &w, &nt, 0)) {
			snprintf(profile_name, sizeof(profile_name), "%s", profiles[p].name);
			*flags = profiles[p].flags;
			return 0;
		}
	}
	if (want->profile) {
		fprintf(stderr, "btconsole: %s doesn't have the \"%s\" service\n", dev->name, want->profile);
		return -1;
	}
	/* An adapter we don't know: a service of its own with one characteristic to write to and one that notifies. */
	for (i = 0; i < n; i++) {
		GUID g = le_guid(&svc[i].ServiceUuid);

		if (svc[i].ServiceUuid.IsShortUuid && (g.Data1 == 0x1800 || g.Data1 == 0x1801))
			continue;
		if (try_service(dev, &g, NULL, NULL, 1)) {
			fprintf(stderr, "[btconsole] an adapter it doesn't know: trying its service %s\n", guid_str(&g));
			snprintf(profile_name, sizeof(profile_name), "guessed");
			return 0;
		}
	}
	if (n < 0) {
		fprintf(stderr, "btconsole: %s: listing its services failed: %s\n", dev->name, hr_text(hr));
		return -1;
	}
	fprintf(stderr, "btconsole: no serial service found on %s. It has:", dev->name);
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
		hr = BluetoothGATTSetCharacteristicValue(service, &write_char, &val.v, 0, write_flags | flags_encrypted);
		buf += k;
		n -= k;
		if (pace_ms)
			Sleep(pace_ms);
	}
	LeaveCriticalSection(&send_lock);
	if (FAILED(hr) && gatt_verbose)
		fprintf(stderr, "[btconsole] write: %s\r\n", hr_text(hr));
	return FAILED(hr) ? -1 : 0;
}

int gatt_send(const void *buf, size_t n)
{
	const uint8_t *p = buf;
	uint8_t enc[1024];
	int r = 0;

	if (!use_telnet)
		return raw_send(p, n);
	while (n > 0 && !r) {
		size_t k = n < sizeof(enc) / 2 ? n : sizeof(enc) / 2, e;

		EnterCriticalSection(&q_lock);	/* the Telnet state is shared with the receiving side */
		e = telnet_encode(&telnet, p, k, enc);
		LeaveCriticalSection(&q_lock);
		r = raw_send(enc, e);
		p += k;
		n -= k;
	}
	return r;
}

void gatt_hangup(void)
{
	if (service != INVALID_HANDLE_VALUE)
		CloseHandle(service);
}

void gatt_close(void)
{
	if (notify_ev) {
		BluetoothGATTUnregisterEvent(notify_ev, BLUETOOTH_GATT_FLAG_NONE);
		notify_ev = NULL;
	}
	if (service != INVALID_HANDLE_VALUE) {
		CloseHandle(service);
		service = INVALID_HANDLE_VALUE;
	}
	if (!q_event)
		return;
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

size_t gatt_receive(void *out, size_t len, DWORD ms)
{
	uint8_t *buf = out, reply[3 * 4096];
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
static int subscribe_again, restarted;

static int subscribe(const struct ledev *dev, int again, int last_try)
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
		fprintf(stderr, "btconsole: %s: no notifications: %s\n", dev->name, hr_text(hr));
		return -1;
	}
	notify_ev = ev;
	hr = BluetoothGATTGetDescriptors(service, &notify_char, 16, desc, &n, BLUETOOTH_GATT_FLAG_NONE);
	for (i = 0; SUCCEEDED(hr) && i < n; i++)
		if (desc[i].DescriptorType == ClientCharacteristicConfiguration)
			break;
	if (FAILED(hr) || i == n) {
		fprintf(stderr, "btconsole: %s: its notifying characteristic can't be switched on: %s\n", dev->name,
			FAILED(hr) ? hr_text(hr) : "no configuration descriptor");
		return -1;
	}
	memset(&v, 0, sizeof(v));
	v.DescriptorType = ClientCharacteristicConfiguration;
	if (notify_char.IsNotifiable)
		v.ClientCharacteristicConfiguration.IsSubscribeToNotification = TRUE;
	else
		v.ClientCharacteristicConfiguration.IsSubscribeToIndication = TRUE;
	hr = BluetoothGATTSetDescriptorValue(service, &desc[i], &v, flags_encrypted);
	if (needs_encryption(hr) && !flags_encrypted)
		hr = BluetoothGATTSetDescriptorValue(service, &desc[i], &v, BLUETOOTH_GATT_FLAG_CONNECTION_ENCRYPTED);
	/*
	 * "Cancelled", or "the device does not recognize the command": Windows and the box don't agree
	 * on the box's services at this moment. A box tells a bonded device that they may have changed
	 * when its server started again, and one behind bluetoothd after every session on the service,
	 * which it registers anew (src/bluez.c: register_again); Windows then reads them again, drops a
	 * write under way and refuses the handles it gave out before. A client that gives up here ends
	 * a session the box did start, the box registers again, and the next try meets the same. So
	 * gatt_open() starts over from the services, a few times. Not by the error's number alone:
	 * every failure but "no answer" and "wants encryption" is tried again.
	 */
	if (FAILED(hr) && !needs_encryption(hr) && !no_answer(hr) && !last_try) {
		if (gatt_verbose)
			fprintf(stderr, "[btconsole] turning notifications on failed (0x%08lx: %s)\n",
				(unsigned long)hr, hr_text(hr));
		subscribe_again = 1;
		return -1;
	}
	/*
	 * It worked after a failure: but the box may have had the write that failed here, and started
	 * a session then, whose first output (the link report, the login) nobody saw. Off, which ends
	 * the box's session whichever it was, and from the start once more for one that is seen whole.
	 */
	if (SUCCEEDED(hr) && again && !restarted) {
		BTH_LE_GATT_DESCRIPTOR_VALUE off;

		restarted = 1;
		memset(&off, 0, sizeof(off));
		off.DescriptorType = ClientCharacteristicConfiguration;
		if (SUCCEEDED(BluetoothGATTSetDescriptorValue(service, &desc[i], &off, flags_encrypted))) {
			if (gatt_verbose)
				fprintf(stderr, "[btconsole] notifications off, for a session from its start\n");
			subscribe_again = 1;
			return -1;
		}
	}
	if (FAILED(hr)) {
		fprintf(stderr, "btconsole: %s: turning notifications on failed: %s\n"
			"  (a btconsole server has to be in pairing mode when Windows adds it; its log says why)\n",
			dev->name, hr_text(hr));
		return -1;
	}
	return 0;
}

int gatt_open(const struct ledev *dev, const struct gatt_want *want, const char *saved)
{
	static int ready;
	struct gatt_want w = *want;
	unsigned flags;
	uint8_t hello[64];
	int attempt;

	if (!ready) {
		InitializeCriticalSection(&send_lock);
		InitializeCriticalSection(&q_lock);
		q_event = CreateEventA(NULL, TRUE, FALSE, NULL);
		ready = 1;
	}
	if (!w.profile && !w.custom && saved && *saved && profile_named(saved))
		w.profile = saved;
	for (attempt = 0; ; attempt++) {
		if (find_service(dev, &w, &flags) < 0)
			return -1;
		write_flags = write_char.IsWritableWithoutResponse && !((flags & BLE_WRITE_RSP) && write_char.IsWritable)
				      ? BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE : BLUETOOTH_GATT_FLAG_NONE;
		flags_encrypted = w.encrypt ? BLUETOOTH_GATT_FLAG_CONNECTION_ENCRYPTED : BLUETOOTH_GATT_FLAG_NONE;
		pace_ms = w.pace_ms;
		use_telnet = (flags & BLE_TELNET) && !w.raw;
		if (gatt_verbose)
			fprintf(stderr, "[btconsole] profile %s, write %s response%s\n", profile_name,
				write_flags ? "without" : "with", use_telnet ? ", Telnet" : "");
		subscribe_again = 0;
		if (!attempt)
			restarted = 0;
		if (subscribe(dev, attempt > 0, attempt >= 5) == 0)
			break;
		gatt_close();
		if (!subscribe_again)
			return -1;
		if (gatt_verbose)
			fprintf(stderr, "[btconsole] the service once more from the start (try %d)\n", attempt + 2);
		Sleep(2000);	/* the services anew, as Windows has them by then */
	}
	if (use_telnet)
		raw_send(hello, telnet_start(&telnet, w.baud, hello));
	return 0;
}

const char *gatt_profile(void)
{
	return profile_name;
}
