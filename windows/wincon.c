// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The Windows clients' side of the terminal (wincon.h). The console runs in its VT modes: what the
 * far end sends goes to the terminal as is, and keys arrive as the escape sequences a Linux terminal
 * would send. Terminal size works as in src/term.h: we answer CSI 18 t and send the CSI 48 reports
 * for mode 2048 ourselves.
 *
 * Keys the far end hasn't answered yet show in the cursor's shape, as term.h says.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/link.h"
#include "../src/term.h"
#include "wincon.h"

#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef DISABLE_NEWLINE_AUTO_RETURN
#define DISABLE_NEWLINE_AUTO_RETURN 0x0008
#endif

int wincon_debug, wincon_verbose;

void plain_name(char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s, d = (unsigned char)s[1];

		if (c < 0x20 || c == 0x7f)
			*s = '?';
		else if (c == 0xc2 && d >= 0x80 && d <= 0x9f)	/* the C1 controls, as UTF-8: 0x9b is CSI */
			s[0] = s[1] = '?';
	}
}
void (*wincon_auth)(const char *msg);
void (*wincon_report)(void);
static UINT first_out_cp;		/* the console's own, before wincon_utf8 */
volatile LONG wincon_quit;

static const char *prog = "btconsole";
static int (*con_send)(const void *buf, size_t n);
static void (*con_hangup)(void);
static HANDLE hin, hout;
static DWORD in_mode, out_mode;
static UINT in_cp, out_cp;
static int in_console, out_console, console_set;
static volatile LONG mode_2048;
static struct csi_scan scan = { .hold = 1 };
static struct link_scan ls;
static int link_shown = -1, link_done;
/* Windows says nothing of the link's encryption here: the server's report does */
static const struct link_info link_local_none = LINK_UNKNOWN;

/* Keys the far end hasn't answered yet: all below under out_lock, which also orders what we write. */
static CRITICAL_SECTION out_lock;
static HANDLE pending_ev;		/* auto-reset: keys went out with nothing pending before */
static int show_pending;		/* a console with VT output and keyboard input */
static int pending, pending_shown;
static ULONGLONG pending_since;
static int far_shape;			/* the cursor shape the far end last asked for (CSI Ps SP q), 0: the user's */
static struct out_track out_at;		/* where the output stream is */
static void cursor_shape(int shape);

void wincon_restore(void)
{
	if (!console_set)
		return;
	console_set = 0;
	if (show_pending) {	/* no waiting: a thread ExitProcess ended may have held it */
		int locked = TryEnterCriticalSection(&out_lock);

		pending = 0;	/* and the cursor stays as it was */
		if (pending_shown) {
			pending_shown = 0;
			cursor_shape(far_shape);
		}
		if (locked)
			LeaveCriticalSection(&out_lock);
	}
	if (in_console)
		SetConsoleMode(hin, in_mode);
	if (out_console)
		SetConsoleMode(hout, out_mode);
	SetConsoleCP(in_cp);
	SetConsoleOutputCP(out_cp);
}

static void out_raw(const void *buf, size_t n)
{
	DWORD w;
	const char *p = buf;

	while (n > 0 && WriteFile(hout, p, (DWORD)n, &w, NULL) && w > 0) {
		p += w;
		n -= w;
	}
}

static void cursor_shape(int shape)
{
	char seq[8];

	out_raw(seq, cursor_shape_seq(seq, shape));
}

/* What arrived goes out, under out_lock. */
static void out_bytes(const void *buf, size_t n)
{
	out_raw(buf, n);
	out_track(&out_at, buf, n);
}

/* Something arrived: the keys got through. Under out_lock. */
static void answered(void)
{
	pending = 0;
	if (pending_shown) {
		pending_shown = 0;
		cursor_shape(far_shape);	/* the stream was between sequences when it changed, and nothing came since */
	}
}

static DWORD WINAPI pending_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(pending_ev, INFINITE);
		for (;;) {
			ULONGLONG age;

			EnterCriticalSection(&out_lock);
			if (!pending || pending_shown) {
				LeaveCriticalSection(&out_lock);
				break;
			}
			age = GetTickCount64() - pending_since;
			if (age >= PENDING_MS) {
				if (out_between(&out_at)) {	/* else the far end stopped inside a sequence: leave it */
					pending_shown = 1;
					cursor_shape(pending_shape(far_shape));
				}
				LeaveCriticalSection(&out_lock);
				break;
			}
			LeaveCriticalSection(&out_lock);
			Sleep((DWORD)(PENDING_MS - age));
		}
	}
	return 0;
}

/* Keys going out. */
static void key_send(const char *buf, size_t n)
{
	if (show_pending) {
		EnterCriticalSection(&out_lock);
		if (!pending) {
			pending = 1;
			pending_since = GetTickCount64();
			SetEvent(pending_ev);
		}
		LeaveCriticalSection(&out_lock);
	}
	con_send(buf, n);
}

/* ---- terminal size (src/term.h) ---- */

static void send_size(int report)
{
	CONSOLE_SCREEN_BUFFER_INFO bi;
	char msg[64];
	int n, rows, cols;

	if (!out_console || !GetConsoleScreenBufferInfo(hout, &bi))
		return;
	rows = bi.srWindow.Bottom - bi.srWindow.Top + 1;
	cols = bi.srWindow.Right - bi.srWindow.Left + 1;
	if (rows <= 0 || cols <= 0)
		return;
	if (report == 48)
		n = snprintf(msg, sizeof(msg), "\033[48;%d;%d;0;0t", rows, cols);
	else
		n = snprintf(msg, sizeof(msg), "\033[8;%d;%dt", rows, cols);
	con_send(msg, n);
}

static int client_csi(void *ud, const struct csi *c)
{
	(void)ud;
	if (csi_cursor_shape(c) >= 0) {	/* the shape to go back to */
		far_shape = csi_cursor_shape(c);
		return 0;
	}
	if (!c->priv && !c->inter && c->final == 't' && c->nparam == 1 && c->param[0] == 18) {
		send_size(8);
		return 1;
	}
	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		InterlockedExchange(&mode_2048, c->final == 'h');
		if (c->final == 'h')
			send_size(48);
		return c->nparam == 1;	/* combined with other modes: let the terminal have those */
	}
	return 0;
}

/* ---- keyboard -> server, with "~." ---- */

/* Bytes typed; returns 1 when "~." was typed. */
static int typed(const char *buf, size_t n)
{
	static int at_line_start = 1, tilde;
	static struct esc_track et;
	char out[1024 * 2 + 2];
	size_t o = 0, i;

	if (wincon_debug) {
		fprintf(stderr, "[typed");
		for (i = 0; i < n; i++)
			fprintf(stderr, " %02x", (unsigned char)buf[i]);
		fprintf(stderr, " | line start %d, after ~ %d]\r\n", at_line_start, tilde);
	}

	for (i = 0; i < n; i++) {
		char c = buf[i];

		if (tilde) {
			tilde = 0;
			at_line_start = 0;
			if (c == '.') {
				key_send(out, o);
				return 1;
			}
			if (c != '~')
				out[o++] = '~';
		} else if (at_line_start && c == '~' && !et.state) {
			tilde = 1;
			continue;
		}
		out[o++] = c;
		if (!esc_track(&et, (uint8_t)c))
			at_line_start = (c == '\r' || c == '\n');
		if (o >= sizeof(out) - 2) {
			key_send(out, o);
			o = 0;
		}
	}
	if (o)
		key_send(out, o);
	return 0;
}

/*
 * "~." or the end of input: exit from here, and not by waking the main thread, which may be
 * blocked in something that doesn't wake up.
 */
static void stop(void)
{
	InterlockedExchange(&wincon_quit, 1);
	wincon_restore();
	fprintf(stderr, wincon_verbose ? "\r\n[%s] closed\r\n" : "\r\n", prog);
	fflush(stderr);
	con_hangup();
	ExitProcess(0);
}

static DWORD WINAPI input_thread(void *arg)
{
	(void)arg;
	if (!in_console) {	/* a pipe or file: bytes as they are */
		char buf[1024];
		DWORD n;

		while (ReadFile(hin, buf, sizeof(buf), &n, NULL) && n > 0)
			if (typed(buf, n))
				break;
		stop();
		return 0;
	}
	for (;;) {
		INPUT_RECORD rec[64];
		char buf[64 * 4 * 8];
		size_t o = 0;
		static WCHAR high;	/* first half of a surrogate pair */
		DWORD n, i;

		if (!ReadConsoleInputW(hin, rec, 64, &n))
			break;
		for (i = 0; i < n; i++) {
			if (rec[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
				if (mode_2048)
					send_size(48);
				continue;
			}
			if (rec[i].EventType != KEY_EVENT)
				continue;
			if (wincon_debug) {
				const KEY_EVENT_RECORD *k = &rec[i].Event.KeyEvent;

				fprintf(stderr, "[key %s vk=%02x scan=%02x char=U+%04X repeat=%u ctrl=%04lx]\r\n",
					k->bKeyDown ? "down" : "up  ", k->wVirtualKeyCode, k->wVirtualScanCode,
					(unsigned)k->uChar.UnicodeChar, k->wRepeatCount, (unsigned long)k->dwControlKeyState);
			}
			if (!rec[i].Event.KeyEvent.bKeyDown)
				continue;
			{
				WCHAR w[2], ch = rec[i].Event.KeyEvent.uChar.UnicodeChar;
				int len = 0, k, rep = rec[i].Event.KeyEvent.wRepeatCount;

				if (!ch) {	/* Ctrl+Space or Ctrl+2: NUL (Emacs' set-mark), as a terminal sends it */
					WORD vk = rec[i].Event.KeyEvent.wVirtualKeyCode;

					if ((rec[i].Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) &&
					    (vk == VK_SPACE || vk == '2') && o < sizeof(buf))
						buf[o++] = 0;
					continue;
				}
				if (ch >= 0xd800 && ch <= 0xdbff) {
					high = ch;
					continue;
				}
				if (ch >= 0xdc00 && ch <= 0xdfff) {
					if (!high)
						continue;
					w[len++] = high;
				}
				high = 0;
				w[len++] = ch;
				if (rep < 1)
					rep = 1;
				for (k = 0; k < rep && o + 8 < sizeof(buf); k++)
					o += WideCharToMultiByte(CP_UTF8, 0, w, len, buf + o, (int)(sizeof(buf) - o), NULL, NULL);
			}
		}
		if (o && typed(buf, o))
			break;
	}
	stop();
	return 0;
}

static BOOL WINAPI ctrl_handler(DWORD type)
{
	if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
		if (type == CTRL_C_EVENT)
			con_send("\003", 1);	/* when input processing gave it to us as a signal anyway */
		return TRUE;
	}
	wincon_restore();
	return FALSE;
}

void wincon_setup(const char *name, int (*send)(const void *buf, size_t n), void (*hangup)(void))
{
	prog = name;
	InitializeCriticalSection(&out_lock);
	con_send = send;
	con_hangup = hangup;
	hin = GetStdHandle(STD_INPUT_HANDLE);
	hout = GetStdHandle(STD_OUTPUT_HANDLE);
	in_console = GetConsoleMode(hin, &in_mode);
	out_console = GetConsoleMode(hout, &out_mode);
	in_cp = GetConsoleCP();
	out_cp = first_out_cp ? first_out_cp : GetConsoleOutputCP();
	console_set = 1;
	atexit(wincon_restore);
	SetConsoleCtrlHandler(ctrl_handler, TRUE);
	SetConsoleCP(CP_UTF8);
	SetConsoleOutputCP(CP_UTF8);
	if (out_console && !SetConsoleMode(hout, out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
					      DISABLE_NEWLINE_AUTO_RETURN))
		fprintf(stderr, "[%s] this console has no VT mode (Windows 10 1809 or later, or Windows Terminal, has)\r\n", prog);
	else if (out_console && in_console) {
		pending_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		show_pending = pending_ev && CreateThread(NULL, 0, pending_thread, NULL, 0, NULL);
	}
	if (in_console)
		SetConsoleMode(hin, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS |
				    (in_mode & ENABLE_QUICK_EDIT_MODE));
}

/* Windows' message for E, in UTF-8 (what the console shows, and the box takes): a buffer per thread */
const char *win_error(int e)
{
	static _Thread_local char buf[512];
	WCHAR w[256];

	if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, w,
			    sizeof(w) / sizeof(w[0]), NULL) ||
	    !WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), NULL, NULL))
		snprintf(buf, sizeof(buf), "error %d", e);
	buf[strcspn(buf, "\r\n")] = 0;
	return buf;
}

static void first_cp_restore(void)
{
	if (first_out_cp)
		SetConsoleOutputCP(first_out_cp);
}

void wincon_utf8(int argc, char ***argv)
{
	int n, i;
	WCHAR **w = CommandLineToArgvW(GetCommandLineW(), &n);
	char **u;

	first_out_cp = GetConsoleOutputCP();
	if (first_out_cp && SetConsoleOutputCP(CP_UTF8))
		atexit(first_cp_restore);
	else
		first_out_cp = 0;
	if (!w || n != argc || !(u = calloc(n + 1, sizeof(*u))))
		return;
	for (i = 0; i < n; i++) {
		int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);

		if (len <= 0 || !(u[i] = malloc(len)))
			return;
		WideCharToMultiByte(CP_UTF8, 0, w[i], -1, u[i], len, NULL, NULL);
	}
	*argv = u;
}

int wincon_start_input(void)
{
	return CreateThread(NULL, 0, input_thread, NULL, 0, NULL) ? 0 : -1;
}

#define RECEIVE_PIECE	4096

/*
 * The box's END_MARKER (src/session.h): the session is over, whatever Windows says of the link.
 * Through the GATT service it says nothing: the box drops the link, Windows makes a new one to a
 * bonded device by itself, and the client would sit at a session that ended. The marker may come
 * in pieces.
 */
static const char end_marker[] = "\033]btconsole;end\007";
static size_t end_at;
static int session_over;

static void end_scan(const char *buf, size_t n)
{
	size_t i;

	for (i = 0; i < n && !session_over; i++) {
		if (buf[i] == end_marker[end_at])
			end_at++;
		else
			end_at = buf[i] == end_marker[0];
		if (end_at == sizeof(end_marker) - 1)
			session_over = 1;
	}
}

static void receive_piece(const char *buf, size_t n)
{
	static char lbuf[RECEIVE_PIECE + LINK_SCAN_SLACK];
	static uint8_t obuf[RECEIVE_PIECE + LINK_SCAN_SLACK + CSI_SCAN_SLACK];
	int found = 0;

	end_scan(buf, n);

	n = link_scan_feed(&ls, buf, n, lbuf, &found);
	if (found & AUTH_FOUND) {
		char msg[200];

		while (link_scan_auth(&ls, msg, sizeof(msg)))
			if (wincon_auth)
				wincon_auth(msg);
	}
	if (found & LINK_FOUND) {
		if (wincon_report)
			wincon_report();
		link_news(prog, &link_local_none, ls.report, &link_shown);
		link_done = 1;
	} else if (!link_done && !ls.have && !ls.in_report) {
		link_news(prog, &link_local_none, NULL, &link_shown);	/* output, and no report before it */
		link_done = 1;
	}
	out_bytes(obuf, csi_feed(&scan, (uint8_t *)lbuf, n, obuf, client_csi, NULL));
}

void wincon_receive(const void *buf, size_t n)
{
	const char *p = buf;

	EnterCriticalSection(&out_lock);
	answered();
	while (n) {	/* the buffers above hold a piece of at most RECEIVE_PIECE */
		size_t k = n < RECEIVE_PIECE ? n : RECEIVE_PIECE;

		receive_piece(p, k);
		p += k;
		n -= k;
	}
	LeaveCriticalSection(&out_lock);
	if (session_over)
		stop();		/* as "~." does: the terminal back, the link closed, and out */
}

int wincon_held(void)
{
	return scan.len > 0 || (ls.have && !ls.in_report);
}

void wincon_flush(void)
{
	char lbuf[LINK_SCAN_SLACK];
	uint8_t obuf[LINK_SCAN_SLACK + CSI_SCAN_SLACK];
	size_t n;

	EnterCriticalSection(&out_lock);
	n = link_scan_flush(&ls, lbuf);
	out_bytes(obuf, csi_feed(&scan, (uint8_t *)lbuf, n, obuf, client_csi, NULL));
	out_bytes(obuf, csi_flush(&scan, obuf));
	LeaveCriticalSection(&out_lock);
}

/* Case-insensitive substring, ASCII only. */
int win_contains(const char *hay, const char *needle)
{
	size_t n = strlen(needle);

	for (; *hay; hay++)
		if (!_strnicmp(hay, needle, n))
			return 1;
	return 0;
}

void describe_pong(const char *line, char *out, size_t len)
{
	char host[128] = "?", version[64] = "?", up[32] = "?";
	long uptime = -1;
	int sessions = -1;
	const char *p;

	if ((p = strstr(line, "host=")))
		sscanf(p + 5, "%127s", host);
	plain_name(host);	/* the box's words, on this console */
	if (strstr(line, "enrolled=no")) {
		snprintf(out, len, "host %s (this computer isn't enrolled: it gets a passkey prompt first)", host);
		return;
	}
	if (strstr(line, "access=no")) {
		snprintf(out, len, "host %s (its access list gives this computer no console)", host);
		return;
	}
	if ((p = strstr(line, "version=")))
		sscanf(p + 8, "%63s", version);
	plain_name(version);
	if ((p = strstr(line, "uptime=")))
		uptime = strtol(p + 7, NULL, 10);
	if ((p = strstr(line, "sessions=")))
		sessions = atoi(p + 9);
	if (uptime >= 86400)
		snprintf(up, sizeof(up), "%ldd %ldh", uptime / 86400, uptime % 86400 / 3600);
	else if (uptime >= 3600)
		snprintf(up, sizeof(up), "%ldh %ldm", uptime / 3600, uptime % 3600 / 60);
	else if (uptime >= 0)
		snprintf(up, sizeof(up), "%ldm", uptime / 60);
	snprintf(out, len, "host %s, btconsole %s, up %s, %d session%s open", host, version, up, sessions,
		 sessions == 1 ? "" : "s");
}
