/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sd-bus, from basu: systemd's sd-bus on its own, linked in statically (tools/basu.sh). No
 * sd-event: basu doesn't have it.
 */
#ifndef BTCONSOLE_SDBUS_H
#define BTCONSOLE_SDBUS_H

#include <basu/sd-bus.h>

/* The daemon's one connection to the system bus (serve.c), for the bluetoothd backend too. */
sd_bus *serve_bus(void);

#endif
