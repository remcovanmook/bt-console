// SPDX-License-Identifier: GPL-2.0-or-later
/* The client side of minigatt's control socket (minigatt.h). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "minigatt.h"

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
