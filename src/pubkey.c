// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Is this key one of USER's (pubkey.h)? The user's own ~/.ssh/authorized_keys and
 * authorized_keys2, as sshd reads them; for root also dropbear's /etc/dropbear/authorized_keys
 * (OpenWrt).
 *
 * As sshd's StrictModes: the file, and every directory from it up to the home directory, must be
 * owned by the user or root and not writable by group or others; otherwise the file is skipped
 * (and the log says why). A line with an option btconsole can't honour is skipped: command=,
 * from=, cert-authority, principals=, expiry-time=, no-pty, and options it doesn't know.
 * restrict and the other no-* options are fine: a console and its forwards are all btconsole gives.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pubkey.h"

#define DROPBEAR_KEYS	"/etc/dropbear/authorized_keys"
#define AUTHKEYS_MAX	(1024 * 1024)	/* bytes: sshd reads any size; a megabyte holds thousands of keys */

/* sshd's safe_path: PATH and its directories up to HOME. 0, or -1 (WHY). */
static int safe_path(const char *path, uid_t uid, const char *home, char *why, size_t len)
{
	char buf[PATH_MAX], *slash;
	struct stat st;

	if (stat(path, &st) < 0) {
		snprintf(why, len, "%s: %s", path, strerror(errno));
		return -1;
	}
	if (!S_ISREG(st.st_mode)) {
		snprintf(why, len, "%s isn't a regular file", path);
		return -1;
	}
	if ((st.st_uid != 0 && st.st_uid != uid) || (st.st_mode & 022)) {
		snprintf(why, len, "%s: bad ownership or modes (it must be the user's or root's, and not group or world writable)",
			 path);
		return -1;
	}
	snprintf(buf, sizeof(buf), "%s", path);
	for (;;) {
		slash = strrchr(buf, '/');
		if (!slash)
			return 0;
		if (slash == buf)
			slash[1] = 0;
		else
			*slash = 0;
		if (stat(buf, &st) < 0) {
			snprintf(why, len, "%s: %s", buf, strerror(errno));
			return -1;
		}
		if ((st.st_uid != 0 && st.st_uid != uid) || (st.st_mode & 022)) {
			snprintf(why, len, "%s: bad ownership or modes for a directory above %s", buf, path);
			return -1;
		}
		if (!home || !strcmp(buf, home) || !strcmp(buf, "/"))
			return 0;
	}
}

int pubkey_file(const char *path, uid_t uid, const char *home, const struct sshkey *k, struct authkey_opts *o,
		char *where, size_t wlen, char *why, size_t ylen)
{
	char line[8192];
	struct sshkey lk;
	int ln = 0, rc, skipped = 0, fd, cut = 0;
	struct stat st;
	FILE *f;

	if (access(path, F_OK) < 0)
		return 0;	/* no file: nothing to say */
	if (safe_path(path, uid, home, why, ylen) < 0)
		return -1;
	/*
	 * The file that was just looked at may be another by now, and the forwarding login reads it in
	 * the daemon's own loop: opened without waiting (a FIFO put in its place would), a regular
	 * file still, and not a large one, so that reading it can't hold the loop up.
	 */
	fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size > AUTHKEYS_MAX || !(f = fdopen(fd, "r"))) {
		snprintf(why, ylen, "%s: %s", path, fd < 0 ? strerror(errno) : !S_ISREG(st.st_mode) ? "not a regular file" :
			 st.st_size > AUTHKEYS_MAX ? "too large to be a list of keys: skipped" : strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		int whole = strchr(line, '\n') != NULL || feof(f), was_cut = cut;

		cut = !whole;
		if (was_cut)
			continue;	/* the rest of a line too long to be a key: not a line of its own */
		ln++;
		if (!whole)
			continue;
		line[strcspn(line, "\r\n")] = 0;
		rc = authkeys_line(line, &lk, o);
		if (rc != 1 || !sshkey_equal(&lk, k))
			continue;
		if (o->unsupported[0]) {
			snprintf(why, ylen, "%s line %d has the key, with %s, which btconsole can't honour: skipped", path, ln,
				 o->unsupported);
			skipped = 1;
			continue;
		}
		fclose(f);
		snprintf(where, wlen, "%s:%d", path, ln);
		return 1;
	}
	fclose(f);
	return skipped ? -1 : 0;
}

int pubkey_authorized(const char *user, const struct sshkey *k, struct authkey_opts *o, char *where, size_t wlen,
		      char *why, size_t ylen)
{
	struct passwd *pw = getpwnam(user);
	char path[PATH_MAX], first[300] = "";
	static const char *const names[] = { ".ssh/authorized_keys", ".ssh/authorized_keys2" };
	size_t i;
	int r;

	if (!pw) {
		snprintf(why, ylen, "no user %s", user);
		return 0;
	}
	for (i = 0; i <= sizeof(names) / sizeof(names[0]); i++) {
		if (i < sizeof(names) / sizeof(names[0]))
			snprintf(path, sizeof(path), "%s/%s", strcmp(pw->pw_dir, "/") ? pw->pw_dir : "", names[i]);
		else if (pw->pw_uid == 0)
			snprintf(path, sizeof(path), "%s", DROPBEAR_KEYS);
		else
			break;
		r = pubkey_file(path, pw->pw_uid, i < sizeof(names) / sizeof(names[0]) ? pw->pw_dir : NULL, k, o,
				where, wlen, why, ylen);
		if (r == 1)
			return 1;
		if (r < 0 && !first[0])
			snprintf(first, sizeof(first), "%s", why);
	}
	if (first[0])
		snprintf(why, ylen, "%s", first);
	else
		snprintf(why, ylen, "the key isn't in %s's authorized_keys", user);
	return 0;
}
