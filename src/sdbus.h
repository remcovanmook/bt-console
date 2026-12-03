/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sd-bus, from libsystemd (or libelogind) or from basu, a standalone copy of it for systems
 * without systemd (OpenWrt, Alpine, static builds). Only the API both have is used: no sd-event.
 */
#ifndef BTCONSOLE_SDBUS_H
#define BTCONSOLE_SDBUS_H

#ifdef HAVE_BASU
#include <basu/sd-bus.h>
#else
#include <systemd/sd-bus.h>
#endif

#endif
