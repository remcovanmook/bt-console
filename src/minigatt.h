/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Talking to minigatt, the stand-in for bluetoothd (src/minigatt.c), over its control socket.
 * One line a request; minigatt answers with lines and closes, except after "pair", where the
 * connection stays open until pairing mode ends and closing it ends pairing mode:
 *
 *   pair SECONDS     -> "open", then "refused ADDRESS" for each device that is paired already,
 *                       then "paired ADDRESS" or "closed WHY"
 *   remove ADDRESS   -> "removed ADDRESS" or "unknown ADDRESS"
 */
#ifndef BTCONSOLE_MINIGATT_H
#define BTCONSOLE_MINIGATT_H

#include <stddef.h>

#ifndef MINIGATT_CONTROL
#define MINIGATT_CONTROL	"/run/minigatt.sock"
#endif

/* A connection to the running minigatt, or -1 when there is none (bluetoothd's box, then). */
int mg_connect(void);
/* Is minigatt running here? */
int mg_running(void);
/* Send one request line; the fd, or -1. */
int mg_request(const char *line);
/* One line of an answer into buf, without its newline; its length, 0 at the end, -1 on error. */
int mg_read_line(int fd, char *buf, size_t len);

#endif
