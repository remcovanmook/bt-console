/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_SESSION_H
#define BTCONSOLE_SESSION_H

/*
 * A client that sends this first gets one "btconsole-pong ..." line and no session (ping_check in
 * session.c). The same over RFCOMM and BLE.
 */
#define PING_MARKER	"\033]btconsole;ping\007"

/*
 * The last thing a session sends, when its program has exited (terminals ignore it). A client whose
 * OS doesn't say the channel closed (macOS, while the forwards' channels to the box stay open) ends on it.
 */
#define END_MARKER	"\033]btconsole;end\007"

/* serve options (see usage) */
extern int winsize_enabled;
extern int pubkey_enabled;	/* key logins: 0 with --no-pubkey */
extern long long idle_ms;
extern long long first_input_ms;

/* The first getty or login installed, as an argv with "{pty}" for the pty's name; NULL: none. */
char **default_command(void);

/*
 * Run one session on the connected stream socket SK for PEER (its address, for the log and the
 * enrolment list), with SESSIONS others open. LINK: how the link is protected (link_describe), for
 * the client; NULL: not known. BOX: the address of the adapter it came in on, which a key login
 * signs. Doesn't return: the process exits with the session.
 * SIGCHLD, SIGTERM, SIGHUP and SIGINT must be blocked.
 */
void session(int sk, const char *peer, const char *box, const char *link, char **command, int sessions)
	__attribute__((noreturn));

#endif
