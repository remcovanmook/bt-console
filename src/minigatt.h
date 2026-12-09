/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Talking to minigatt, the stand-in for bluetoothd (src/minigatt.c), over its control socket.
 * One line a request; minigatt answers with lines and closes, except after "pair", where the
 * connection stays open until pairing mode ends and closing it ends pairing mode:
 *
 *   pair SECONDS     -> "open", then "refused ADDRESS" for each device that is paired already,
 *                       then "paired ADDRESS" or "closed WHY"
 *   remove ADDRESS   -> "removed ADDRESS" or "unknown ADDRESS"
 *   serve, then bleconsole serve's arguments a line each, then an empty line
 *                    -> "serving NAME", and the console over BLE is on until the connection
 *                       closes; or "error WHY"
 */
#ifndef BTCONSOLE_MINIGATT_H
#define BTCONSOLE_MINIGATT_H

#include <stddef.h>

#ifndef MINIGATT_CONTROL
#define MINIGATT_CONTROL	"/run/minigatt.sock"
#endif

/*
 * Where distributions put bluetoothd. Where there is one it is the daemon, and minigatt isn't
 * started (the init files ask the same, init/).
 */
#define BLUETOOTHD_PATHS	"/usr/lib/bluetooth/bluetoothd", "/usr/libexec/bluetooth/bluetoothd", \
				"/usr/sbin/bluetoothd", "/usr/bin/bluetoothd"
int have_bluetoothd(void);

/* A connection to the running minigatt, or -1 when there is none (bluetoothd's box, then). */
int mg_connect(void);
/* Is minigatt running here? */
int mg_running(void);
/* Send one request line; the fd, or -1. */
int mg_request(const char *line);
/* One line of an answer into buf, without its newline; its length, 0 at the end, -1 on error. */
int mg_read_line(int fd, char *buf, size_t len);
/* bleconsole serve under minigatt: ask it to serve with these arguments, for as long as this runs. */
int mg_serve(char **args);

#endif
