/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A console that is on the air only when asked for (--on-demand; docs/LINK-KEYS.md, "Service access to
 * devices in the field"): for a while after the button, after "btconsole on-demand --now", or after the
 * machine came up. Outside that the box doesn't advertise, and takes no new session and no forwards.
 */
#ifndef BTCONSOLE_ONDEMAND_H
#define BTCONSOLE_ONDEMAND_H

#include "daemon.h"

/* May a device connect now? Always without --on-demand. */
int on_air(void);

/* Before the transports: closed, or open when the machine has just come up. */
void ondemand_start(void);
void ondemand_end(void);
/* Open for SECS from now, also when it is open already. Without --on-demand: -1. */
int ondemand_open(unsigned secs);
/* Closed: what is connected goes on. 1, or 0 if it was closed already. */
int ondemand_close(const char *why);
void ondemand_reload(const struct options *old, say_fn say, void *ud);
void ondemand_status(say_fn say, void *ud);

/* btconsole on-demand --now | --stop */
int ondemand_main(int argc, char **argv);

#endif
