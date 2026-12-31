/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * How well a Bluetooth link is protected. The server knows best: the kernel's view of the link and
 * the keys bluetoothd (or btconsole serve's own backend) stored for the device, which say how it paired. It sends that to
 * the client in the pong and once at the start of a session, as an escape sequence the clients take
 * out of the output (and terminals ignore):
 *
 *	ESC ] btconsole;link link=le encryption=sc keysize=16 mitm=no addr=AA:BB:CC:DD:EE:FF BEL
 *
 * On a classic link also cipher=e0 or cipher=aes-ccm, when the box saw which one it got. One with E0
 * says encryption=legacy, however the devices paired: a client that doesn't know cipher= warns too.
 *
 * key=given says that the link's key was given to both sides (docs/LINK-KEYS.md), and doesn't come from
 * a pairing.
 *
 * addr= is the box's own address: a client that the system tells no address (macOS over LE) keeps
 * it with the box's entry, and signs no key login for another (clientauth.h).
 *
 * The clients add what they see themselves and warn, loudly, when a link isn't encrypted or only
 * weakly (README.md: "Encryption").
 */
#ifndef BTCONSOLE_LINK_H
#define BTCONSOLE_LINK_H

#include <stddef.h>
#include <stdint.h>

#define LINK_OSC	"\033]btconsole;link "	/* the report, then BEL */

struct link_info {
	int le;		/* 1: LE, 0: classic (BR/EDR), -1: not known */
	int encrypted;	/* 1, 0, -1: not known */
	int sc;		/* Secure Connections (P-256, and on a classic link AES-CCM): 1; less: 0; -1: not known */
	int mitm;	/* the pairing was authenticated (a passkey or numeric comparison): 1; Just Works: 0 */
	int keysize;	/* the encryption key's size in bytes; 0: not known */
	int cipher;	/* a classic link's: CIPHER_E0, CIPHER_CCM, or -1: not known (LE has only AES-CCM) */
	int given;	/* its key was given to both sides: 1; it was made in a pairing: 0; -1: not known */
	/* on the box only, never in a report: */
	int anyclient;	/* 1: that key is for any client: the device's address says nothing about who it is */
	char key[33];	/* the given key's name */
};

enum { CIPHER_E0, CIPHER_CCM };
#define LINK_UNKNOWN	{ -1, -1, -1, -1, 0, -1, -1, 0, "" }

/*
 * The key's type says how the devices paired, and not what a classic link is encrypted with: a
 * pairing over LE gives a P-256 key for the classic side too, also where one of the adapters has no
 * Secure Connections there, and the link then gets E0. So for what this end found out itself:
 * E0 isn't Secure Connections, and a cipher that wasn't seen isn't known to be.
 */
static inline void link_settle(struct link_info *li)
{
	if (li->le != 0 || li->encrypted == 0)
		return;
	if (li->cipher == CIPHER_E0)
		li->sc = 0;
	else if (li->cipher != CIPHER_CCM && li->sc == 1)
		li->sc = -1;
}

/* What the verdict is. */
enum { LINK_GOOD, LINK_WEAK, LINK_NONE, LINK_UNSURE };

#ifdef __linux__
/* ---- link.c: what this machine can find out itself ---- */
#include "bt.h"

/* One value of a GLib key file (bluetoothd's) into out; 0, or -1 when it isn't there. */
int keyfile_get(const char *path, const char *group, const char *key, char *out, size_t len);

/*
 * The kernel's view of the link from adapter DEV (hciN's N; -1: the adapter with address LOCAL) to
 * PEER: LE or classic as li->le says (-1: LE if there is one, else classic; li->le is set to what was
 * found). Sets encrypted, and sc and mitm for a FIPS-level link. 0, or -1 if there is no such link.
 * Needs no privileges.
 */
int link_kernel(int dev, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li);

/*
 * Which cipher the classic links of adapter DEV get. The kernel doesn't tell afterwards: the
 * controller says it once, as a link is encrypted, so this listens from before (a raw HCI socket;
 * no privileges, and nothing is sent). The socket, for a loop to call cipher_read() on, or -1.
 * link_kernel() looks what was heard up. A link encrypted before this began: not known.
 */
int cipher_watch(int dev);
/* Take in what the controller of DEV has said. 0, or -1: the adapter is gone, and so is its socket. */
int cipher_read(int dev);
void cipher_unwatch(int dev);
int cipher_watching(int dev);	/* its socket; -1: none */
/* A client, before it connects: every adapter there is. */
void cipher_watch_all(void);

/* One HCI event (from its packet type byte on), for MODES: by handle, CIPHER_* + 1, or 0: not known. */
#define CIPHER_HANDLES	0x0f00
void cipher_event(uint8_t modes[CIPHER_HANDLES], const uint8_t *p, size_t n);

/* What a connected L2CAP socket says: the link's security level and key size. Nothing for others. */
void link_socket(int fd, struct link_info *li);

/* What the stored keys say about the pairing: STORAGE/LOCAL/PEER/info, as bluetoothd keeps it. */
void link_keys(const char *storage, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li);

/* A client: what it sees of its own connected L2CAP or RFCOMM socket FD (the kernel's view, the socket's). */
void link_local(int fd, struct link_info *li);

/* The server: all of the above, as a report ("link=le encryption=sc keysize=16 mitm=no addr=BOX"). */
void link_describe(char *out, size_t len, const char *storage, int dev, const bdaddr_t *local,
		   const bdaddr_t *peer, int le, int fd);
void link_add_addr(char *out, size_t len, const bdaddr_t *local);

/*
 * The daemon's (given.c; weak, for what is built without it): sets LI's given, key and anyclient for the link
 * between the box's adapter LOCAL and the device PEER.
 */
void given_facts(struct link_info *li, const char *local, const char *peer) __attribute__((weak));

#endif

/* ---- linkreport.c: everywhere, the Windows clients included ---- */

/* A ping: a line on how the link is protected, from the pong and what we saw; a warning if it's weak. */
void link_ping_line(const char *pong, const struct link_info *local);

void link_format(const struct link_info *li, char *out, size_t len);
void link_parse(const char *report, struct link_info *li);

/* Add what the far end reported to what we saw ourselves. "Not encrypted" from either side wins. */
void link_merge(struct link_info *ours, const struct link_info *theirs);

/*
 * The verdict, with a short description (WHAT, e.g. "encrypted: Secure Connections, 16-byte key")
 * and, unless it's LINK_GOOD, what is wrong (WHY, a sentence or two).
 */
int link_verdict(const struct link_info *li, char *what, size_t wlen, char *why, size_t ylen);

/* The warning, on stderr, hard to miss: a box, in red where stderr is a terminal. CRLF line ends. */
void link_warn(int verdict, const char *why);

/*
 * A session: the server's REPORT (NULL: output came without one) and what we saw ourselves (LOCAL).
 * Says how the link is protected, or warns if it isn't, or only weakly; *SHOWN (start at -1) keeps
 * one warning of a kind from being repeated.
 */
/* The clients' -v: 1 says what happens, 2 (-vv) how; 0 prints only what went wrong. */
extern int client_verbose;

void link_news(const char *prog, const struct link_info *local, const char *report, int *shown);

/*
 * The clients: find the report, and the box's key-login messages (AUTH_OSC, sshkey.h: same
 * length, same start), in what the server sends. Feed it every chunk before anything else looks
 * at it; what isn't one of them is passed on in OUT (size: n + LINK_SCAN_SLACK), and *FOUND says
 * what was complete in it: LINK_FOUND (the report, in st->report) and AUTH_FOUND (link_scan_auth()
 * has them, in order).
 */
#define LINK_AUTH_OSC	"\033]btconsole;auth "	/* = AUTH_OSC */
enum { LINK_FOUND = 1, AUTH_FOUND = 2 };

struct link_scan {
	size_t have;		/* bytes of a prefix matched, or of the report after it */
	int in_report;		/* LINK_FOUND or AUTH_FOUND: in that message */
	int maybe;		/* which prefixes still match (LINK_FOUND | AUTH_FOUND) */
	char report[200];	/* the last link report */
	char cur[200];		/* the message coming in */
	char auth[4][200];	/* auth messages not yet taken */
	int nauth;
	char held[24];
};
#define LINK_SCAN_SLACK	sizeof(((struct link_scan *)0)->held)
size_t link_scan_feed(struct link_scan *st, const char *in, size_t n, char *out, int *found);
/* Pass on what was held back (a lone ESC, say), into OUT; how many bytes. */
size_t link_scan_flush(struct link_scan *st, char *out);
/* The next auth message the box sent (without AUTH_OSC and BEL), into OUT; 0 when there's none. */
int link_scan_auth(struct link_scan *st, char *out, size_t len);

#endif
