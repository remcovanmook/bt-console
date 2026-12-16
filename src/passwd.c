// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The box's own password check, for the forwarding login (forward.c): there's no login(1) and no
 * terminal there, and the static binary can't load PAM.
 *
 * With PAM's helper unix_chkpwd (Debian, Ubuntu, Fedora, Alpine with linux-pam), the password
 * goes to it: it checks whatever the system's libcrypt does (yescrypt, "$6$", ...), as a screen
 * locker would. Without it (OpenWrt, busybox systems), /etc/shadow directly, in the formats
 * crypt.c knows. Either way, the account must be usable: a locked one ("!"), an expired one, or a
 * password that has expired or must be changed first, is refused. What it doesn't run is the rest
 * of the system's PAM stack (2FA modules, LDAP): a box that needs those uses keys.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "crypt.h"
#include "passwd.h"
#include "util.h"

static const char *const chkpwd_paths[] = { "/usr/sbin/unix_chkpwd", "/sbin/unix_chkpwd" };

/* A number field of a shadow line; -1: empty. */
static long field_num(const char *s)
{
	char *end;
	long v;

	if (!*s)
		return -1;
	v = strtol(s, &end, 10);
	return *end ? -1 : v;
}

int passwd_account(const char *shadow, const char *user, int for_password, char *hash, size_t hlen, char *why,
		   size_t len)
{
	char line[1024], *f[9], *p;
	long today = (long)(time(NULL) / 86400), v;
	size_t ulen = strlen(user);
	FILE *fp;
	int i, found;

	if (hash && hlen)
		hash[0] = 0;
	fp = fopen(shadow, "re");
	if (!fp) {
		snprintf(why, len, "%s: %s", shadow, strerror(errno));
		return -1;
	}
	for (found = 0; !found && fgets(line, sizeof(line), fp);)
		found = !strncmp(line, user, ulen) && line[ulen] == ':';
	if (!found) {
		fclose(fp);
		if (!for_password && getpwnam(user))
			return 1;	/* no shadow entry: nothing says it's locked */
		snprintf(why, len, "user %s isn't in %s", user, shadow);
		return 0;
	}
	fclose(fp);
	line[strcspn(line, "\n")] = 0;
	for (i = 0, p = line; i < 9; i++) {
		f[i] = p;
		p = strchr(p, ':');
		if (p)
			*p++ = 0;
		else
			p = f[i] + strlen(f[i]);	/* the fields left are empty */
	}
	/* 0 name, 1 hash, 2 last change, 3 min, 4 max, 5 warn, 6 inactive, 7 expires, 8 reserved */
	if (f[1][0] == '!' || !strncmp(f[1], "*LK*", 4)) {
		snprintf(why, len, "the account of %s is locked", user);
		explicit_bzero(line, sizeof(line));
		return 0;
	}
	v = field_num(f[7]);
	if (v >= 0 && v <= today) {
		snprintf(why, len, "the account of %s has expired", user);
		explicit_bzero(line, sizeof(line));
		return 0;
	}
	if (!for_password) {
		explicit_bzero(line, sizeof(line));
		return 1;
	}
	if (!f[1][0] || f[1][0] == '*') {
		snprintf(why, len, "%s has no password", user);
		explicit_bzero(line, sizeof(line));
		return 0;
	}
	v = field_num(f[2]);
	if (v == 0) {
		snprintf(why, len, "%s must change the password first (log in on the console)", user);
		explicit_bzero(line, sizeof(line));
		return 0;
	}
	if (v > 0 && field_num(f[4]) >= 0 && v + field_num(f[4]) < today) {
		long inact = field_num(f[6]);

		if (inact < 0 || v + field_num(f[4]) + inact >= today)
			snprintf(why, len, "the password of %s has expired (log in on the console to change it)", user);
		else
			snprintf(why, len, "the account of %s is inactive: its password expired long ago", user);
		explicit_bzero(line, sizeof(line));
		return 0;
	}
	if (hash && hlen)
		snprintf(hash, hlen, "%s", f[1]);
	explicit_bzero(line, sizeof(line));
	return 1;
}

int passwd_shadow_check(const char *shadow, const char *user, const char *pw, char *why, size_t len)
{
	char hash[CRYPT_MAX + 64];
	int r = passwd_account(shadow, user, 1, hash, sizeof(hash), why, len);

	if (r <= 0)
		return r;
	r = crypt_check(pw, hash);
	if (r < 0)
		snprintf(why, len, "the password of %s is in a format btconsole can't check (\"%.4s...\"), and there's no unix_chkpwd",
			 user, hash);
	else if (r == 0)
		snprintf(why, len, "wrong password for %s", user);
	explicit_bzero(hash, sizeof(hash));
	return r;
}

/* unix_chkpwd USER nonull, the password on its stdin: 1, 0 (wrong), -1 (couldn't run it). */
static int chkpwd(const char *path, const char *user, const char *pw, char *why, size_t len)
{
	int in[2], st;
	pid_t pid;

	if (pipe2(in, O_CLOEXEC) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(in[0]);
		close(in[1]);
		return -1;
	}
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);

		dup2(in[0], STDIN_FILENO);
		if (null >= 0) {
			dup2(null, STDOUT_FILENO);
			dup2(null, STDERR_FILENO);
		}
		signal(SIGPIPE, SIG_DFL);
		execl(path, "unix_chkpwd", user, "nonull", (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	signal(SIGPIPE, SIG_IGN);
	if (write_all(in[1], pw, strlen(pw) + 1) < 0) { }	/* with its NUL: how pam_unix hands it over */
	close(in[1]);
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	if (!WIFEXITED(st) || WEXITSTATUS(st) == 127)
		return -1;
	if (WEXITSTATUS(st) == 0)
		return 1;
	snprintf(why, len, "wrong password for %s (unix_chkpwd)", user);
	return 0;
}

int passwd_check(const char *user, const char *pw, char *why, size_t len)
{
	size_t i;
	int r;

	r = passwd_account(SHADOW_FILE, user, 1, NULL, 0, why, len);
	if (r <= 0)
		return r;
	for (i = 0; i < sizeof(chkpwd_paths) / sizeof(chkpwd_paths[0]); i++)
		if (access(chkpwd_paths[i], X_OK) == 0 && (r = chkpwd(chkpwd_paths[i], user, pw, why, len)) >= 0)
			return r;
	return passwd_shadow_check(SHADOW_FILE, user, pw, why, len);
}

pid_t passwd_check_async(const char *user, const char *pw, int *fd)
{
	int p[2];
	pid_t pid;

	if (pipe2(p, O_CLOEXEC) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (pid == 0) {
		char out[400];
		int r;

		int fd;

		close(p[0]);
		/* the daemon's listeners and channels aren't this process's to hold while it hashes and
		 * waits: a channel the daemon closes meanwhile is to be closed */
		for (fd = 3; fd < 1024; fd++)
			if (fd != p[1])
				close(fd);
		out[0] = 0;
		r = passwd_check(user, pw, out + 1, sizeof(out) - 1);
		if (r != 1)
			sleep(PASSWD_FAIL_DELAY);	/* a wrong guess costs time, as login(1) makes it */
		out[0] = r == 1 ? '1' : r == 0 ? '0' : '-';
		if (r == 1)
			out[1] = 0;
		if (write_all(p[1], out, strlen(out)) < 0) { }
		_exit(0);
	}
	close(p[1]);
	*fd = p[0];
	return pid;
}
