/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * btconsole serve: one daemon, one console with one set of features, carried by its transports
 * (docs/DESIGN.md, "Plan: one daemon"). What its parts share.
 */
#ifndef BTCONSOLE_DAEMON_H
#define BTCONSOLE_DAEMON_H

#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "adapter.h"

#define DEFAULT_CHANNEL		22
#define DEFAULT_PSM		0xc3
#define ADV_MIN_MS		100	/* the LE advertising interval: a client's connection waits for one */
#define ADV_MAX_MS		150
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
	int want;			/* --backend: -1 either, or the one (enum backend) */
	char **command;
	int insecure, max_sessions, winsize, kmsg_level;
	int pubkey;			/* key logins (--no-pubkey: 0) */
	long long idle_ms, first_input_ms;
	/* RFCOMM */
	int rfcomm, channel, sdp, connectable;
	/* BLE: the L2CAP channel's PSM (0: none), the advertised name (NULL: the adapter's) */
	int ble, psm;
	/* the LE connection interval asked of the devices that connect, in 1.25 ms units (0: the adapter's own) */
	int le_int_min, le_int_max;
	const char *name;
	/* pairing mode: the button (DEVICE[:KEY]) that opens it, held for hold_ms; an LED; the window */
	const char *button, *led;
	int grab;
	long long hold_ms;
	unsigned pairing_window;
	int pairing_classic;	/* the button opens it discoverable over classic too */
	/* on the air only when asked for (ondemand.h): for how long, and also as the machine starts */
	int on_demand, on_demand_boot;
	unsigned on_demand_window;
	/* the control socket */
	const char *control, *control_group;
	/* forwarding: the classic L2CAP PSM, the RFCOMM channel and the LE PSM (0: none) */
	int forward_psm, forward_channel, forward_le_psm;
};

extern struct options opt;

/*
 * Chosen at startup: bluetoothd if it is on the system bus, else our own (own.c). The share
 * backend (share.c) is taken only when asked for: the adapter is then shared with other programs.
 */
enum backend { BACKEND_OWN, BACKEND_BLUETOOTHD, BACKEND_SHARE };
extern enum backend backend;

/* btconsole serve [options] [-- command]: argv[0] is "serve". */
int serve_main(int argc, char **argv);

enum bearer { BEARER_CLASSIC, BEARER_LE, N_BEARERS };
enum transport { T_RFCOMM, T_CHANNEL, T_SERVICE, N_TRANSPORTS };

/* What a reload or a request answers, a line at a time (control.c gives the client's). */
typedef void (*say_fn)(void *ud, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- sessions (serve.c; the peer table, peers.h, keeps them) ---- */

/*
 * Start a session on sk for peer, if the peer table allows it: its process, or -1 (then sk has
 * been told why). The caller closes sk either way.
 */
pid_t session_start(int sk, const char *peer, const bdaddr_t *local, const char *link, enum transport t);

/* Re-read the configuration and apply what changed; 0, or -1 if it didn't parse (nothing changed). */
int daemon_reload(say_fn say, void *ud);

/* ---- RFCOMM (rfcomm.c) ---- */

int rfcomm_start(void);
void rfcomm_stop(void);
/* After a reload: apply what changed between old and opt. */
void rfcomm_reload(const struct options *old, say_fn say, void *ud);
void rfcomm_status(say_fn say, void *ud);

/* ---- BLE (ble.c) ---- */

int ble_start(void);
void ble_stop(const char *why);
void ble_reload(const struct options *old, say_fn say, void *ud);
void ble_status(say_fn say, void *ud);

/*
 * Did a pairing leave a key for PEER with the adapter at LOCAL: a long-term key (le), or a link
 * key? An encrypted link alone doesn't say so. bluetoothd's state directory says; where it has
 * nothing for the adapter (btconsole in a container), bluetoothd itself (bluez_bonded()).
 */
int bonded_key(const bdaddr_t *local, const char *peer, int le);
/*
 * PEER's address was used in a pairing that wasn't its own, which is being undone: for MS no key
 * counts as its bond, on either backend, so that nothing starts as that device meanwhile.
 */
void bond_block(const char *peer, int ms);
int bond_blocked(const char *peer);

/* ---- the bluetoothd backend (bluez.c) ---- */

int bluez_start(void);
/* bluetoothd's Device1.Bonded for PEER on the adapter at LOCAL: 1 or 0, -1 if it can't say */
int bluez_bonded(const char *local, const char *peer);
void bluez_stop(void);
/* The console's service and advertisement: on, with the L2CAP channel's PSM in it (0: none); or off. */
void bluez_ble(int on, unsigned psm);
void bluez_readvertise(void);
int bluez_service_on(void);
void bluez_status(say_fn say, void *ud);
int bluez_pair_open(unsigned secs, int ble, char *why, size_t len);
void bluez_pair_stop(void);
long long bluez_pair_left(void);
int bluez_remove(const char *peer);
/* From links.c: a link came up (other centrals go during a session on the service); a pairing failed. */
void bluez_link_up(int index, const char *addr, enum bearer b, int central);
void bluez_link_down(const char *addr, enum bearer b);
void bluez_auth_failed(int index, const char *addr, int status);
/*
 * links.c saw the kernel announce, on adapter hciINDEX, something a pairing brings for ADDR: WHAT
 * ("a classic key", "an LE key", "an identity"), to be kept or not.
 */
void bluez_new_key(int index, const char *addr, const char *what);
/* devices.c: bonded devices, each with its adapter's object path; the count, or -1. Weak: not in every program. */
int bonded_on(char addrs[][18], char adapters[][64], int max) __attribute__((weak));

/* ---- the own backend (own.c; the rest is in own.h) ---- */

int own_start(void);
void own_stop(void);
void own_reload(void);
void own_status(say_fn say, void *ud);
/* Pairing mode: open for secs, BLE: discoverable over BLE only (0, or -1 and why); stop; seconds left (0: closed). */
int own_pair_open(unsigned secs, int ble, char *why, size_t len);
void own_pair_stop(void);
long long own_pair_left(void);
/* Unpair a device, ending its sessions and links: 1, or 0 if it isn't known. */
int own_remove(const char *peer);
/* The own backend's SDP server (sdp.c): add a record (a data element sequence), remove it. */
uint32_t sdp_add(const uint8_t *seq, size_t len);
void sdp_remove(uint32_t handle);

/* ---- pairing mode (pairing.c), on either backend ---- */

void pairing_start(void);
void pairing_end(void);
void pairing_reload(const struct options *old, say_fn say, void *ud);
void pairing_status(say_fn say, void *ud);
/*
 * The window: open for secs (0, or -1 and why), stop, seconds left (0: closed). Discoverable over
 * BLE only, classic staying connectable: a computer that does both (Windows) then pairs over BLE
 * and derives the classic key from that pairing, and has both. CLASSIC, or without BLE:
 * discoverable over classic too, for devices without BLE.
 */
int pairing_open(unsigned secs, int classic, char *why, size_t len);
void pairing_stop(void);
long long pairing_left(void);
/* The backend closed the window (control_pair_event): the LED as it was, unless the console is on the air on demand. */
void pairing_closed(void);
void pairing_led_on(void);

/* ---- the control socket (control.c) ---- */

int control_start(void);
void control_stop(void);
/* The path the daemon listens on, and the CLI connects to (--control, or the default). */
const char *control_path(const char *given);
/* The CLI: send one request, print the answer; the exit status. */
int control_main(int argc, char **argv);
/* To whoever asked for pairing mode: a line; final: and the window is closed. */
void control_pair_event(int final, const char *fmt, const char *arg);
/*
 * A client's connection to the daemon, greeted and checked, with line sent: the fd, or -1 with
 * errno (ENOENT: no daemon) or why. For the other commands that ask it (pairing, devices).
 */
int control_request(const char *given, const char *line, char *why, size_t len);
/* One line of an answer, without its newline: its length, 0 at the end, -1 on error. */
int control_read_line(int fd, char *buf, size_t len);
/* Is a daemon running (either backend)? Then it pairs and removes. */
int control_daemon(void);

#endif
