// SPDX-License-Identifier: GPL-2.0-or-later
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

const char *prog = "btconsole";

void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= n;
	}
	return 0;
}

void text_clean(char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s, d = (unsigned char)s[1];

		if (c < 0x20 || c == 0x7f)
			*s = '?';
		else if (c == 0xc2 && d >= 0x80 && d <= 0x9f)	/* the C1 controls, as UTF-8: 0x9b is CSI */
			s[0] = s[1] = '?';
	}
}

long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* "90", "90s", "15m", "1h" -> milliseconds; -1 if it's none of those, or over 30 days. */
long long parse_duration_ms(const char *s)
{
	unsigned long v;
	char *end;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (end == s || errno || *s == '-')
		return -1;
	if (*end == 'h')
		v *= 3600, end++;
	else if (*end == 'm')
		v *= 60, end++;
	else if (*end == 's')
		end++;
	if (*end || v > 30UL * 24 * 3600)
		return -1;
	return (long long)v * 1000;
}

/* The next line of an /etc file split at ':' into at most max fields; the count, or -1 at the end. */
static int etc_fields(FILE *f, char **line, size_t *cap, char **field, int max)
{
	char *p;
	int n;

	while (getline(line, cap, f) >= 0) {
		(*line)[strcspn(*line, "\n")] = 0;
		if (!**line || **line == '#')
			continue;
		for (n = 0, p = *line; n < max && p; n++)
			field[n] = strsep(&p, ":");
		return n;
	}
	return -1;
}

int etc_user(uid_t uid, char *name, size_t name_len, gid_t *gid, char *home, size_t home_len)
{
	FILE *f = fopen("/etc/passwd", "re");
	char *line = NULL, *fld[7];
	size_t cap = 0;
	int n, r = -1;

	if (!f)
		return -1;
	while ((n = etc_fields(f, &line, &cap, fld, 7)) >= 0) {
		/* name:password:uid:gid:gecos:home:shell */
		if (n < 6 || strtoul(fld[2], NULL, 10) != uid || !*fld[2])
			continue;
		if (name)
			snprintf(name, name_len, "%s", fld[0]);
		if (gid)
			*gid = strtoul(fld[3], NULL, 10);
		if (home)
			snprintf(home, home_len, "%s", fld[5]);
		r = 0;
		break;
	}
	free(line);
	fclose(f);
	return r;
}

int etc_group(const char *name, gid_t gid, gid_t *gid_out, const char *user, int *member)
{
	FILE *f = fopen("/etc/group", "re");
	char *line = NULL, *fld[4], *m;
	size_t cap = 0;
	int n, r = -1;

	if (!f)
		return -1;
	while ((n = etc_fields(f, &line, &cap, fld, 4)) >= 0) {
		/* name:password:gid:member,member */
		if (n < 3 || !*fld[2] || (name ? strcmp(fld[0], name) : strtoul(fld[2], NULL, 10) != gid))
			continue;
		if (gid_out)
			*gid_out = strtoul(fld[2], NULL, 10);
		if (member) {
			*member = 0;
			while (user && n == 4 && (m = strsep(&fld[3], ",")))
				if (!strcmp(m, user))
					*member = 1;
		}
		r = 0;
		break;
	}
	free(line);
	fclose(f);
	return r;
}
