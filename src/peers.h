/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The peer table (docs/DESIGN.md, "The peer table"): for each device, its links (one per bearer),
 * its sessions on every transport, and what is stored for it; and the policies that are rules
 * over it. The daemon's one view of who is connected and why.
 *
 * Events come in from the kernel's links (links.c: up, down) and from the transports and the
 * session processes (a session started, a session ended). What the table decides goes out
 * through struct peers_env: disconnect a link, signal a session.
 */
#ifndef BTCONSOLE_PEERS_H
#define BTCONSOLE_PEERS_H

#include <sys/types.h>

#include "daemon.h"

#define PEERS_MAX		64	/* devices with a link or a session at once */
#define PEER_SESSIONS		16	/* sessions of one device */
#define PEER_FORWARDS		32	/* forwarded connections of one device */
#define CLASSIC_IDLE_MS		30000	/* a classic link with no session left is dropped after this */

/* Over which bearer a transport runs. */
enum bearer transport_bearer(enum transport t);
const char *transport_name(enum transport t);

/* What the table asks of the rest of the daemon; the tests give fakes. */
struct peers_env {
	/* Disconnect the device's link on this bearer, on adapter index (-1: not known). */
	void (*disconnect)(int index, const char *addr, enum bearer b);
	int (*kill)(pid_t pid, int sig);
};

void peers_init(const struct peers_env *env);

/* ---- events in ---- */

/* addr is the device's identity address, "AA:BB:CC:DD:EE:FF"; central: the box is central (LE). */
void peers_link_up(int index, const char *addr, enum bearer b, int central);
void peers_link_down(const char *addr, enum bearer b);
/* An adapter went away (unplugged, unbound): every link on it is down. */
void peers_adapter_gone(int index);

/*
 * May a session start on this transport for addr? 0, or -1 with why: too many sessions, the
 * service's one-session rule, or a link that is being dropped.
 */
int peers_may_start(const char *addr, enum transport t, char *why, size_t len);
/* A session process started: its link is up, whether or not the kernel's event came yet. */
void peers_session_started(const char *addr, enum transport t, pid_t pid);
/* A session process ended (reaped): 1 if it was one of ours. */
int peers_session_ended(pid_t pid);

/*
 * A forwarded connection (forward.c) opened on the device's classic link: it keeps the link from
 * being dropped as idle, as a session does. 0, or -1 with why. Closed: the idle policy runs again.
 */
int peers_forward_open(const char *addr, int le, char *why, size_t len);
void peers_forward_closed(const char *addr, int le);

/* ---- asking ---- */

int peers_sessions(void);			/* on every transport */
int peers_sessions_on(enum transport t);
int peers_sessions_of(const char *addr);
/* Each link that is up on bearer b: its adapter (-1: not known), device, and central (-1: not known). */
void peers_each_link(enum bearer b, void (*fn)(int index, const char *addr, int central, void *ud), void *ud);
/* End a device's sessions and drop its links; how many sessions there were. */
int peers_drop(const char *addr);
/* Signal every session (stopping). */
void peers_kill_all(int sig);
void peers_status(say_fn say, void *ud);

/* The invariants (docs/DESIGN.md): NULL, or the first one broken. For the tests. */
const char *peers_check(void);

#endif
