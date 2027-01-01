// SPDX-License-Identifier: GPL-2.0-or-later
/* The keys this machine was given: see givenkeys.h. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "givenkeys.h"
#include "vendor/monocypher/monocypher-ed25519.h"

/* ---- the directory ---- */

/* Root's or the caller's own, and nobody else can do what MODE says to it. */
static int private(const struct stat *st, mode_t mode)
{
	return (st->st_uid == 0 || st->st_uid == geteuid()) && !(st->st_mode & mode);
}

/* The one key's line in a file's text; blank lines and # lines may stand around it. NULL: none, or more than one. */
static const char *only_line(const char *text, size_t n, size_t *len)
{
	const char *found = NULL, *end = text + n, *p, *nl;

	for (p = text; p < end; p = nl + 1) {
		size_t l;

		nl = memchr(p, '\n', (size_t)(end - p));
		if (!nl)
			nl = end;
		l = (size_t)(nl - p);
		if (l && p[l - 1] == '\r')
			l--;
		if (!l || *p == '#')
			continue;
		if (found)
			return NULL;
		found = p;
		*len = l;
	}
	return found;
}

static int load_file(int dfd, const char *name, struct lk_key *k, const char **why)
{
	int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC), r = -1;
	const char *line;
	struct stat st;
	char text[2048];
	size_t len = 0;
	ssize_t n;

	if (fd < 0) {
		*why = strerror(errno);
		return -1;
	}
	n = fstat(fd, &st) < 0 ? -1 : 0;
	if (n < 0)
		*why = strerror(errno);
	else if (!S_ISREG(st.st_mode))
		*why = "not a file";
	else if (!private(&st, 077))
		*why = "it has to be root's, and nobody else may read or write it (chmod 600)";
	else if ((n = read(fd, text, sizeof(text))) < 0)
		*why = strerror(errno);
	else if ((size_t)n == sizeof(text))
		*why = "too long for a key";
	else if (!(line = only_line(text, (size_t)n, &len)))
		*why = "not one key";
	else
		r = lk_parse(line, len, k, why);
	explicit_bzero(text, sizeof(text));
	close(fd);
	return r;
}

static int by_file(const void *a, const void *b)
{
	return strcmp(((const struct gk *)a)->file, ((const struct gk *)b)->file);
}

struct gk *gk_load(const char *dir, int *n, gk_say say, void *ud)
{
	int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	struct gk *g = NULL;
	struct dirent *e;
	struct stat st;
	int room = 0;
	DIR *d;

	*n = 0;
	if (dfd < 0) {
		if (errno != ENOENT && say)
			say(ud, "%s: %s: no given keys", dir, strerror(errno));
		return NULL;
	}
	if (fstat(dfd, &st) < 0 || !private(&st, 022)) {
		if (say)
			say(ud, "%s: it has to be root's, and nobody else may write in it: no given keys", dir);
		close(dfd);
		return NULL;
	}
	d = fdopendir(dfd);
	if (!d) {
		close(dfd);
		return NULL;
	}
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		const char *why = "";
		struct lk_key k;

		if (e->d_name[0] == '.' || l < 5 || strcmp(e->d_name + l - 4, ".key"))
			continue;
		if (l >= sizeof(g->file)) {
			if (say)
				say(ud, "%s/%.40s...: ignored: its name is too long", dir, e->d_name);
			continue;
		}
		if (load_file(dfd, e->d_name, &k, &why) < 0) {
			if (say)
				say(ud, "%s/%s: ignored: %s", dir, e->d_name, why);
			continue;
		}
		if (*n == room) {	/* by hand and not with realloc(), which leaves copies of the secrets behind */
			struct gk *more = calloc((size_t)room + 32, sizeof(*g));

			if (!more) {
				explicit_bzero(&k, sizeof(k));
				break;
			}
			if (*n)
				memcpy(more, g, (size_t)*n * sizeof(*g));
			gk_free(g, *n);
			g = more;
			room += 32;
		}
		g[*n].k = k;
		memcpy(g[*n].file, e->d_name, l + 1);
		explicit_bzero(&k, sizeof(k));
		(*n)++;
	}
	closedir(d);
	if (*n)
		qsort(g, (size_t)*n, sizeof(*g), by_file);
	return g;
}

void gk_free(struct gk *g, int n)
{
	if (g && n)
		explicit_bzero(g, (size_t)n * sizeof(*g));
	free(g);
}

/* ---- which side this is ---- */

static int same(const struct lk_addr *a, const struct lk_addr *b)
{
	return a->is_static == b->is_static && !memcmp(a->addr, b->addr, 6);
}

enum gk_role gk_role(const struct lk_key *k, const struct lk_addr *local)
{
	if (k->has_client && same(&k->client, local))
		return k->has_box ? GK_CLIENT : GK_KEPT;
	if (k->has_box && !same(&k->box, local))
		return k->has_client ? GK_NOT_OURS : GK_KEPT;
	return k->has_client ? GK_BOX : GK_BOX_ANY;
}

int gk_link_key(const struct lk_key *k, enum gk_role role, const struct lk_addr *local, const struct lk_addr *peer,
		uint8_t le[16])
{
	int box = role == GK_BOX || role == GK_BOX_ANY;
	uint8_t classic[16];
	const char *why;
	int r;

	if (!box && role != GK_CLIENT)
		return -1;
	r = lk_link_keys(k, box ? local : peer, box ? peer : local, le, classic, &why);
	explicit_bzero(classic, sizeof(classic));
	return r;
}

/* ---- the keys that are in place ---- */

static int info_path(char *out, size_t len, const char *storage, const char *local, const char *peer)
{
	int n = snprintf(out, len, "%s/%s/%s/info", storage, local, peer);

	return n > 0 && (size_t)n < len ? 0 : -1;
}

int gk_stored(const char *storage, const char *local, const char *peer, uint8_t le[16])
{
	static const char *const groups[] = { "PeripheralLongTermKey", "SlaveLongTermKey", "LongTermKey" };
	char path[512], hex[64] = "";
	unsigned v;
	size_t i;

	if (info_path(path, sizeof(path), storage, local, peer) < 0)
		return -1;
	for (i = 0; i < 3 && !hex[0]; i++)
		if (keyfile_get(path, groups[i], "Key", hex, sizeof(hex)) < 0)
			hex[0] = 0;
	for (i = 0; i < 16 && sscanf(hex + (strlen(hex) >= 32 ? 2 * i : strlen(hex)), "%2x", &v) == 1; i++)
		le[i] = (uint8_t)v;
	explicit_bzero(hex, sizeof(hex));
	return i == 16 ? 0 : -1;
}

int gk_paired(const char *storage, const char *local, const char *peer)
{
	char path[512], v[64];
	uint8_t le[16];
	int r;

	if (info_path(path, sizeof(path), storage, local, peer) < 0)
		return 0;
	r = keyfile_get(path, "LinkKey", "Key", v, sizeof(v)) == 0 || gk_stored(storage, local, peer, le) == 0;
	explicit_bzero(v, sizeof(v));
	explicit_bzero(le, sizeof(le));
	return r;
}

void gk_facts(struct link_info *li, const char *dir, const char *storage, const char *local, const char *peer)
{
	static const enum gk_role roles[] = { GK_BOX, GK_CLIENT };
	struct lk_addr l, p;
	uint8_t have[16], le[16];
	const char *why;
	struct gk *g;
	int n, i, t;

	li->given = li->anyclient = 0;
	li->key[0] = 0;
	if (li->le == 0 || lk_addr_parse(local, &l, &why) < 0 || lk_addr_parse(peer, &p, &why) < 0 ||
	    gk_stored(storage, local, peer, have) < 0)
		return;
	g = gk_load(dir, &n, NULL, NULL);
	for (i = 0; i < n && !li->given; i++)
		for (t = 0; t < 4 && !li->given; t++) {	/* both ways round, and PEER public or static: the file doesn't say */
			p.is_static = t >> 1;
			if (gk_link_key(&g[i].k, roles[t & 1], &l, &p, le) == 0 && crypto_verify16(le, have) == 0) {
				li->given = 1;
				li->anyclient = !(t & 1) && gk_role(&g[i].k, &l) == GK_BOX_ANY;
				snprintf(li->key, sizeof(li->key), "%s", g[i].k.name);
			}
		}
	explicit_bzero(have, sizeof(have));
	explicit_bzero(le, sizeof(le));
	gk_free(g, n);
}

void gk_sum(const uint8_t le[16], char out[17])
{
	static const char label[] = "btconsole given key";
	uint8_t m[sizeof(label) + 16], h[64];
	int i;

	memcpy(m, label, sizeof(label));
	memcpy(m + sizeof(label), le, 16);
	crypto_sha512(h, m, sizeof(m));
	for (i = 0; i < 8; i++)
		snprintf(out + 2 * i, 3, "%02x", h[i]);
	explicit_bzero(m, sizeof(m));
}

/* ---- writing ---- */

/* TEXT as PATH's whole content, on the disk before it takes the old one's place. */
static int write_whole(const char *path, const char *text, size_t len, mode_t mode)
{
	char tmp[600];
	int fd, e;

	snprintf(tmp, sizeof(tmp), "%s.%d.new", path, (int)getpid());
	unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (write(fd, text, len) == (ssize_t)len && fchmod(fd, mode) == 0 && fsync(fd) == 0) {
		if (close(fd) == 0 && rename(tmp, path) == 0)
			return 0;
		fd = -1;
	}
	e = errno ? errno : EIO;
	if (fd >= 0)
		close(fd);
	unlink(tmp);
	errno = e;
	return -1;
}

void gk_file_name(char *out, size_t len, const struct lk_key *k, int bound)
{
	const uint8_t *a = k->box.addr;

	if (bound)
		snprintf(out, len, "%s+%02X%02X%02X%02X%02X%02X.key", k->name, a[0], a[1], a[2], a[3], a[4], a[5]);
	else
		snprintf(out, len, "%s.key", k->name);
}

int gk_save(const char *dir, const char *file, const struct lk_key *k)
{
	char path[500], line[LK_LINE_MAX + 1], up[400], *slash;
	const char *why;
	size_t n;
	int r;

	snprintf(up, sizeof(up), "%s", dir);
	if ((slash = strrchr(up, '/')) && slash != up) {
		*slash = 0;
		mkdir(up, 0755);
	}
	if (mkdir(dir, 0700) < 0 && errno != EEXIST)
		return -1;
	n = lk_line(k, line, &why);
	if (!n) {
		errno = EINVAL;
		return -1;
	}
	line[n++] = '\n';
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	r = write_whole(path, line, n, 0600);
	explicit_bzero(line, sizeof(line));
	return r;
}

int gk_random(struct lk_key *k)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, k->secret, sizeof(k->secret));
	close(fd);
	if (n == (ssize_t)sizeof(k->secret))
		return 0;
	errno = EIO;
	return -1;
}

static int is_key_group(const char *sect)
{
	static const char *const groups[] = { "LinkKey", "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey",
					      "IdentityResolvingKey", "LocalSignatureKey", "RemoteSignatureKey" };
	size_t i;

	for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
		if (!strcmp(sect, groups[i]))
			return 1;
	return 0;
}

int gk_write_info(const char *storage, const char *local, const struct lk_addr *peer, const uint8_t le[16])
{
	static const char *const groups[] = { "PeripheralLongTermKey", "SlaveLongTermKey" };
	char path[512], who[25], line[1024], sect[64] = "", *text = NULL;
	int general = 0, i, k, r;
	size_t len = 0;
	FILE *in, *out;

	lk_addr_str(peer, who);
	who[17] = 0;
	snprintf(path, sizeof(path), "%s/%s", storage, local);
	if (le) {
		mkdir(storage, 0700);
		mkdir(path, 0700);
		snprintf(path, sizeof(path), "%s/%s/%s", storage, local, who);
		mkdir(path, 0700);
	}
	if (info_path(path, sizeof(path), storage, local, who) < 0) {
		errno = ENAMETOOLONG;
		return -1;
	}
	in = fopen(path, "re");
	if (!in && (errno != ENOENT || !le))
		return errno == ENOENT ? 0 : -1;
	out = open_memstream(&text, &len);
	if (!out) {
		if (in)
			fclose(in);
		return -1;
	}
	while (in && fgets(line, sizeof(line), in)) {
		if (line[0] == '[') {
			sscanf(line, "[%63[^]]", sect);
			if (is_key_group(sect))
				continue;
			fputs(line, out);
			if (!strcmp(sect, "General") && le && !general++)
				fprintf(out, "AddressType=%s\n", peer->is_static ? "static" : "public");
			continue;
		}
		if (is_key_group(sect) || (le && !strcmp(sect, "General") && !strncmp(line, "AddressType=", 12)))
			continue;
		fputs(line, out);
		if (!strchr(line, '\n'))
			fputc('\n', out);
	}
	if (in)
		fclose(in);
	if (le && !general)
		fprintf(out, "[General]\nAddressType=%s\nSupportedTechnologies=LE;\n\n", peer->is_static ? "static" : "public");
	for (i = 0; le && i < 2; i++) {
		fprintf(out, "[%s]\nKey=", groups[i]);
		for (k = 0; k < 16; k++)
			fprintf(out, "%02X", le[k]);
		/* an authenticated key of Secure Connections, which serves both roles */
		fputs("\nAuthenticated=3\nEncSize=16\nEDiv=0\nRand=0\n\n", out);
	}
	r = fclose(out) == 0 ? write_whole(path, text, len, 0600) : -1;
	if (text)
		explicit_bzero(text, len);
	free(text);
	explicit_bzero(line, sizeof(line));
	return r;
}

/* ---- a client's list of the boxes it has a key for ---- */

int gk_boxes_write(const char *path, const char *dir, const struct lk_addr *local, int n)
{
	char box[25], client[25], *text = NULL;
	struct gk *g;
	size_t len = 0;
	int count, i, k, boxes = 0, r;
	FILE *out = open_memstream(&text, &len);

	if (!out)
		return -1;
	fputs("# The boxes that this machine has a given key for (btconsole devices key): btconsole reads this list, so\n"
	      "# as never to pair with one of them. \"btconsole devices key\" writes it.\n"
	      "# box  key's name  this machine's adapter\n", out);
	g = gk_load(dir, &count, NULL, NULL);
	for (i = 0; i < count; i++)
		for (k = 0; k < n; k++)
			if (gk_role(&g[i].k, &local[k]) == GK_CLIENT) {
				lk_addr_str(&g[i].k.box, box);
				lk_addr_str(&g[i].k.client, client);
				fprintf(out, "%s %s %.17s\n", box, g[i].k.name, client);
				boxes++;
			}
	gk_free(g, count);
	if (fclose(out) != 0) {
		free(text);
		return -1;
	}
	if (boxes)
		r = write_whole(path, text, len, 0644);
	else
		r = unlink(path) < 0 && errno != ENOENT ? -1 : 0;
	free(text);
	return r;
}

int gk_boxes_find(const char *path, const char *box, char name[LK_NAME_MAX + 1], int *is_static, char adapter[18])
{
	char line[256], addr[32], nm[64], ad[32];
	FILE *f = fopen(path, "re");
	int found = 0;

	while (f && !found && fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || sscanf(line, "%31s %63s %31s", addr, nm, ad) != 3 || strncasecmp(addr, box, 17) ||
		    !lk_name_ok(nm) || strlen(ad) != 17)
			continue;
		found = 1;
		memcpy(name, nm, strlen(nm) + 1);	/* a name: it fits */
		*is_static = !strcmp(addr + 17, "/static");
		memcpy(adapter, ad, 18);
	}
	if (f)
		fclose(f);
	return found;
}
