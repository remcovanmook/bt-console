// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The access list, /etc/btconsole/access: which paired device gets which console.
 *
 * Pairing says a device is who it was when it paired (its address can't be used without the key
 * from that pairing); this says what that device may do. One line per device, the first that
 * matches counts:
 *
 *   # device            users        options
 *   ab:cd:ef:01:23:45   remco,ops
 *   11:22:33:44:55:66   remco        sc
 *   22:33:44:55:66:77   *            command=/usr/bin/picocom -b 115200 /dev/ttyUSB0
 *   33:44:55:66:77:88   -            forward=22/tcp,51820/udp
 *   *                   *,!root
 *
 * users:
 *   *            anyone: the usual session (a getty), as without the file
 *   a,b          only these: btconsole asks the user name and hands it to login(1)
 *   *,!root      anyone but these
 *   remco        one name: that user, no name prompt, login(1) asks the password
 *   -            no console for this device
 * options:
 *   sc           only over a link paired with Secure Connections
 *   mitm         only over a link whose pairing was authenticated (not Just Works)
 *   nopasswd     no password: the device is logged in as its one user (login -f); needs a
 *                single user name
 *   forward=22/tcp,51820/udp
 *                the ports on localhost it may reach through a forward (btconsole -L), whatever
 *                its users field says; sc and mitm apply to forwards too
 *   command=...  this device's session runs this instead (the rest of the line; {pty} for the
 *                pty's name); its users field must be *; it goes last
 *
 * No file: every paired device gets in, as before. A file, but no line for the device: refused.
 * Forwards are only what a forward= grants: no file, no line or no forward= means none.
 * A file with a line that doesn't parse, or one that can't be read: everyone refused, until it is
 * fixed; a mistake must not let anyone in.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access.h"

int access_valid_user(const char *s)
{
	size_t i, n = strlen(s);

	if (!n || n > 32 || s[0] == '-')
		return 0;
	for (i = 0; i < n; i++)
		if (!isalnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_' && s[i] != '-' &&
		    !(s[i] == '$' && i == n - 1))
			return 0;
	return 1;
}

static int is_address(const char *s)
{
	int i;

	if (strlen(s) != 17)
		return 0;
	for (i = 0; i < 17; i++)
		if (i % 3 == 2 ? s[i] != ':' : !isxdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

int access_valid_forward(const char *list)
{
	char buf[128], *save = NULL, *item, *end;
	long port;

	if (!*list || strlen(list) >= sizeof(buf) || list[0] == ',' || list[strlen(list) - 1] == ',' || strstr(list, ",,"))
		return -1;
	strcpy(buf, list);
	for (item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
		errno = 0;
		port = strtol(item, &end, 10);
		if (!isdigit((unsigned char)item[0]) || errno || port < 1 || port > 65535 ||
		    (strcmp(end, "/tcp") && strcmp(end, "/udp")))
			return -1;
	}
	return 0;
}

/* Whether the forward= list LIST has PORT for the protocol. */
static int forward_has(const char *list, int udp, int port)
{
	char want[16];
	const char *p = list;
	size_t n;

	n = snprintf(want, sizeof(want), "%d/%s", port, udp ? "udp" : "tcp");
	while ((p = strstr(p, want))) {
		if ((p == list || p[-1] == ',') && (p[n] == ',' || !p[n]))
			return 1;
		p += n;
	}
	return 0;
}

/* The users field: "-", or a comma list of *, NAME and !NAME. Fills deny, prompt, forced. */
static int parse_users(const char *f, struct access_rule *r)
{
	char buf[256], *save = NULL, *item;
	int n = 0, plain = 0, star = 0, neg = 0;

	snprintf(r->users, sizeof(r->users), "%s", f);
	if (!strcmp(f, "-")) {
		r->deny = 1;
		return 0;
	}
	if (strlen(f) >= sizeof(buf))
		return -1;
	strcpy(buf, f);
	for (item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
		n++;
		if (!strcmp(item, "*"))
			star++;
		else if (item[0] == '!' && access_valid_user(item + 1))
			neg++;
		else if (access_valid_user(item))
			plain++;
		else
			return -1;
	}
	if (!n || f[strlen(f) - 1] == ',' || f[0] == ',' || strstr(f, ",,"))
		return -1;
	if (star && !plain && !neg)
		return 0;			/* "*": the usual session */
	if (!star && !plain)
		return -1;			/* only !names: nobody; say "-" for that */
	r->prompt = 1;
	if (n == 1 && plain)
		snprintf(r->forced, sizeof(r->forced), "%s", f);
	return 0;
}

/* One line. 0: blank or a comment; 1: a rule (in R, and its device in DEV); -1: doesn't parse (R->why). */
static int parse_line(char *line, char *dev, size_t devlen, struct access_rule *r)
{
	char *p = line, *tok[3], *opts;
	int i;

	line[strcspn(line, "\r\n")] = 0;
	for (i = 0; i < 2; i++) {
		p += strspn(p, " \t");
		if (!*p || *p == '#') {
			if (i == 0)
				return 0;
			snprintf(r->why, sizeof(r->why), "no users field");
			return -1;
		}
		tok[i] = p;
		p += strcspn(p, " \t");
		if (*p)
			*p++ = 0;
	}
	if (strcmp(tok[0], "*") && !is_address(tok[0])) {
		snprintf(r->why, sizeof(r->why), "\"%.40s\" isn't an address or *", tok[0]);
		return -1;
	}
	snprintf(dev, devlen, "%s", tok[0]);
	if (parse_users(tok[1], r) < 0) {
		snprintf(r->why, sizeof(r->why), "users \"%.60s\": a list of names, * and !names, or -", tok[1]);
		return -1;
	}
	opts = p;
	for (;;) {
		opts += strspn(opts, " \t");
		if (!*opts || *opts == '#')
			break;
		if (!strncmp(opts, "command=", 8)) {
			char *c = opts + 8, *e = c + strlen(c);

			while (e > c && (e[-1] == ' ' || e[-1] == '\t'))
				e--;
			*e = 0;
			if (!*c || strlen(c) >= sizeof(r->command)) {
				snprintf(r->why, sizeof(r->why), "command= is empty or too long");
				return -1;
			}
			strcpy(r->command, c);
			break;			/* the rest of the line */
		}
		tok[2] = opts;
		opts += strcspn(opts, " \t");
		if (*opts)
			*opts++ = 0;
		if (!strcmp(tok[2], "sc"))
			r->sc = 1;
		else if (!strcmp(tok[2], "mitm"))
			r->mitm = 1;
		else if (!strcmp(tok[2], "nopasswd"))
			r->nopasswd = 1;
		else if (!strncmp(tok[2], "forward=", 8) && !r->forward[0] && !access_valid_forward(tok[2] + 8))
			snprintf(r->forward, sizeof(r->forward), "%s", tok[2] + 8);
		else if (!strncmp(tok[2], "forward=", 8)) {
			snprintf(r->why, sizeof(r->why), "\"%.60s\": forward= takes PORT/tcp and PORT/udp, comma separated, once",
				 tok[2]);
			return -1;
		} else {
			snprintf(r->why, sizeof(r->why), "unknown option \"%.40s\"", tok[2]);
			return -1;
		}
	}
	if (r->nopasswd && !r->forced[0]) {
		snprintf(r->why, sizeof(r->why), "nopasswd goes with a single user name");
		return -1;
	}
	if (r->command[0] && (r->prompt || r->deny)) {
		snprintf(r->why, sizeof(r->why), "command= goes with users *: the command decides who logs in");
		return -1;
	}
	return 1;
}

/* PEER's line in FILE: 1, in R; 0: none (R->line -1); -1: no file (R->line 0, errno ENOENT) or a
 * file that can't be read or doesn't parse (R->why). */
static int find_rule(const char *file, const char *peer, struct access_rule *r)
{
	struct access_rule cur, found;
	char line[1024], dev[24];
	int n = 0, have = 0, rc;
	FILE *f;

	memset(r, 0, sizeof(*r));
	snprintf(r->users, sizeof(r->users), "*");
	f = fopen(file, "re");
	if (!f) {
		int e = errno;

		snprintf(r->why, sizeof(r->why), "%s: %s", file, strerror(e));
		errno = e;
		return -1;
	}
	/* The whole file, even after a match: a broken line anywhere refuses everyone. */
	while (fgets(line, sizeof(line), f)) {
		n++;
		if (!strchr(line, '\n') && !feof(f)) {
			snprintf(r->why, sizeof(r->why), "%s line %d: too long", file, n);
			fclose(f);
			errno = EINVAL;
			return -1;
		}
		memset(&cur, 0, sizeof(cur));
		rc = parse_line(line, dev, sizeof(dev), &cur);
		if (rc < 0) {
			memset(r, 0, sizeof(*r));
			snprintf(r->why, sizeof(r->why), "%.150s line %d: %.100s (everyone refused until it's fixed)",
				 file, n, cur.why);
			fclose(f);
			errno = EINVAL;
			return -1;
		}
		if (rc == 0 || have)
			continue;
		if (!strcmp(dev, "*") || !strcasecmp(dev, peer)) {
			cur.line = n;
			found = cur;
			have = 1;
		}
	}
	fclose(f);
	if (!have) {
		r->line = -1;
		snprintf(r->why, sizeof(r->why), "not on the access list (%s)", file);
		return 0;
	}
	*r = found;
	return 1;
}

int access_lookup(const char *file, const char *peer, struct access_rule *r)
{
	int rc = find_rule(file, peer, r);

	if (rc < 0 && errno == ENOENT) {
		memset(r, 0, sizeof(*r));
		snprintf(r->users, sizeof(r->users), "*");
		return 1;		/* no list: as before */
	}
	if (rc <= 0)
		return 0;
	if (r->deny) {
		snprintf(r->why, sizeof(r->why), "refused by %s line %d", file, r->line);
		return 0;
	}
	return 1;
}

int access_forward(const char *file, const char *peer, int udp, int port, struct access_rule *r)
{
	int rc = find_rule(file, peer, r);

	if (rc < 0 && errno == ENOENT) {
		snprintf(r->why, sizeof(r->why), "no access list (%s): nothing is forwarded", file);
		return 0;
	}
	if (rc <= 0)
		return 0;
	if (!forward_has(r->forward, udp, port)) {
		snprintf(r->why, sizeof(r->why), "%s line %d doesn't forward %d/%s", file, r->line, port, udp ? "udp" : "tcp");
		return 0;
	}
	return 1;
}

int access_user_ok(const struct access_rule *r, const char *user)
{
	char buf[256], *save = NULL, *item;
	int ok = 0;

	if (r->deny || !access_valid_user(user))
		return 0;
	if (!r->prompt)
		return 1;
	snprintf(buf, sizeof(buf), "%s", r->users);
	for (item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
		if (item[0] == '!' && !strcmp(item + 1, user))
			return 0;	/* a !name wins wherever it is */
		if (!strcmp(item, "*") || !strcmp(item, user))
			ok = 1;
	}
	return ok;
}

int access_link_ok(const struct access_rule *r, const struct link_info *li, char *why, size_t len)
{
	if (r->sc && li->sc != 1) {
		snprintf(why, len, "it needs a Secure Connections pairing, and this link %s",
			 li->sc == 0 ? "was paired the legacy way" : "doesn't say how it was paired");
		return 0;
	}
	if (r->mitm && li->mitm != 1) {
		snprintf(why, len, "it needs an authenticated pairing, and this link %s",
			 li->mitm == 0 ? "was paired with Just Works" : "doesn't say how it was paired");
		return 0;
	}
	return 1;
}

const char *access_describe(const char *file, const char *peer, char *buf, size_t len)
{
	struct access_rule r;
	struct stat st;
	int ok;

	if (stat(file, &st) < 0 && errno == ENOENT)
		return NULL;
	ok = access_lookup(file, peer, &r);
	if (!ok)
		snprintf(buf, len, "%s", r.line > 0 ? "no (refused)" : r.line < 0 ? "no (not listed)" : "no (bad file)");
	else if (r.command[0])
		snprintf(buf, len, "command%s%s", r.sc ? " sc" : "", r.mitm ? " mitm" : "");
	else
		snprintf(buf, len, "%s%s%s%s", r.users, r.sc ? " sc" : "", r.mitm ? " mitm" : "",
			 r.nopasswd ? " nopasswd" : "");
	if (r.line > 0 && find_rule(file, peer, &r) == 1 && r.forward[0])
		snprintf(buf + strlen(buf), len - strlen(buf), " forward=%s", r.forward);
	return buf;
}

/* ---- changing the file (btconsole devices allow / deny / forget) ---- */

/* Copy FILE to a new one with PEER's line replaced by NEW (NULL: dropped); a new line goes before
 * the "*" line, so that it counts. 1: a line was replaced or dropped. */
static int rewrite(const char *file, const char *peer, const char *new)
{
	char tmp[512], line[1024];
	FILE *in, *out;
	int fd, done = 0, found = 0;

	snprintf(tmp, sizeof(tmp), "%s.XXXXXX", file);
	in = fopen(file, "re");
	if (!in && errno != ENOENT)
		return -1;
	if (!in && !new)
		return 0;
	{
		char dir[512], *slash;

		snprintf(dir, sizeof(dir), "%s", file);
		slash = strrchr(dir, '/');
		if (slash && slash != dir) {
			*slash = 0;
			mkdir(dir, 0755);
		}
	}
	fd = mkstemp(tmp);
	out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) {
		if (in)
			fclose(in);
		return -1;
	}
	if (!in)
		fputs("# btconsole access list: which paired device gets which console. See \"btconsole devices --help\".\n"
		      "# device            users        options\n", out);
	while (in && fgets(line, sizeof(line), in)) {
		char copy[sizeof(line)], dev[24];
		struct access_rule r;
		int rc;

		memset(&r, 0, sizeof(r));
		snprintf(copy, sizeof(copy), "%s", line);
		rc = parse_line(copy, dev, sizeof(dev), &r);
		if (rc != 0 && !strncasecmp(line + strspn(line, " \t"), peer, strlen(peer)) &&
		    (rc < 0 || !strcasecmp(dev, peer))) {
			found = 1;
			if (new && !done)
				fputs(new, out);
			done = 1;
			continue;
		}
		if (rc == 1 && !strcmp(dev, "*") && new && !done && strcmp(peer, "*")) {
			fputs(new, out);	/* a device's own line goes before the catch-all */
			done = 1;
		}
		fputs(line, out);
		if (line[strlen(line) - 1] != '\n')
			fputc('\n', out);
	}
	if (new && !done)
		fputs(new, out);
	if (in)
		fclose(in);
	fchmod(fileno(out), 0644);
	if (fclose(out) != 0 || rename(tmp, file) < 0) {
		unlink(tmp);
		return -1;
	}
	return found;
}

int access_set(const char *file, const char *peer, const char *users, const char *options)
{
	struct access_rule r;
	char line[1024], copy[1024], dev[24];

	if (options && *options)
		snprintf(line, sizeof(line), "%-17s   %-12s %s\n", peer, users, options);
	else
		snprintf(line, sizeof(line), "%-17s   %s\n", peer, users);
	memset(&r, 0, sizeof(r));
	snprintf(copy, sizeof(copy), "%s", line);
	if (parse_line(copy, dev, sizeof(dev), &r) != 1) {
		fprintf(stderr, "btconsole: %s\n", r.why[0] ? r.why : "not a valid line");
		errno = EINVAL;
		return -1;
	}
	return rewrite(file, peer, line) < 0 ? -1 : 0;
}

int access_unset(const char *file, const char *peer)
{
	return rewrite(file, peer, NULL);
}
