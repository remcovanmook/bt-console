/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * btconsole serve: one daemon, one console with one set of features, carried by its transports
 * (docs/DESIGN.md, "Plan: one daemon"). What its parts share.
 */
#ifndef BTCONSOLE_DAEMON_H
#define BTCONSOLE_DAEMON_H

#include <stdio.h>
#include <sys/types.h>

#include "adapter.h"

#define DEFAULT_CHANNEL		22
#define DEFAULT_MAX_SESSIONS	8
#define MAX_SESSIONS_LIMIT	1000

#ifndef SYSCONFDIR
#define SYSCONFDIR		"/etc"
#endif
#define DEFAULT_CONFIG		SYSCONFDIR "/btconsole/btconsole.conf"

/* The options, from the configuration file and then the command line (which wins). */
struct options {
	/* the console, on every transport */
	const char *adapter;		/* NULL: every adapter */
	struct adapter_sel sel;
	const char *storage;
	char **command;
	int insecure, max_sessions, winsize, kmsg_level;
	long idle_ms, first_input_ms;
	/* RFCOMM */
	int rfcomm, channel, sdp, connectable;
	/* the control socket */
	const char *control, *control_group;
};

extern struct options opt;

/* btconsole serve [options] [-- command]: argv[0] is "serve". */
int serve_main(int argc, char **argv);

/* What a reload or a request answers, a line at a time (control.c gives the client's). */
typedef void (*say_fn)(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- sessions (serve.c), on every transport together ---- */

int sessions_open(void);
/*
 * Start a session on sk for peer, unless --max-sessions are open: its process, or -1 (then sk
 * has been told why). The caller closes sk either way.
 */
pid_t session_start(int sk, const char *peer, const char *link, const char *transport);
/* End the sessions of one device; how many there were. */
int sessions_drop(const char *peer);
void sessions_status(say_fn say, void *ud);

/* Re-read the configuration and apply what changed; 0, or -1 if it didn't parse (nothing changed). */
int daemon_reload(say_fn say, void *ud);

/* ---- RFCOMM (rfcomm.c) ---- */

int rfcomm_start(void);
void rfcomm_stop(void);
/* After a reload: apply what changed between old and opt. */
void rfcomm_reload(const struct options *old, say_fn say, void *ud);
void rfcomm_status(say_fn say, void *ud);

/* ---- the control socket (control.c) ---- */

int control_start(void);
void control_stop(void);
/* The path the daemon listens on, and the CLI connects to (--control, or the default). */
const char *control_path(const char *given);
/* The CLI: send one request, print the answer; the exit status. */
int control_main(int argc, char **argv);

#endif
