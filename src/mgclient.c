// SPDX-License-Identifier: GPL-2.0-or-later
/* The client side of minigatt's control socket (minigatt.h). */
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "minigatt.h"
#include "util.h"

int mg_connect(void)
{
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	snprintf(un.sun_path, sizeof(un.sun_path), "%s", MINIGATT_CONTROL);
	if (fd >= 0 && connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0)
		return fd;
	if (fd >= 0)
		close(fd);
	return -1;
}

int mg_running(void)
{
	int fd = mg_connect();

	if (fd < 0)
		return 0;
	close(fd);	/* minigatt sees a connection that asks nothing, and lets it go */
	return 1;
}

int mg_request(const char *line)
{
	int fd = mg_connect();

	if (fd >= 0 && write(fd, line, strlen(line)) != (ssize_t)strlen(line)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* A byte at a time: the answers are a few short lines, and a line mustn't swallow the next. */
int mg_read_line(int fd, char *buf, size_t len)
{
	size_t n = 0;
	char c;
	ssize_t r;

	while ((r = read(fd, &c, 1)) == 1 && c != '\n')
		if (n + 1 < len)
			buf[n++] = c;
	buf[n] = 0;
	if (r < 0)
		return -1;
	return r == 0 && !n ? 0 : (int)n + (n == 0);	/* an empty line counts as one */
}

int have_bluetoothd(void)
{
	static const char *const paths[] = { BLUETOOTHD_PATHS };
	size_t i;

	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
		if (access(paths[i], X_OK) == 0)
			return 1;
	return 0;
}

int mg_serve(char **args)
{
	char req[2048], line[256], c;
	size_t n = snprintf(req, sizeof(req), "serve\n");
	int fd, waiting = 0;

	for (; *args; args++) {
		if (strchr(*args, '\n') || !**args || n + strlen(*args) + 2 > sizeof(req)) {
			logmsg("an empty argument, one with a newline, or too many: not for minigatt");
			return 2;
		}
		n += snprintf(req + n, sizeof(req) - n, "%s\n", *args);
	}
	snprintf(req + n, sizeof(req) - n, "\n");
	for (;;) {
		if ((fd = mg_request(req)) < 0) {
			if (!waiting++)
				logmsg("minigatt isn't running: waiting for it");
			poll(NULL, 0, 2000);
			continue;
		}
		if (mg_read_line(fd, line, sizeof(line)) <= 0 || strncmp(line, "serving", 7)) {
			logmsg("minigatt: %s", line[0] ? line : "no answer");
			close(fd);
			return 2;
		}
		logmsg("minigatt serves the console over BLE as %s, as long as this runs", line + 8);
		waiting = 0;
		while (read(fd, &c, 1) > 0)
			;
		close(fd);
		logmsg("minigatt stopped: waiting for it");
		waiting = 1;
	}
}
