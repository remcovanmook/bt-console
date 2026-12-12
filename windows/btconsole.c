// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole for Windows: connect to a btconsole server (or any RFCOMM serial port) and use it
 * as a terminal, in Windows Terminal or the console host (Windows 10 1809 or later).
 *
 *   btconsole NAME|ADDRESS [channel]     "~." at the start of a line quits
 *   btconsole -L LOCAL:REMOTE[/udp] NAME forward ports to the box's localhost (forward.c)
 *   btconsole --list                     %USERPROFILE%\.btconsole\hosts and the paired devices
 *
 * The default channel is 22, as for "btconsole serve". Pair the two first (Settings >
 * Bluetooth & devices); a name is looked up among the paired devices and saved to the hosts file.
 *
 * Winsock's Bluetooth sockets (AF_BTH) connect straight to an RFCOMM channel, so no COM port is
 * involved. The console runs in its VT modes: what the server sends goes to the terminal as is,
 * and keys arrive as the escape sequences a Linux terminal would send. Terminal size works as in
 * src/term.h: we answer CSI 18 t and send the CSI 48 reports for mode 2048 ourselves.
 *
 * Build (on any host, with zig): see tools/cross-build.sh, or
 *   zig cc -target x86_64-windows-gnu -Os -s -o btconsole.exe windows/btconsole.c windows/forward.c windows/wincon.c src/term.c -lws2_32
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2bth.h>
#include <windows.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/link.h"
#include "forward.h"
#include "wincon.h"

#ifndef VERSION
#define VERSION "0.1"
#endif
#define DEFAULT_CHANNEL 22
static SOCKET sk = INVALID_SOCKET;
static CRITICAL_SECTION send_lock;

static int send_all(const void *buf, size_t n)
{
	const char *p = buf;
	int r = 0;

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

/* A Bluetooth socket blocked in select() or recv() doesn't always wake up on shutdown: close it. */
static void hangup(void)
{
	closesocket(sk);
}

/* ---- %USERPROFILE%\.btconsole\hosts: "name address [channel]", as on Linux and macOS ---- */

static void btconsole_dir(char *buf, size_t len)
{
	const char *home = getenv("USERPROFILE");

	if (!home || !*home)
		home = getenv("HOME");
	snprintf(buf, len, "%s\\.btconsole", home ? home : ".");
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

static int hosts_each(int (*fn)(const char *name, const char *addr, int channel, void *ud), void *ud)
{
	char path[MAX_PATH], line[512], name[128], addr[32];
	int channel, n, r = 0;
	FILE *f;

	btconsole_dir(path, sizeof(path) - 8);
	strcat(path, "\\hosts");
	f = fopen(path, "r");
	if (!f)
		return 0;
	while (!r && fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');

		if (hash)
			*hash = 0;
		channel = -1;
		n = sscanf(line, "%127s %31s %d", name, addr, &channel);
		if (n >= 2 && is_address(addr))
			r = fn(name, addr, n == 3 ? channel : -1, ud);
	}
	fclose(f);
	return r;
}

struct lookup {
	const char *name;
	char *addr;
	int *channel;
};

static int lookup_fn(const char *name, const char *addr, int channel, void *ud)
{
	struct lookup *l = ud;

	if (_stricmp(name, l->name))
		return 0;
	snprintf(l->addr, 18, "%s", addr);
	if (channel > 0)
		*l->channel = channel;
	return 1;
}

static int print_fn(const char *name, const char *addr, int channel, void *ud)
{
	printf("  %-24s %s  channel %d\n", name, addr, channel > 0 ? channel : DEFAULT_CHANNEL);
	(*(int *)ud)++;
	return 0;
}

static void hosts_add(const char *name, const char *addr, int channel, const char *comment)
{
	char dir[MAX_PATH], path[MAX_PATH + 8], clean[128];
	FILE *f;
	int i, fresh;

	for (i = 0; name[i] && i < 127; i++)
		clean[i] = isspace((unsigned char)name[i]) ? '-' : name[i];
	clean[i] = 0;
	btconsole_dir(dir, sizeof(dir));
	CreateDirectoryA(dir, NULL);
	snprintf(path, sizeof(path), "%s\\hosts", dir);
	fresh = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
	f = fopen(path, "a");
	if (!f)
		return;
	if (fresh)
		fputs("# btconsole hosts: name  address  [channel]\n"
		      "# \"btconsole NAME\" connects to ADDRESS. A name found among the paired devices is added here.\n",
		      f);
	fprintf(f, "%-16s %s %d    # %s\n", clean, addr, channel, comment);
	fclose(f);
	fprintf(stderr, "[btconsole] saved as \"%s\" in %s\n", clean, path);
}

/* ---- paired devices, through bthprops.cpl (loaded at run time: no import library needed) ---- */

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
	BTH_ADDR addr;
	char name[248 * 3];
};

/* The paired devices, up to max; -1 if Bluetooth isn't available. */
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
		lib = LoadLibraryA("bthprops.cpl");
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
		if (!d.fAuthenticated)
			continue;
		for (i = 0; i < n && out[i].addr != d.Address; i++)
			;
		if (i < n || n == max)
			continue;
		out[n].addr = d.Address;
		WideCharToMultiByte(CP_UTF8, 0, d.szName, -1, out[n].name, sizeof(out[n].name), NULL, NULL);
		n++;
	} while (next(h, &d));
	done(h);
	return n;
}

static int list_hosts(void)
{
	struct paired dev[64];
	char dir[MAX_PATH], a[18];
	int n = 0, i, m;

	btconsole_dir(dir, sizeof(dir));
	printf("%s\\hosts:\n", dir);
	hosts_each(print_fn, &n);
	if (!n)
		printf("  (none)\n");
	printf("paired with this computer (connect by name, or a unique part of it):\n");
	m = paired_devices(dev, 64);
	if (m < 0)
		printf("  (Bluetooth isn't available)\n");
	else if (m == 0)
		printf("  (none)\n");
	for (i = 0; i < m; i++) {
		format_address(dev[i].addr, a);
		printf("  %-24s %s\n", dev[i].name, a);
	}
	return 0;
}

/* WHO: an address, a name from the hosts file, or a paired device's name (exact, or a unique part of 3+ characters). */
static int resolve(const char *who, char address[18], int *channel)
{
	struct lookup l = { who, address, channel };
	struct paired dev[64];
	int i, m, hit = -1, hits = 0;

	if (is_address(who)) {
		for (i = 0; i < 17; i++)
			address[i] = who[i] == '-' ? ':' : (char)toupper((unsigned char)who[i]);
		address[17] = 0;
		return 0;
	}
	if (hosts_each(lookup_fn, &l))
		return 0;
	m = paired_devices(dev, 64);
	for (i = 0; i < m; i++)
		if (!_stricmp(dev[i].name, who)) {
			hit = i;
			hits = 1;
			break;
		}
	if (hits == 0 && strlen(who) >= 3)
		for (i = 0; i < m; i++)
			if (win_contains(dev[i].name, who)) {
				hit = i;
				hits++;
			}
	if (hits > 1) {
		fprintf(stderr, "btconsole: \"%s\" matches several paired devices:", who);
		for (i = 0; i < m; i++)
			if (win_contains(dev[i].name, who))
				fprintf(stderr, " \"%s\"", dev[i].name);
		fprintf(stderr, "\n");
		return -1;
	}
	if (hits == 1) {
		format_address(dev[hit].addr, address);
		fprintf(stderr, "[btconsole] %s: %s (%s)\n", who, dev[hit].name, address);
		hosts_add(who, address, *channel, dev[hit].name);
		return 0;
	}
	fprintf(stderr, "btconsole: don't know \"%s\": not an address, not in the hosts file, not a paired device\n"
		"  (btconsole --list shows what is known)\n", who);
	return -1;
}

static void usage(FILE *f)
{
	fprintf(f, "usage: btconsole [-k] NAME|ADDRESS [channel]   connect (\"~.\" at the start of a line quits)\n"
		   "       btconsole ping [-c N] NAME|ADDRESS [channel]   is the console there? (no login)\n"
		   "       btconsole -L LOCAL:REMOTE[/udp] [-L ...] NAME|ADDRESS   forward ports to the box's localhost\n"
		   "       btconsole --list                    known hosts and paired devices\n"
		   "       btconsole --version\n"
		   "The default channel is %d. Pair this computer with the server first.\n"
		   "-k, --dmesg: start with the kernel log the server has buffered (a server run with\n"
		   "--kmsg; others show only new messages, or none).\n"
		   "-L LOCAL:REMOTE: listen on 127.0.0.1 port LOCAL and carry each connection (or each UDP\n"
		   "sender) to port REMOTE on the box's localhost, as ssh -L does; /udp for UDP; PORT alone\n"
		   "for the same port at both ends. The box's access list must give the port to this computer\n"
		   "(btconsole devices allow --forward). --forward-channel N: the box's RFCOMM channel for\n"
		   "it, if it isn't %d.\n", DEFAULT_CHANNEL, DEFAULT_FORWARD_CHANNEL);
}

/* ---- btconsole ping (see ping_check in src/btconsole.c) ---- */

#define PING_MARKER	"\033]btconsole;ping\007"
#define KMSG_REPLAY_MARKER	"\033]btconsole;kmsg-replay\007"	/* src/kmsg.h */
#define PING_REPLY_MS	3000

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

/* One round: 1 for a pong. Prints one line; *connect_ms is set on a pong. */
static int ping_once(const char *who, const char *address, int channel, long *connect_ms)
{
	SOCKADDR_BTH addr;
	ULONG on = TRUE;
	ULONGLONG t0, t1;
	char line[512], desc[512], *pong;
	int len = 0, e, records;
	SOCKET s;

	s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
	if (s == INVALID_SOCKET) {
		printf("btconsole: no Bluetooth socket: %s\n", win_error(WSAGetLastError()));
		return 0;
	}
	setsockopt(s, SOL_RFCOMM, SO_BTH_ENCRYPT, (const char *)&on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.addressFamily = AF_BTH;
	addr.btAddr = parse_address(address);
	addr.port = channel;
	t0 = GetTickCount64();
	if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
		e = WSAGetLastError();
		closesocket(s);
		t1 = GetTickCount64();
		if (sdp_ping(address, &records) == 0)
			printf("%s (%s): the box answers (SDP in %llu ms, %d Serial Port record%s), but channel %d doesn't: %s\n",
			       who, address, GetTickCount64() - t1, records, records == 1 ? "" : "s", channel, win_error(e));
		else
			printf("no answer from %s (%s): %s\n", who, address, win_error(e));
		return 0;
	}
	t1 = GetTickCount64();
	printf("connected to %s (%s) channel %d in %llu ms\n", who, address, channel, t1 - t0);
	send(s, PING_MARKER, sizeof(PING_MARKER) - 1, 0);
	line[0] = 0;
	while (GetTickCount64() - t1 < PING_REPLY_MS && len < (int)sizeof(line) - 1) {
		fd_set rd;
		struct timeval tv = { 0, 100000 };
		int n;

		FD_ZERO(&rd);
		FD_SET(s, &rd);
		if (select(0, &rd, NULL, NULL, &tv) <= 0)
			continue;
		n = recv(s, line + len, (int)sizeof(line) - 1 - len, 0);
		if (n <= 0)
			break;
		len += n;
		line[len] = 0;
		if ((pong = strstr(line, "btconsole-pong")) && strchr(pong, '\n')) {
			ULONGLONG t2 = GetTickCount64();

			struct link_info none = LINK_UNKNOWN;

			closesocket(s);
			describe_pong(pong, desc, sizeof(desc));
			printf("  pong in %llu ms: %s\n", t2 - t1, desc);
			link_ping_line(pong, &none);
			*connect_ms = (long)(t1 - t0);
			return 1;
		}
		if (strstr(line, "too many sessions"))
			break;
	}
	closesocket(s);
	if (strstr(line, "too many sessions"))
		printf("  btconsole answers, but all its sessions are in use\n");
	else
		printf("  no pong within %d s: an older btconsole, or another service on that channel\n",
		       PING_REPLY_MS / 1000);
	return 0;
}

static int ping_main(int argc, char **argv)
{
	WSADATA wsa;
	char address[18];
	int count = 1, channel = DEFAULT_CHANNEL, channel_arg = 0, i = 1, pongs = 0;
	long ms, min = -1, max = 0, sum = 0;

	if (i + 1 < argc && (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--count"))) {
		count = atoi(argv[i + 1]);
		i += 2;
	}
	if (i >= argc || argv[i][0] == '-' || count < 1 || argc > i + 2) {
		fprintf(stderr, "usage: btconsole ping [-c COUNT] NAME|ADDRESS [channel]\n");
		return 2;
	}
	if (i + 1 < argc) {
		channel_arg = atoi(argv[i + 1]);
		if (channel_arg < 1 || channel_arg > 30) {
			fprintf(stderr, "btconsole: channel must be 1-30\n");
			return 2;
		}
		channel = channel_arg;
	}
	if (resolve(argv[i], address, &channel) < 0)
		return 2;
	if (channel_arg)
		channel = channel_arg;
	if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
		fprintf(stderr, "btconsole: Winsock didn't start\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int k = 0; k < count; k++) {
		if (k)
			Sleep(1000);
		if (ping_once(argv[i], address, channel, &ms)) {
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
	return pongs ? 0 : 1;
}

int main(int argc, char **argv)
{
	SOCKADDR_BTH addr;
	WSADATA wsa;
	char address[18], buf[4096];
	int channel = DEFAULT_CHANNEL, channel_arg = 0, received = 0, dmesg = 0, e;
	struct fwd_listener fl[FWD_MAX_SPECS];
	int nfl = 0, fchannel = DEFAULT_FORWARD_CHANNEL;
	ULONG on = TRUE;

	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) {
		printf("btconsole %s (Windows client)\n", VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "--list") || !strcmp(argv[1], "-l"))
		return list_hosts();
	if (!strcmp(argv[1], "ping"))
		return ping_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "-k") || !strcmp(argv[1], "--dmesg")) {
		dmesg = 1;
		argc--;
		argv++;
	}
	/* -L LOCAL:REMOTE[/udp] (several), --forward-channel N: forward ports instead of a console */
	while (argc > 2 && (!strcmp(argv[1], "-L") || !strcmp(argv[1], "--forward") ||
			    !strcmp(argv[1], "--forward-channel"))) {
		if (!strcmp(argv[1], "--forward-channel")) {
			fchannel = atoi(argv[2]);
			if (fchannel < 1 || fchannel > 30) {
				fprintf(stderr, "btconsole: --forward-channel: 1-30\n");
				return 2;
			}
		} else if (nfl == FWD_MAX_SPECS || fwd_parse(argv[2], &fl[nfl++].spec) < 0) {
			fprintf(stderr, "btconsole: -L %s: LOCAL:REMOTE, LOCAL:REMOTE/udp or PORT (%d at most)\n", argv[2],
				FWD_MAX_SPECS);
			return 2;
		}
		argc -= 2;
		argv += 2;
	}
	if (argc < 2 || argv[1][0] == '-' || argc > 3 || (nfl && (argc != 2 || dmesg))) {
		usage(stderr);
		return 2;
	}
	if (argc == 3) {
		channel_arg = atoi(argv[2]);
		if (channel_arg < 1 || channel_arg > 30) {
			fprintf(stderr, "btconsole: channel must be 1-30\n");
			return 2;
		}
		channel = channel_arg;
	}
	wincon_debug = getenv("BTCONSOLE_DEBUG") != NULL;
	if (resolve(argv[1], address, &channel) < 0)
		return 2;
	if (channel_arg)
		channel = channel_arg;

	if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
		fprintf(stderr, "btconsole: Winsock didn't start\n");
		return 1;
	}
	if (nfl)
		return fwd_main(parse_address(address), argv[1], fchannel, fl, nfl);
	InitializeCriticalSection(&send_lock);
	sk = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
	if (sk == INVALID_SOCKET) {
		e = WSAGetLastError();
		fprintf(stderr, "btconsole: no Bluetooth socket: %s\n  (is Bluetooth on, with an adapter?)\n", win_error(e));
		return 1;
	}
	/* The server only talks to bonded devices over an encrypted link. */
	setsockopt(sk, SOL_RFCOMM, SO_BTH_ENCRYPT, (const char *)&on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.addressFamily = AF_BTH;
	addr.btAddr = parse_address(address);
	addr.port = channel;
	if (connect(sk, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
		e = WSAGetLastError();
		fprintf(stderr, "btconsole: connect to %s channel %d: %s\n", address, channel, win_error(e));
		if (e == WSAETIMEDOUT || e == WSAEHOSTDOWN || e == WSAEHOSTUNREACH)
			fprintf(stderr, "  (out of range, or the device isn't connectable)\n");
		else if (e == WSAECONNREFUSED)
			fprintf(stderr, "  (nothing listens on that channel)\n");
		else if (e == WSAEACCES || e == WSAECONNRESET || e == WSAECONNABORTED)
			fprintf(stderr, "  (pair the devices first)\n");
		else if (e == WSAENETDOWN)
			fprintf(stderr, "  (Bluetooth is off)\n");
		return 1;
	}
	fprintf(stderr, "[btconsole] connected to %s channel %d; ~. to quit\r\n", address, channel);

	wincon_setup("btconsole", send_all, hangup);
	if (dmesg)
		send_all(KMSG_REPLAY_MARKER, sizeof(KMSG_REPLAY_MARKER) - 1);
	send_all("\r", 1);
	if (wincon_start_input() < 0) {
		fprintf(stderr, "btconsole: no input thread\n");
		return 1;
	}

	for (;;) {
		fd_set rd;
		struct timeval tv = { 0, WINCON_FLUSH_MS * 1000 };
		int r, n;

		FD_ZERO(&rd);
		FD_SET(sk, &rd);
		r = select(0, &rd, NULL, NULL, wincon_held() ? &tv : NULL);
		if (r == SOCKET_ERROR)
			break;
		if (r == 0) {	/* an unfinished escape sequence: it wasn't one of ours */
			wincon_flush();
			continue;
		}
		n = recv(sk, buf, sizeof(buf), 0);
		if (n <= 0)
			break;
		received = 1;
		wincon_receive(buf, n);
	}
	if (wincon_quit) {	/* the input thread is exiting the process */
		Sleep(INFINITE);
	}
	wincon_restore();
	fprintf(stderr, "\r\n[btconsole] connection closed\r\n");
	if (!received)
		fprintf(stderr, "  (before any output: is this computer paired with the server? Its log says why)\n");
	closesocket(sk);
	ExitProcess(received ? 0 : 1);
}
