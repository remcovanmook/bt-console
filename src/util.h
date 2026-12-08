/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Small things btconsole and bleconsole both use. */
#ifndef BTCONSOLE_UTIL_H
#define BTCONSOLE_UTIL_H

#include <stddef.h>

#ifndef VERSION
#define VERSION "0.1"
#endif

#define FLUSH_MS	30	/* an unfinished escape sequence waits this long for its end */

/* The program's name in what it prints: "btconsole" unless main() sets it. */
extern const char *prog;

void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int write_all(int fd, const void *buf, size_t len);
long now_ms(void);
long parse_duration_ms(const char *s);

#endif
