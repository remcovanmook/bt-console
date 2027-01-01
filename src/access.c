// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The access list, /etc/btconsole/access: which paired device gets which console, as which user.
 *
 * Pairing says a device is who it was when it paired (its address can't be used without the key
 * from that pairing); this says what that device may do.
 *
 *   # device            users        options
 *   ab:cd:ef:01:23:45   remco,ops
 *   11:22:33:44:55:66   remco        key sc forward=22/tcp
 *   11:22:33:44:55:66   ops          sc
 *   22:33:44:55:66:77   *            command=/usr/bin/picocom -b 115200 /dev/ttyUSB0
 *   33:44:55:66:77:88   backup       noconsole forward=22/tcp,51820/udp
 *   @office              remco,ops
 *   *                   *,!root
 *
 * The device is its address, or @NAME: any device whose link has the given key NAME (docs/LINK-KEYS.md).
 * With a key for any client only @NAME and * lines let it in, whatever its address, and a "-" line for its
 * address refuses it still.
 *
 * Which lines count: the first line that matches the device says whether its address's lines or
 * the * lines count (a device with lines of its own: those). Among them, the first line that
 * allows the user is that user's line. Without a user name yet (a client that didn't say one),
 * the first of them that gives a console.
 *
 * users:
 *   *            anyone: the usual session (a getty), as without the file
 *   a,b          only these: btconsole asks the user name and hands it to login(1)
 *   *,!root      anyone but these
 *   remco        one name: that user, no name prompt (when it's the device's only line), login(1)
 *                asks the password
 *   -            no console and no forwards for this device
 * options:
 *   sc           only over a link paired with Secure Connections
 *   mitm         only over a link whose pairing was authenticated (not Just Works)
 *   given        only over a link whose key was given to both sides, not made in a pairing
 *   key          these users log in with a key only (~/.ssh/authorized_keys), never a password;
 *                needs users other than *
 *   nopasswd     no password: the device is logged in as its one user (login -f); needs a
 *                single user name
 *   noconsole    forwards only, no console
 *   forward=22/tcp,51820/udp
 *                the ports on localhost these users may reach through a forward (btconsole -L),
 *                once logged in on the forwarding channel; sc and mitm apply to forwards too
 *   command=...  this device's session runs this instead (the rest of the line; {pty} for the
 *                pty's name); its users field must be *; it goes last
 *
 * No file: every paired device gets in, as before. A file, but no line for the device: refused.
 * Forwards to the box's ports (-L) are only what a forward= grants: no file, no line or no
 * forward= means none. A forward= on a "-" line (before 0.7: forwards without a console) grants
 * nothing now; "USER noconsole forward=..." does that.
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

/* "@NAME", a given key's (lk_name_ok(), linkkey.c) */
static int is_key(const char *s)
{
	size_t i, n = strlen(s);

	if (n < 2 || n > 33 || s[0] != '@' || !isalnum((unsigned char)s[1]))
		return 0;
	for (i = 1; i < n; i++)
		if (!isalnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_' && s[i] != '-')
			return 0;
	return 1;
}

void access_who(char out[ACCESS_WHO], const char *address, const struct link_info *li)
{
	if (li && li->given == 1 && li->key[0])
		snprintf(out, ACCESS_WHO, "%.17s@%s%s", address, li->key, li->anyclient ? "*" : "");
	else
		snprintf(out, ACCESS_WHO, "%.17s", address);
}

/* Is DEV, a line's device other than *, PEER (access_who())? DENY: the line refuses. */
static int is_peer(const char *dev, const char *peer, int deny)
{
	const char *key = strchr(peer, '@');
	size_t n = key ? strcspn(key, "*") : 0;

	if (dev[0] == '@')	/* a key's name is a file's: as it is written */
		return key && strlen(dev) == n && !strncmp(dev, key, n);
	if (key && key[n] == '*' && !deny)
		return 0;
	return key ? strlen(dev) == (size_t)(key - peer) && !strncasecmp(dev, peer, (size_t)(key - peer)) :
	       !strcasecmp(dev, peer);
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
	if (strcmp(tok[0], "*") && !is_address(tok[0]) && !is_key(tok[0])) {
		snprintf(r->why, sizeof(r->why), "\"%.40s\" isn't an address, @KEY or *", tok[0]);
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
		else if (!strcmp(tok[2], "given"))
			r->given = 1;
		else if (!strcmp(tok[2], "nopasswd"))
			r->nopasswd = 1;
		else if (!strcmp(tok[2], "key"))
			r->key = 1;
		else if (!strcmp(tok[2], "noconsole"))
			r->noconsole = 1;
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
	if (r->key && !r->prompt) {
		snprintf(r->why, sizeof(r->why), "key goes with user names (a key logs in as a user)");
		return -1;
	}
	if (r->key && r->nopasswd) {
		snprintf(r->why, sizeof(r->why), "key and nopasswd: one or the other");
		return -1;
	}
	if (r->noconsole && (r->deny || r->command[0] || r->nopasswd)) {
		snprintf(r->why, sizeof(r->why), "noconsole goes with users who log in for forwards, not with -, command= or nopasswd");
		return -1;
	}
	return 1;
}

#define GROUP_MAX	32	/* lines for one device */

/*
 * The lines that count for PEER in FILE (see the top), in G (*N of them): 1; 0: none (G[0].line
 * -1, G[0].why); -1: no file (errno ENOENT), or a file that can't be read or doesn't parse
 * (G[0].why). *OLD: the lines anywhere in the file with a forward= on a "-" line, for the log.
 */
static int load_group(const char *file, const char *peer, struct access_rule *g, int *n, int *old)
{
	struct access_rule cur, refusal;
	char line[1024], dev[40];
	int ln = 0, rc, refused = 0, group = 0;	/* group: which lines count: 1 the device's own, 2 the * lines */
	FILE *f;

	*n = 0;
	if (old)
		*old = 0;
	memset(&g[0], 0, sizeof(g[0]));
	snprintf(g[0].users, sizeof(g[0].users), "*");
	f = fopen(file, "re");
	if (!f) {
		int e = errno;

		snprintf(g[0].why, sizeof(g[0].why), "%s: %s", file, strerror(e));
		errno = e;
		return -1;
	}
	/* The whole file, even after a match: a broken line anywhere refuses everyone. */
	while (fgets(line, sizeof(line), f)) {
		int which;

		ln++;
		if (!strchr(line, '\n') && !feof(f)) {
			snprintf(g[0].why, sizeof(g[0].why), "%s line %d: too long (everyone refused until it's fixed)", file, ln);
			goto bad;
		}
		memset(&cur, 0, sizeof(cur));
		rc = parse_line(line, dev, sizeof(dev), &cur);
		if (rc < 0) {
			snprintf(g[0].why, sizeof(g[0].why), "%.150s line %d: %.100s (everyone refused until it's fixed)",
				 file, ln, cur.why);
			goto bad;
		}
		if (rc == 0)
			continue;
		if (cur.deny && cur.forward[0] && old)
			(*old)++;
		/*
		 * A "-" for this very device refuses it wherever the line stands: beside lines that
		 * would let it in, or after a "*" line that came first. A refusal that is in the file
		 * and doesn't refuse is the one mistake nobody would find.
		 */
		if (cur.deny && !refused && strcmp(dev, "*") && is_peer(dev, peer, 1)) {
			refused = 1;
			refusal = cur;
			refusal.line = ln;
		}
		which = !strcmp(dev, "*") ? 2 : is_peer(dev, peer, cur.deny) ? 1 : 0;
		if (!group)
			group = which;
		if (!which || which != group)
			continue;
		if (*n == GROUP_MAX) {
			snprintf(g[0].why, sizeof(g[0].why), "%s line %d: more than %d lines for %s (everyone refused until it's fixed)",
				 file, ln, GROUP_MAX, dev);
			goto bad;
		}
		cur.line = ln;
		g[(*n)++] = cur;
	}
	fclose(f);
	if (refused) {
		g[0] = refusal;
		*n = 1;
		return 1;
	}
	if (!*n) {
		g[0].line = -1;
		snprintf(g[0].why, sizeof(g[0].why), "not on the access list (%s)", file);
		return 0;
	}
	return 1;
bad:
	fclose(f);
	*n = 0;
	g[0].line = 0;
	g[0].users[0] = 0;
	errno = EINVAL;
	return -1;
}

/* Fill in what R says about the device's other lines, from its group G (N lines). */
static void group_facts(struct access_rule *r, const struct access_rule *g, int n)
{
	int i;

	r->nlines = r->anyforward = 0;
	for (i = 0; i < n; i++) {
		if (g[i].deny)
			continue;
		r->nlines++;
		if (g[i].forward[0])
			r->anyforward = 1;
	}
}

int access_lookup(const char *file, const char *peer, const char *user, struct access_rule *r)
{
	struct access_rule g[GROUP_MAX];
	int n, i, rc = load_group(file, peer, g, &n, NULL);

	if (rc < 0 && errno == ENOENT) {
		memset(r, 0, sizeof(*r));
		snprintf(r->users, sizeof(r->users), "*");
		r->nlines = 1;
		return 1;		/* no list: as before */
	}
	if (rc <= 0) {
		*r = g[0];
		return 0;
	}
	if (user) {
		for (i = 0; i < n && !access_user_ok(&g[i], user); i++)
			;
		if (i == n) {
			*r = g[0];
			r->deny = 1;
			snprintf(r->why, sizeof(r->why), "user %.32s isn't allowed from this device (%.150s line%s %d%s)",
				 user, file, n > 1 ? "s" : "", g[0].line, n > 1 ? " on" : "");
			group_facts(r, g, n);
			return 0;
		}
	} else {
		/* no name yet: the first line with a console; or the first line, to refuse with */
		for (i = 0; i < n && (g[i].deny || g[i].noconsole); i++)
			;
		if (i == n)
			i = 0;
	}
	*r = g[i];
	group_facts(r, g, n);
	if (r->deny) {
		snprintf(r->why, sizeof(r->why), "refused by %s line %d", file, r->line);
		return 0;
	}
	if (r->noconsole) {
		snprintf(r->why, sizeof(r->why), "%s line %d gives %s forwards only (noconsole)", file, r->line,
			 user ? user : "this device");
		return 0;
	}
	return 1;
}

int access_user_line(const char *file, const char *peer, const char *user, struct access_rule *r)
{
	struct access_rule g[GROUP_MAX];
	int n, i, rc = load_group(file, peer, g, &n, NULL);

	if (rc < 0 && errno == ENOENT) {
		memset(r, 0, sizeof(*r));
		snprintf(r->users, sizeof(r->users), "*");
		r->nlines = 1;
		return access_valid_user(user);	/* no list: anyone, as for the console */
	}
	if (rc <= 0) {
		*r = g[0];
		return 0;
	}
	for (i = 0; i < n && !access_user_ok(&g[i], user); i++)
		;
	if (i == n) {
		*r = g[0];
		snprintf(r->why, sizeof(r->why), "user %.32s isn't allowed from this device (%.150s)", user, file);
		return 0;
	}
	*r = g[i];
	group_facts(r, g, n);
	return 1;
}

int access_forward(const char *file, const char *peer, const char *user, int udp, int port, struct access_rule *r)
{
	struct access_rule g[GROUP_MAX];
	int n, i, rc = load_group(file, peer, g, &n, NULL);

	memset(r, 0, sizeof(*r));
	if (rc < 0 && errno == ENOENT) {
		snprintf(r->why, sizeof(r->why), "no access list (%s): nothing is forwarded", file);
		return 0;
	}
	if (rc <= 0) {
		*r = g[0];
		return 0;
	}
	for (i = 0; i < n && !(user && access_user_ok(&g[i], user)); i++)
		;
	if (i == n) {
		*r = g[0];
		snprintf(r->why, sizeof(r->why), "%s%.32s isn't allowed from this device (%s)", user ? "user " : "no user: ",
			 user ? user : "not logged in", file);
		return 0;
	}
	*r = g[i];
	if (!forward_has(r->forward, udp, port)) {
		snprintf(r->why, sizeof(r->why), "%s line %d doesn't forward %d/%s for %s", file, r->line, port,
			 udp ? "udp" : "tcp", user);
		return 0;
	}
	return 1;
}

int access_forward_wanted(const char *file, const char *peer, int local_only, char *why, size_t len)
{
	struct access_rule g[GROUP_MAX], r;
	int n, rc = load_group(file, peer, g, &n, NULL);

	if (rc < 0 && errno == ENOENT) {
		if (local_only) {
			snprintf(why, len, "no access list (%s): nothing is forwarded", file);
			return 0;
		}
		return 1;	/* -R: as before, for any device that may log in */
	}
	if (rc <= 0) {
		snprintf(why, len, "%s", g[0].why);
		return 0;
	}
	memset(&r, 0, sizeof(r));
	group_facts(&r, g, n);
	if (!r.nlines) {
		snprintf(why, len, "refused by %s line %d", file, g[0].line);
		return 0;
	}
	if (local_only && !r.anyforward) {
		snprintf(why, len, "no forward= for this device in %s", file);
		return 0;
	}
	return 1;
}

int access_old_forwards(const char *file)
{
	struct access_rule g[GROUP_MAX];
	int n, old = 0;

	load_group(file, "", g, &n, &old);
	return old;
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
			 li->le == 0 && li->cipher == CIPHER_E0 ? "is encrypted with E0 (a legacy pairing, or an adapter that has no "
			 "Secure Connections over classic; LE may do)" :
			 li->sc == 0 ? "was paired the legacy way" :
			 li->le == 0 && li->encrypted == 1 && li->cipher < 0 ? "was there before btconsole could see its cipher: "
			 "let it close and connect again" : "doesn't say how it was paired");
		return 0;
	}
	if (r->mitm && li->mitm != 1) {
		snprintf(why, len, "it needs an authenticated pairing, and this link %s",
			 li->mitm == 0 ? "was paired with Just Works" : "doesn't say how it was paired");
		return 0;
	}
	if (r->given && li->given != 1) {
		snprintf(why, len, "it needs a given key, and this link's %s",
			 li->given == 0 ? "comes from a pairing" : "isn't known to be one");
		return 0;
	}
	return 1;
}

int access_console(const char *file, const char *peer, const char *user, const struct link_info *li,
		   struct access_rule *r)
{
	char why[sizeof(r->why)];

	if (!access_lookup(file, peer, user, r))
		return 0;
	if (access_link_ok(r, li, why, sizeof(why)))
		return 1;
	memcpy(r->why, why, sizeof(why));
	return -1;
}

int access_console_any(const char *file, const char *peer, const struct link_info *li, char *why, size_t len)
{
	struct access_rule g[GROUP_MAX];
	char w[160];
	int n, i, rc = load_group(file, peer, g, &n, NULL), said = 0;

	if (rc <= 0)
		return rc < 0 && errno == ENOENT;	/* no list: anyone; a list that refuses: nobody */
	for (i = 0; i < n; i++) {
		if (g[i].deny || g[i].noconsole)
			continue;
		if (access_link_ok(&g[i], li, w, sizeof(w)))
			return 1;
		if (!said++)
			snprintf(why, len, "%s", w);
	}
	if (!said)
		snprintf(why, len, "none of its lines gives a console");
	return 0;
}

int access_forwarder(const char *file, const char *peer, const char *user, const struct link_info *li,
		     struct access_rule *r)
{
	char why[sizeof(r->why)];

	if (!access_user_line(file, peer, user, r))
		return 0;
	if (access_link_ok(r, li, why, sizeof(why)))
		return 1;
	memcpy(r->why, why, sizeof(why));
	return -1;
}

/* One line of the device's group, as btconsole devices shows it, appended to BUF. */
static void describe_line(const struct access_rule *r, char *buf, size_t len)
{
	size_t at = strlen(buf);

	if (at >= len)
		return;
	if (r->deny)
		snprintf(buf + at, len - at, "%srefused%s%s%s", at ? "; " : "", r->forward[0] ? " forward=" : "",
			 r->forward, r->forward[0] ? " (ignored: give it a user and noconsole)" : "");
	else
		snprintf(buf + at, len - at, "%s%s%s%s%s%s%s%s%s%s", at ? "; " : "", r->command[0] ? "command" : r->users,
			 r->sc ? " sc" : "", r->mitm ? " mitm" : "", r->given ? " given" : "", r->key ? " key" : "",
			 r->nopasswd ? " nopasswd" : "", r->noconsole ? " noconsole" : "",
			 r->forward[0] ? " forward=" : "", r->forward);
}

const char *access_describe(const char *file, const char *peer, char *buf, size_t len)
{
	struct access_rule g[GROUP_MAX];
	int n, i, rc;
	struct stat st;

	if (stat(file, &st) < 0 && errno == ENOENT)
		return NULL;
	rc = load_group(file, peer, g, &n, NULL);
	buf[0] = 0;
	if (rc < 0) {
		snprintf(buf, len, "no (bad file)");
		return buf;
	}
	if (rc == 0) {
		snprintf(buf, len, "no (not listed)");
		return buf;
	}
	for (i = 0; i < n; i++)
		describe_line(&g[i], buf, len);
	return buf;
}

/* ---- changing the file (btconsole devices allow / deny / unlist) ---- */

/* One line of the file, read for rewrite(): what it says, if it parses. */
struct fline {
	char *text;
	int rc;			/* parse_line's */
	char dev[40];
	struct access_rule r;
};

/* Whether a line belongs to PEER: its device, or a line for it that doesn't parse. */
static int is_peers(const struct fline *l, const char *peer)
{
	const char *t = l->text + strspn(l->text, " \t");

	if (l->rc == 1)
		return peer[0] == '@' ? !strcmp(l->dev, peer) : !strcasecmp(l->dev, peer);
	return l->rc < 0 && !strncasecmp(t, peer, strlen(peer)) && strchr(" \t\r\n", t[strlen(peer)]);
}

/*
 * Copy FILE to a new one with PEER's lines changed: NEW NULL drops them all; NEW with USERS "-"
 * replaces them all; otherwise NEW replaces the device's line for exactly USERS (and any "-"
 * line of its), or is added: before the device's first line for * (so that it counts), else after
 * its last line, else before the "*" lines. 1: a line was replaced or dropped.
 */
static int rewrite(const char *file, const char *peer, const char *users, const char *new)
{
	char tmp[512], buf[1024];
	struct fline *l = NULL;
	FILE *in, *out;
	int fd, n = 0, i, found = 0, at = -1, last = -1, star = -1, catchall = -1, rc = -1;

	in = fopen(file, "re");
	if (!in && errno != ENOENT)
		return -1;
	if (!in && !new)
		return 0;
	while (in && fgets(buf, sizeof(buf), in)) {
		struct fline *nl = realloc(l, (n + 1) * sizeof(*l));
		char copy[sizeof(buf)];

		if (!nl)
			goto out;
		l = nl;
		memset(&l[n], 0, sizeof(l[n]));
		l[n].text = strdup(buf);
		if (!l[n].text)
			goto out;
		snprintf(copy, sizeof(copy), "%s", buf);
		l[n].rc = parse_line(copy, l[n].dev, sizeof(l[n].dev), &l[n].r);
		n++;
	}
	if (in) {
		fclose(in);
		in = NULL;
	}
	for (i = 0; i < n; i++) {
		int mine = is_peers(&l[i], peer);

		if (mine)
			last = i;
		if (mine && catchall < 0 && l[i].rc == 1 && !l[i].r.deny && strchr(l[i].r.users, '*'))
			catchall = i;
		if (l[i].rc == 1 && !strcmp(l[i].dev, "*") && star < 0)
			star = i;
	}
	/* which of PEER's lines go; where NEW goes */
	for (i = 0; i < n; i++) {
		if (!is_peers(&l[i], peer))
			continue;
		if (!new || !strcmp(users, "-") || l[i].rc < 0 || l[i].r.deny || !strcmp(l[i].r.users, users)) {
			if (at < 0 && new && (!strcmp(users, "-") || (l[i].rc == 1 && !strcmp(l[i].r.users, users))))
				at = i;
			free(l[i].text);
			l[i].text = NULL;
			found = 1;
		}
	}
	if (new && at < 0) {
		if (catchall >= 0 && !strchr(users, '*'))
			at = catchall;
		else if (last >= 0)
			at = last + 1;
		else if (strcmp(peer, "*") && star >= 0)
			at = star;
		else
			at = n;
	}
	{
		char dir[512], *slash;

		snprintf(dir, sizeof(dir), "%s", file);
		slash = strrchr(dir, '/');
		if (slash && slash != dir) {
			*slash = 0;
			mkdir(dir, 0755);
		}
	}
	snprintf(tmp, sizeof(tmp), "%s.XXXXXX", file);
	fd = mkstemp(tmp);
	out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) {
		if (fd >= 0) {
			close(fd);
			unlink(tmp);
		}
		goto out;
	}
	if (!n)
		fputs("# btconsole access list: which paired device gets which console. See \"btconsole devices --help\".\n"
		      "# device            users        options\n", out);
	for (i = 0; i <= n; i++) {
		if (i == at)
			fputs(new, out);
		if (i == n || !l[i].text)
			continue;
		fputs(l[i].text, out);
		if (l[i].text[strlen(l[i].text) - 1] != '\n')
			fputc('\n', out);
	}
	fchmod(fileno(out), 0644);
	/* whole and on the disk before it takes the list's place: a list cut short still reads as one,
	 * and a device whose "-" was in the lost part would be let in by the "*" line */
	if (fflush(out) != 0 || ferror(out) || fsync(fileno(out)) != 0) {
		fclose(out);
		unlink(tmp);
		goto out;
	}
	if (fclose(out) != 0 || rename(tmp, file) < 0) {
		unlink(tmp);
		goto out;
	}
	rc = found;
out:
	if (in)
		fclose(in);
	for (i = 0; i < n; i++)
		free(l[i].text);
	free(l);
	return rc;
}

int access_set(const char *file, const char *peer, const char *users, const char *options)
{
	struct access_rule r;
	char line[1024], copy[1024], dev[40];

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
	return rewrite(file, peer, users, line) < 0 ? -1 : 0;
}

int access_unset(const char *file, const char *peer)
{
	return rewrite(file, peer, NULL, NULL);
}
