// SPDX-License-Identifier: GPL-2.0-or-later
/* The client's hosts file (hosts.h). */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hosts.h"

void host_init(struct host *h, const char *name)
{
	memset(h, 0, sizeof(*h));
	snprintf(h->name, sizeof(h->name), "%s", name ? name : "");
	h->channel = -1;
	h->le_random = -1;
}

static int is_address(const char *s)
{
	int i;

	if (strlen(s) != 17)
		return 0;
	for (i = 0; i < 17; i++)
		if (i % 3 == 2 ? (s[i] != ':' && s[i] != '-') : !isxdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

/* An address as AA:BB:CC:DD:EE:FF; anything else (a macOS ID) as it is. */
static void put_id(char *out, size_t len, const char *s)
{
	size_t i;

	if (!is_address(s)) {
		snprintf(out, len, "%s", s);
		return;
	}
	for (i = 0; i < 17 && i + 1 < len; i++)
		out[i] = s[i] == '-' ? ':' : toupper((unsigned char)s[i]);
	out[i] = 0;
}

static void put_le(struct host *h, const char *v)
{
	char id[40];
	const char *slash = strchr(v, '/');

	snprintf(id, sizeof(id), "%.*s", slash ? (int)(slash - v) : (int)strlen(v), v);
	put_id(h->le, sizeof(h->le), id);
	if (slash)
		h->le_random = !strcasecmp(slash + 1, "random") ? 1 : !strcasecmp(slash + 1, "public") ? 0 : -1;
}

static void add_other(struct host *h, const char *tok)
{
	size_t n = strlen(h->other);

	if (n + strlen(tok) + 2 < sizeof(h->other))
		snprintf(h->other + n, sizeof(h->other) - n, "%s%s", n ? " " : "", tok);
}

/*
 * One line (changed in place): 1 and *h if it is an entry. OLD: a line of ~/.bleconsole/hosts.
 * COMMENT, if not NULL, gets what followed a '#'.
 */
static int parse_line(char *line, int old, struct host *h, char *comment, size_t clen)
{
	char *hash = strchr(line, '#'), *save = NULL, *tok;
	int pos = 0;

	if (comment)
		snprintf(comment, clen, "%s", hash ? hash + 1 : "");
	if (comment)
		comment[strcspn(comment, "\r\n")] = 0;
	if (hash)
		*hash = 0;
	tok = strtok_r(line, " \t\r\n", &save);
	if (!tok)
		return 0;
	host_init(h, tok);
	while ((tok = strtok_r(NULL, " \t\r\n", &save))) {
		char *eq = strchr(tok, '=');

		pos++;
		if (eq) {
			const char *v = eq + 1;
			size_t k = eq - tok;

			if (k == 7 && !strncmp(tok, "classic", k) && is_address(v))
				put_id(h->classic, sizeof(h->classic), v);
			else if (k == 7 && !strncmp(tok, "channel", k))
				h->channel = atoi(v);
			else if (k == 2 && !strncmp(tok, "le", k))
				put_le(h, v);
			else if (k == 7 && !strncmp(tok, "profile", k))
				snprintf(h->profile, sizeof(h->profile), "%s", v);
			else if (k == 4 && !strncmp(tok, "user", k) && strlen(v) < sizeof(h->user))
				snprintf(h->user, sizeof(h->user), "%s", v);
			else if (k == 8 && !strncmp(tok, "identity", k) && strlen(v) < sizeof(h->identity[0]) &&
				 h->nidentity < HOST_IDENTITIES)
				snprintf(h->identity[h->nidentity++], sizeof(h->identity[0]), "%s", v);
			else if (k == 3 && !strncmp(tok, "box", k) && !strcmp(v, "btconsole"))
				h->box = 1;
			else if (k == 3 && !strncmp(tok, "key", k) && *v && strlen(v) < sizeof(h->key))
				snprintf(h->key, sizeof(h->key), "%s", v);
			else if (k == 4 && !strncmp(tok, "last", k))
				snprintf(h->last, sizeof(h->last), "%s", v);
			else if (k == 9 && !strncmp(tok, "rfcomm_ms", k))
				h->rfcomm_ms = atol(v);
			else if (k == 8 && !strncmp(tok, "l2cap_ms", k))
				h->l2cap_ms = atol(v);
			else
				add_other(h, tok);
			continue;
		}
		/* the short forms */
		if (!old && pos == 1) {
			if (!is_address(tok))
				return 0;
			put_id(h->classic, sizeof(h->classic), tok);
		} else if (!old && pos == 2) {
			h->channel = atoi(tok);
		} else if (old && pos == 1) {
			put_id(h->le, sizeof(h->le), tok);
		} else if (old && (!strcasecmp(tok, "public") || !strcasecmp(tok, "random"))) {
			h->le_random = tok[0] == 'r' || tok[0] == 'R';
		} else if (old) {
			snprintf(h->profile, sizeof(h->profile), "%s", tok);
		}
	}
	return h->classic[0] || h->le[0];
}

/* Each entry of PATH; stops when fn returns nonzero, and returns that. */
static int each(const char *path, int old, int (*fn)(const struct host *h, void *ud), void *ud)
{
	char line[4096];
	struct host h;
	int r = 0;
	FILE *f;

	if (!path || !(f = fopen(path, "re")))
		return 0;
	while (!r && fgets(line, sizeof(line), f))
		if (parse_line(line, old, &h, NULL, 0))
			r = fn(&h, ud);
	fclose(f);
	return r;
}

struct find {
	const char *name;
	struct host *out;
};

/* A name as the file has it: what format() writes for whitespace and '#' is '-', so "living room" is
 * living-room's entry */
static int clean_char(int c)
{
	return isspace(c) || c == '#' ? '-' : tolower(c);
}

static int name_eq(const char *a, const char *b)
{
	for (; *a && *b; a++, b++)
		if (clean_char((unsigned char)*a) != clean_char((unsigned char)*b))
			return 0;
	return !*a && !*b;
}

static int find_fn(const struct host *h, void *ud)
{
	struct find *f = ud;

	if (!name_eq(h->name, f->name))
		return 0;
	*f->out = *h;
	return 1;
}

int hosts_lookup(const char *path, const char *old_path, const char *name, struct host *out)
{
	struct host o;
	struct find f = { name, out };
	struct find g = { name, &o };
	int found = each(path, 0, find_fn, &f);

	if (!each(old_path, 1, find_fn, &g))
		return found;
	if (!found) {
		*out = o;
		return 1;
	}
	if (!out->le[0]) {
		snprintf(out->le, sizeof(out->le), "%s", o.le);
		out->le_random = o.le_random;
	}
	/* the LE file says nus for btconsole serve's boxes: a profile only for a serial adapter */
	if (!out->profile[0] && strcasecmp(o.profile, "nus"))
		snprintf(out->profile, sizeof(out->profile), "%s", o.profile);
	return 1;
}

struct each_new {
	const char *path;
	int (*fn)(const struct host *h, void *ud);
	void *ud;
};

static int old_fn(const struct host *h, void *ud)
{
	struct each_new *e = ud;
	struct host x;

	if (hosts_lookup(e->path, NULL, h->name, &x))
		return 0;	/* the new file has it */
	return e->fn(h, e->ud);
}

int hosts_each(const char *path, const char *old_path, int (*fn)(const struct host *h, void *ud), void *ud)
{
	struct each_new e = { path, fn, ud };
	int r = each(path, 0, fn, ud);

	return r ? r : each(old_path, 1, old_fn, &e);
}

static void format(char *out, size_t len, const struct host *h, const char *comment)
{
	char clean[128];
	size_t n;
	int i;

	for (i = 0; h->name[i] && i < 127; i++)
		clean[i] = isspace((unsigned char)h->name[i]) || h->name[i] == '#' ? '-' : h->name[i];
	clean[i] = 0;
	n = snprintf(out, len, "%-16s", clean);
#define ADD(...) do { if (n < len) n += snprintf(out + n, len - n, __VA_ARGS__); } while (0)
	if (h->classic[0])
		ADD(" classic=%s", h->classic);
	if (h->channel > 0)
		ADD(" channel=%d", h->channel);
	if (h->le[0])
		ADD(" le=%s%s", h->le, h->le_random == 1 ? "/random" : h->le_random == 0 ? "/public" : "");
	if (h->profile[0])
		ADD(" profile=%s", h->profile);
	if (h->user[0])
		ADD(" user=%s", h->user);
	for (i = 0; i < h->nidentity; i++)
		ADD(" identity=%s", h->identity[i]);
	if (h->box)
		ADD(" box=btconsole");
	if (h->key[0])
		ADD(" key=%s", h->key);
	if (h->last[0])
		ADD(" last=%s", h->last);
	if (h->rfcomm_ms > 0)
		ADD(" rfcomm_ms=%ld", h->rfcomm_ms);
	if (h->l2cap_ms > 0)
		ADD(" l2cap_ms=%ld", h->l2cap_ms);
	if (h->other[0])
		ADD(" %s", h->other);
	if (comment && *comment)
		ADD("    #%s", comment);
	ADD("\n");
#undef ADD
}

int hosts_save(const char *path, const struct host *h)
{
	char tmp[PATH_MAX], dir[PATH_MAX], line[4096], copy[4096], comment[256], *slash;
	int done = 0, e;
	struct host x;
	FILE *in, *out;

	snprintf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = 0;
		mkdir(dir, 0700);
	}
	/* a file of this process's own, made new: two clients saving at once don't write the same
	 * one, and a link somebody left under that name isn't followed (a client run with sudo) */
	/*
	 * The file as it is first: one that is there and can't be read (a run with sudo left it
	 * root's) is not "no file", and isn't written over with the one entry this run knows.
	 */
	in = fopen(path, "re");
	if (!in && errno != ENOENT)
		return -1;
	snprintf(tmp, sizeof(tmp), "%s.new.%d", path, (int)getpid());
	unlink(tmp);
	{
		int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		struct stat st;

		/* whose the file was, and how open: it stays that (a new one: the user's, 0644 as before) */
		if (fd >= 0 && in && fstat(fileno(in), &st) == 0) {
			if (fchown(fd, st.st_uid, st.st_gid) < 0) { }
			fchmod(fd, st.st_mode & 0777);
		} else if (fd >= 0) {
			fchmod(fd, 0644);
		}
		out = fd >= 0 ? fdopen(fd, "w") : NULL;
		if (!out && fd >= 0)
			close(fd);
	}
	if (!out) {
		if (in)
			fclose(in);
		return -1;
	}
	if (!in)
		fputs("# btconsole hosts: name  key=value ...\n"
		      "#   classic=ADDRESS channel=N   RFCOMM;  le=ADDRESS/public|random   Bluetooth LE\n"
		      "#   profile=NAME   a BLE serial adapter's kind (btconsole --profiles)\n"
		      "#   user=NAME identity=[USER:]FILE   who logs in, with which key first (as ssh's User, IdentityFile)\n"
		      "# \"btconsole NAME\" connects to it. Names found among the paired devices or in a scan are\n"
		      "# added here, and what was learned connecting (last=, *_ms) is kept up to date.\n", out);
	while (in && fgets(line, sizeof(line), in)) {
		snprintf(copy, sizeof(copy), "%s", line);
		if (!done && parse_line(copy, 0, &x, comment, sizeof(comment)) && name_eq(x.name, h->name)) {
			format(line, sizeof(line), h, comment);
			done = 1;
		}
		fputs(line, out);
		if (!strchr(line, '\n'))
			fputc('\n', out);
	}
	if (in)
		fclose(in);
	if (!done) {
		format(line, sizeof(line), h, NULL);
		fputs(line, out);
	}
	if (fclose(out) != 0 || rename(tmp, path) < 0) {
		e = errno;
		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}
