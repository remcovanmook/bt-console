// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * How a link is protected, the part every client shares, the Windows ones included: the report,
 * the verdict, the warning, and finding the report in the output (link.h). link.c has the rest.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#define isatty _isatty
#define STDERR_FILENO 2
#else
#include <unistd.h>
#endif

#include "link.h"

/* ---- the report ---- */

static const char *tri(int v) { return v < 0 ? "?" : v ? "yes" : "no"; }

void link_format(const struct link_info *li, char *out, size_t len)
{
	snprintf(out, len, "link=%s encryption=%s keysize=%d mitm=%s%s%s",
		 li->le < 0 ? "?" : li->le ? "le" : "classic",
		 li->encrypted == 0 ? "none" : li->sc == 1 ? "sc" : li->sc == 0 ? "legacy" : li->encrypted == 1 ? "yes" : "?",
		 li->keysize, tri(li->mitm),
		 li->le != 0 || li->cipher < 0 ? "" : li->cipher == CIPHER_E0 ? " cipher=e0" : " cipher=aes-ccm",
		 li->given == 1 ? " key=given" : "");
}

static const char *field(const char *s, const char *key)
{
	size_t kl = strlen(key);

	for (; (s = strstr(s, key)); s += kl)
		if (s[kl] == '=')
			return s + kl + 1;
	return NULL;
}

void link_parse(const char *s, struct link_info *li)
{
	const char *v;

	*li = (struct link_info)LINK_UNKNOWN;
	if ((v = field(s, "link")))
		li->le = !strncmp(v, "le", 2) ? 1 : !strncmp(v, "classic", 7) ? 0 : -1;
	if ((v = field(s, "encryption"))) {
		if (!strncmp(v, "none", 4))
			li->encrypted = 0;
		else if (strncmp(v, "?", 1))
			li->encrypted = 1;
		li->sc = !strncmp(v, "sc", 2) ? 1 : !strncmp(v, "legacy", 6) ? 0 : -1;
	}
	if ((v = field(s, "keysize")))
		li->keysize = atoi(v);
	if ((v = field(s, "mitm")))
		li->mitm = !strncmp(v, "yes", 3) ? 1 : !strncmp(v, "no", 2) ? 0 : -1;
	if ((v = field(s, "cipher")))
		li->cipher = !strncmp(v, "e0", 2) ? CIPHER_E0 : !strncmp(v, "aes-ccm", 7) ? CIPHER_CCM : -1;
	if ((v = field(s, "key")))
		li->given = !strncmp(v, "given", 5) ? 1 : -1;
}

void link_ping_line(const char *pong, const struct link_info *local)
{
	struct link_info li = *local, theirs;
	char what[128], why[512];
	int v;

	link_parse(pong, &theirs);
	if (!strstr(pong, "encryption=") && li.encrypted != 0)
		return;		/* an older server, and nothing wrong that we saw ourselves */
	link_merge(&li, &theirs);
	v = link_verdict(&li, what, sizeof(what), why, sizeof(why));
	printf("  link: %s\n", what);
	if (v != LINK_GOOD)
		printf("  WARNING: %s\n", why);
}

void link_merge(struct link_info *ours, const struct link_info *theirs)
{
	if (ours->le < 0)
		ours->le = theirs->le;
	if (ours->encrypted < 0 || theirs->encrypted == 0)	/* no encryption, said by either: none */
		ours->encrypted = ours->encrypted == 0 ? 0 : theirs->encrypted;
	if (ours->sc < 0)
		ours->sc = theirs->sc;
	if (ours->cipher < 0)
		ours->cipher = theirs->cipher;
	if (ours->le == 0 && ours->cipher == CIPHER_E0)	/* whatever the far end makes of the key */
		ours->sc = 0;
	if (ours->mitm < 0)
		ours->mitm = theirs->mitm;
	if (ours->given < 0)
		ours->given = theirs->given;
	if (theirs->keysize && (!ours->keysize || theirs->keysize < ours->keysize))
		ours->keysize = theirs->keysize;
}

int link_verdict(const struct link_info *li, char *what, size_t wlen, char *why, size_t ylen)
{
	char key[32] = "";

	*why = 0;
	if (li->keysize)
		snprintf(key, sizeof(key), ", %d-byte key", li->keysize);
	if (li->encrypted == 0) {
		snprintf(what, wlen, "NOT encrypted");
		snprintf(why, ylen, "This connection is not encrypted: anyone within radio range can read it, "
			 "passwords included.");
		return LINK_NONE;
	}
	if (li->encrypted < 0) {
		snprintf(what, wlen, "encryption not known");
		snprintf(why, ylen, "This client can't tell whether the connection is encrypted, and the far end "
			 "doesn't say (a btconsole server does). Assume it isn't: don't type a "
			 "password you use anywhere else.");
		return LINK_UNSURE;
	}
	if (li->le == 0 && li->cipher == CIPHER_E0) {
		snprintf(what, wlen, "encrypted, but only with E0%s", key);
		snprintf(why, ylen, "This link is encrypted with E0, the old cipher of classic Bluetooth, which is weak. Either the "
			 "devices paired without Secure Connections (remove the pairing on both sides and pair again), or "
			 "one of the two adapters can't do better over classic Bluetooth: then use Bluetooth LE "
			 "(--no-rfcomm).");
		return LINK_WEAK;
	}
	if (li->sc == 0) {
		snprintf(what, wlen, "encrypted, but paired the legacy way%s", key);
		snprintf(why, ylen, li->le == 1 ?
			 "The devices paired with LE legacy pairing: anyone who recorded that pairing over the "
			 "air can decrypt this connection, passwords included. Remove the pairing on both sides "
			 "and pair again; it takes Secure Connections on both." :
			 "The devices paired without Secure Connections (P-192 keys, E0 encryption), which is "
			 "weak. Remove the pairing on both sides and pair again; it takes Secure Connections "
			 "on both.");
		return LINK_WEAK;
	}
	if (li->keysize && li->keysize < 16) {
		snprintf(what, wlen, "encrypted, but with a short key%s", key);
		snprintf(why, ylen, "The encryption key is only %d bytes, where 16 is normal: short keys can be "
			 "broken (the KNOB attack). One of the two devices asked for it, or someone in between did.",
			 li->keysize);
		return LINK_WEAK;
	}
	if (li->sc == 1 && li->given == 1)
		snprintf(what, wlen, "encrypted: Secure Connections%s, a given key, no pairing", key);
	else if (li->sc == 1)
		snprintf(what, wlen, "encrypted: Secure Connections%s, %s pairing", key,
			 li->mitm == 1 ? "authenticated" : "Just Works");
	else
		snprintf(what, wlen, "encrypted%s (how it paired: not known)", key);
	return LINK_GOOD;
}

int client_verbose;

void link_news(const char *prog, const struct link_info *local, const char *report, int *shown)
{
	struct link_info li = *local, theirs;
	char what[128], why[512];
	int v;

	if (report) {
		link_parse(report, &theirs);
		link_merge(&li, &theirs);
	}
	v = link_verdict(&li, what, sizeof(what), why, sizeof(why));
	if (v == LINK_GOOD) {
		if (report && client_verbose)
			fprintf(stderr, "[%s] link %s\r\n", prog, what);
	} else if (v != *shown) {
		link_warn(v, why);
	}
	*shown = v;
}

void link_warn(int verdict, const char *why)
{
	static const char *const titles[] = {
		[LINK_NONE] = "WARNING: THIS CONNECTION IS NOT ENCRYPTED",
		[LINK_WEAK] = "WARNING: THIS CONNECTION IS ONLY WEAKLY ENCRYPTED",
		[LINK_UNSURE] = "WARNING: THIS CONNECTION MAY NOT BE ENCRYPTED",
	};
	enum { W = 72 };	/* inside the box */
	const char *on = isatty(STDERR_FILENO) ? "\033[1;97;41m" : "", *off = *on ? "\033[0m" : "";
	char bar[W + 7], line[W + 1];
	const char *p = why;

	if (verdict == LINK_GOOD)
		return;
	memset(bar, '!', W + 6);
	bar[W + 6] = 0;
	fprintf(stderr, "\r\n%s%s%s\r\n", on, bar, off);
	fprintf(stderr, "%s!!  %-*s  !!%s\r\n", on, W - 2, titles[verdict], off);
	fprintf(stderr, "%s!!  %-*s  !!%s\r\n", on, W - 2, "", off);
	while (*p) {	/* the reason, wrapped */
		size_t n = strlen(p), cut = n;

		if (n > W - 2) {
			for (cut = W - 2; cut > 0 && p[cut] != ' '; cut--)
				;
			if (!cut)
				cut = W - 2;
		}
		snprintf(line, sizeof(line), "%.*s", (int)cut, p);
		fprintf(stderr, "%s!!  %-*s  !!%s\r\n", on, W - 2, line, off);
		p += cut;
		while (*p == ' ')
			p++;
	}
	fprintf(stderr, "%s%s%s\r\n\r\n", on, bar, off);
}

/* ---- the report in the output ---- */

/* Which of the prefixes C goes on (at position AT, of those in MAYBE). */
static int prefixes_with(int maybe, size_t at, char c)
{
	static const char link_prefix[] = LINK_OSC, auth_prefix[] = LINK_AUTH_OSC;
	int m = 0;

	if ((maybe & LINK_FOUND) && link_prefix[at] == c)
		m |= LINK_FOUND;
	if ((maybe & AUTH_FOUND) && auth_prefix[at] == c)
		m |= AUTH_FOUND;
	return m;
}

size_t link_scan_feed(struct link_scan *st, const char *in, size_t n, char *out, int *found)
{
	const size_t plen = sizeof(LINK_OSC) - 1;	/* LINK_AUTH_OSC's too */
	size_t o = 0, i;
	int m;

	*found = 0;
	for (i = 0; i < n; i++) {
		char c = in[i];

		if (st->in_report) {
			if (c == '\a') {
				st->cur[st->have] = 0;
				if (st->in_report == LINK_FOUND) {
					snprintf(st->report, sizeof(st->report), "%s", st->cur);
				} else if (st->nauth < (int)(sizeof(st->auth) / sizeof(st->auth[0]))) {
					memcpy(st->auth[st->nauth++], st->cur, sizeof(st->cur));
				}	/* else: more than the box ever sends at once */
				*found |= st->in_report;
				st->in_report = 0;
				st->have = 0;
			} else if (st->have + 1 < sizeof(st->cur)) {
				st->cur[st->have++] = c;
			}	/* else: too long, the rest is dropped until BEL */
			continue;
		}
		if (!st->have)
			st->maybe = LINK_FOUND | AUTH_FOUND;
		m = prefixes_with(st->maybe, st->have, c);
		if (m) {
			st->maybe = m;
			st->held[st->have++] = c;
			if (st->have == plen) {
				st->in_report = m & LINK_FOUND ? LINK_FOUND : AUTH_FOUND;
				st->have = 0;
			}
			continue;
		}
		if (st->have) {		/* not ours after all: pass on what was held */
			memcpy(out + o, st->held, st->have);
			o += st->have;
			st->have = 0;
			if (c == '\033') {
				st->maybe = LINK_FOUND | AUTH_FOUND;
				st->held[st->have++] = c;
				continue;
			}
		}
		out[o++] = c;
	}
	return o;
}

int link_scan_auth(struct link_scan *st, char *out, size_t len)
{
	if (!st->nauth)
		return 0;
	snprintf(out, len, "%s", st->auth[0]);
	memmove(st->auth[0], st->auth[1], sizeof(st->auth[0]) * (size_t)--st->nauth);
	return 1;
}

size_t link_scan_flush(struct link_scan *st, char *out)
{
	size_t n = st->in_report ? 0 : st->have;

	memcpy(out, st->held, n);
	st->have = 0;
	st->in_report = 0;
	return n;
}
