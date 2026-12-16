// SPDX-License-Identifier: GPL-2.0-or-later
/* The peer table and its policies (peers.h). */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "ev.h"
#include "peers.h"
#include "util.h"

struct plink {
	int up;
	int index;		/* the adapter, -1: not known */
	int central;		/* LE: the box is central (it connected out); -1: not known */
	int dropping;		/* the daemon asked to disconnect it */
	int used;		/* classic: a session or forward has run on it */
	long long since;
	unsigned timer;		/* the idle policy's */
};

struct psess {
	pid_t pid;
	enum transport t;
	long long started;
	int ending;		/* its link went down: it ends when its process sees that */
};

static struct peer {
	int used;
	char addr[18];
	struct plink link[N_BEARERS];
	struct psess s[PEER_SESSIONS];
	int n;
	int forwards;		/* forwarded connections (forward.c) */
	int fwd_on[N_BEARERS];	/* of those, on each link */
} peers[PEERS_MAX];

static struct peers_env env;

static const char *const bearer_names[] = { "classic", "le" };
static const char *const transport_names[] = { "rfcomm", "channel", "service" };

enum bearer transport_bearer(enum transport t)
{
	return t == T_RFCOMM ? BEARER_CLASSIC : BEARER_LE;
}

const char *transport_name(enum transport t)
{
	return t < N_TRANSPORTS ? transport_names[t] : "?";
}

void peers_init(const struct peers_env *e)
{
	env = *e;
	memset(peers, 0, sizeof(peers));
}

static struct peer *find(const char *addr)
{
	int i;

	for (i = 0; i < PEERS_MAX; i++)
		if (peers[i].used && !strcasecmp(peers[i].addr, addr))
			return &peers[i];
	return NULL;
}

static struct peer *get(const char *addr)
{
	struct peer *p = find(addr);
	int i, b;

	if (p)
		return p;
	for (i = 0; i < PEERS_MAX && peers[i].used; i++)
		;
	if (i == PEERS_MAX) {
		logmsg("peers: no room for %s", addr);
		return NULL;
	}
	p = &peers[i];
	memset(p, 0, sizeof(*p));
	p->used = 1;
	snprintf(p->addr, sizeof(p->addr), "%s", addr);
	for (i = 0; p->addr[i]; i++)
		if (p->addr[i] >= 'a' && p->addr[i] <= 'f')
			p->addr[i] -= 'a' - 'A';
	for (b = 0; b < N_BEARERS; b++)
		p->link[b].index = p->link[b].central = -1;
	return p;
}

static int sessions_on_bearer(const struct peer *p, enum bearer b)
{
	int i, n = 0;

	for (i = 0; i < p->n; i++)
		n += transport_bearer(p->s[i].t) == b;
	return n + p->fwd_on[b];
}

/* Nothing left of it (no link, no session, no timer): forget it. */
static void forget_if_empty(struct peer *p)
{
	int b;

	if (p->n || p->forwards)
		return;
	for (b = 0; b < N_BEARERS; b++)
		if (p->link[b].up || p->link[b].timer)
			return;
	p->used = 0;
}

static void cancel_idle(struct plink *l)
{
	ev_cancel(l->timer);
	l->timer = 0;
}

static void idle_fire(void *ud)
{
	struct peer *p = ud;
	struct plink *l = &p->link[BEARER_CLASSIC];

	l->timer = 0;
	if (!l->up || l->dropping || sessions_on_bearer(p, BEARER_CLASSIC))
		return;
	logmsg("%s: no session or forward on its classic link for %d s: dropping it", p->addr, CLASSIC_IDLE_MS / 1000);
	l->dropping = 1;
	env.disconnect(l->index, p->addr, BEARER_CLASSIC);
}

/*
 * Drop a classic link nobody uses: called when a session over it ends, so a link no session
 * ever used (a pairing, another device's profile under bluetoothd) is left alone. Not soon:
 * a client that runs again reuses the link, and a drop while it opens RFCOMM cuts it off. The
 * link that matters, one macOS keeps up with ATT on it, goes when the device connects over LE
 * (peers_link_up).
 */
static void schedule_idle(struct peer *p)
{
	struct plink *l = &p->link[BEARER_CLASSIC];

	cancel_idle(l);
	l->used = 1;
	if (l->up && !l->dropping && !sessions_on_bearer(p, BEARER_CLASSIC))
		l->timer = ev_after(CLASSIC_IDLE_MS, idle_fire, p);
}

/*
 * A device that connects over LE while its classic link idles after a session: macOS keeps ATT
 * on that link, and would run GATT over it instead of over LE, where there is no LE
 * credit-based channel. So it goes now. A classic link no session has used is left alone: the
 * client's RFCOMM attempt racing this LE one may be opening it.
 */
static void drop_unused_classic(struct peer *p)
{
	struct plink *c = &p->link[BEARER_CLASSIC];

	if (!c->up || !c->used || c->dropping || sessions_on_bearer(p, BEARER_CLASSIC))
		return;
	cancel_idle(c);
	logmsg("%s: connected over LE: dropping its classic link, which no session or forward uses", p->addr);
	c->dropping = 1;
	env.disconnect(c->index, p->addr, BEARER_CLASSIC);
}

void peers_link_up(int index, const char *addr, enum bearer b, int central)
{
	struct peer *p = get(addr);
	struct plink *l;

	if (!p)
		return;
	l = &p->link[b];
	if (!l->up) {
		l->since = now_ms();
	}
	l->up = 1;
	l->dropping = 0;
	if (index >= 0)
		l->index = index;
	l->central = b == BEARER_LE ? central : -1;
	if (b == BEARER_LE)
		drop_unused_classic(p);
}

void peers_link_down(const char *addr, enum bearer b)
{
	struct peer *p = find(addr);
	struct plink *l;
	int i;

	if (!p)
		return;
	l = &p->link[b];
	cancel_idle(l);
	*l = (struct plink){ .index = l->index, .central = -1 };
	for (i = 0; i < p->n; i++)
		if (transport_bearer(p->s[i].t) == b)
			p->s[i].ending = 1;
	forget_if_empty(p);
}

void peers_adapter_gone(int index)
{
	int i, b;

	for (i = 0; i < PEERS_MAX; i++)
		for (b = 0; b < N_BEARERS; b++)
			if (peers[i].used && peers[i].link[b].up && peers[i].link[b].index == index)
				peers_link_down(peers[i].addr, b);
}

int peers_sessions(void)
{
	int i, n = 0;

	for (i = 0; i < PEERS_MAX; i++)
		if (peers[i].used)
			n += peers[i].n;
	return n;
}

int peers_sessions_on(enum transport t)
{
	int i, k, n = 0;

	for (i = 0; i < PEERS_MAX; i++)
		for (k = 0; peers[i].used && k < peers[i].n; k++)
			n += peers[i].s[k].t == t;
	return n;
}

int peers_sessions_of(const char *addr)
{
	struct peer *p = find(addr);

	return p ? p->n : 0;
}

void peers_each_link(enum bearer b, void (*fn)(int index, const char *addr, int central, void *ud), void *ud)
{
	char addr[18];
	int i;

	for (i = 0; i < PEERS_MAX; i++)
		if (peers[i].used && peers[i].link[b].up) {
			snprintf(addr, sizeof(addr), "%s", peers[i].addr);	/* fn may change the table */
			fn(peers[i].link[b].index, addr, peers[i].link[b].central, ud);
		}
}

int peers_may_start(const char *addr, enum transport t, char *why, size_t len)
{
	struct peer *p = find(addr);
	int n = peers_sessions();

	if (n >= opt.max_sessions)
		return snprintf(why, len, "%d sessions open", n), -1;
	/* the service has one session, and none next to the channel's (docs/BLE.md) */
	if (t == T_SERVICE && peers_sessions_on(T_SERVICE))
		return snprintf(why, len, "the service has its session already"), -1;
	if (t == T_SERVICE && peers_sessions_on(T_CHANNEL))
		return snprintf(why, len, "%d session%s open on the L2CAP channel", peers_sessions_on(T_CHANNEL),
				peers_sessions_on(T_CHANNEL) > 1 ? "s" : ""), -1;
	if (t == T_CHANNEL && peers_sessions_on(T_SERVICE))
		return snprintf(why, len, "the service has its session"), -1;
	if (p && p->link[transport_bearer(t)].dropping)
		return snprintf(why, len, "its %s link is being dropped", bearer_names[transport_bearer(t)]), -1;
	/* one device never has every session: the last one is another device's to take */
	if (p && (p->n >= PEER_SESSIONS || (opt.max_sessions > 1 && p->n >= opt.max_sessions - 1)))
		return snprintf(why, len, "%d sessions open from it", p->n), -1;
	return 0;
}

void peers_session_started(const char *addr, enum transport t, pid_t pid)
{
	struct peer *p = get(addr);
	struct plink *l;

	if (!p || p->n >= PEER_SESSIONS)
		return;
	l = &p->link[transport_bearer(t)];
	if (!l->up) {	/* the kernel's event comes later, or there is no event source */
		l->up = 1;
		l->since = now_ms();
	}
	cancel_idle(l);
	p->s[p->n++] = (struct psess){ .pid = pid, .t = t, .started = now_ms() };
}

int peers_session_ended(pid_t pid)
{
	int i, k;

	for (i = 0; i < PEERS_MAX; i++)
		for (k = 0; peers[i].used && k < peers[i].n; k++)
			if (peers[i].s[k].pid == pid) {
				struct peer *p = &peers[i];

				p->s[k] = p->s[--p->n];
				schedule_idle(p);
				forget_if_empty(p);
				return 1;
			}
	return 0;
}

int peers_forward_open(const char *addr, int le, char *why, size_t len)
{
	struct peer *p = get(addr);
	enum bearer b = le ? BEARER_LE : BEARER_CLASSIC;
	struct plink *l;

	if (!p)
		return snprintf(why, len, "no room in the peer table"), -1;
	l = &p->link[b];
	if (l->dropping)
		return snprintf(why, len, "its %s link is being dropped", bearer_names[b]), -1;
	if (p->forwards >= PEER_FORWARDS)
		return snprintf(why, len, "%d forwards open from it", p->forwards), -1;
	if (!l->up) {
		l->up = 1;
		l->since = now_ms();
	}
	cancel_idle(l);
	p->forwards++;
	p->fwd_on[b]++;
	return 0;
}

void peers_forward_closed(const char *addr, int le)
{
	struct peer *p = find(addr);
	enum bearer b = le ? BEARER_LE : BEARER_CLASSIC;

	if (!p || !p->fwd_on[b])
		return;
	p->forwards--;
	p->fwd_on[b]--;
	schedule_idle(p);
	forget_if_empty(p);
}

int peers_drop(const char *addr)
{
	struct peer *p = find(addr);
	int i, b, n;

	if (!p)
		return 0;
	n = p->n;
	for (i = 0; i < p->n; i++)
		env.kill(p->s[i].pid, SIGTERM);	/* it hangs up its command, then the link */
	for (b = 0; b < N_BEARERS; b++)
		if (p->link[b].up && !p->link[b].dropping) {
			cancel_idle(&p->link[b]);
			p->link[b].dropping = 1;
			env.disconnect(p->link[b].index, p->addr, b);
		}
	logmsg("%s: dropped, as asked: %d session%s ended, links disconnected", p->addr, n, n == 1 ? "" : "s");
	return n;
}

void peers_kill_all(int sig)
{
	int i, k;

	for (i = 0; i < PEERS_MAX; i++)
		for (k = 0; peers[i].used && k < peers[i].n; k++)
			env.kill(peers[i].s[k].pid, sig);
}

static const char *link_state(const struct plink *l, long long now, char *buf, size_t len)
{
	if (!l->up)
		return "down";
	snprintf(buf, len, "up,%llds%s%s%s", (now - l->since) / 1000,
		 l->central == 1 ? ",central" : l->central == 0 ? ",peripheral" : "",
		 l->dropping ? ",dropping" : "", l->timer ? ",idle" : "");
	return buf;
}

void peers_status(say_fn say, void *ud)
{
	long long now = now_ms();
	char a[64], b[64], fw[24];
	int i, k;

	say(ud, "sessions open=%d max=%d", peers_sessions(), opt.max_sessions);
	for (i = 0; i < PEERS_MAX; i++) {
		const struct peer *p = &peers[i];

		if (!p->used)
			continue;
		say(ud, "device %s classic=%s le=%s sessions=%d%s", p->addr,
		    link_state(&p->link[BEARER_CLASSIC], now, a, sizeof(a)),
		    link_state(&p->link[BEARER_LE], now, b, sizeof(b)), p->n,
		    p->forwards ? (snprintf(fw, sizeof(fw), " forwards=%d", p->forwards), fw) : "");
		for (k = 0; k < p->n; k++)
			say(ud, "session pid=%d peer=%s transport=%s age=%llds%s", (int)p->s[k].pid, p->addr,
			    transport_name(p->s[k].t), (now - p->s[k].started) / 1000, p->s[k].ending ? " ending" : "");
	}
}

const char *peers_check(void)
{
	static char why[160];
	int i, k, b;

	for (i = 0; i < PEERS_MAX; i++) {
		const struct peer *p = &peers[i];
		int empty = !p->n && !p->forwards;

		if (!p->used)
			continue;
		for (k = 0; k < p->n; k++) {
			b = transport_bearer(p->s[k].t);
			if (!p->s[k].ending && !p->link[b].up)
				return snprintf(why, sizeof(why), "%s: a session (pid %d) on a %s link that is down",
						p->addr, (int)p->s[k].pid, bearer_names[b]), why;
		}
		for (b = 0; b < N_BEARERS; b++) {
			const struct plink *l = &p->link[b];

			if (l->dropping && !l->up)
				return snprintf(why, sizeof(why), "%s: dropping a %s link that is down", p->addr,
						bearer_names[b]), why;
			if (l->timer && (l->dropping || sessions_on_bearer(p, b)))
				return snprintf(why, sizeof(why), "%s: idle timer on a %s link that isn't idle", p->addr,
						bearer_names[b]), why;
			if (l->up || l->timer)
				empty = 0;
		}
		if (empty)
			return snprintf(why, sizeof(why), "%s: nothing left, but not forgotten", p->addr), why;
	}
	if (peers_sessions() > MAX_SESSIONS_LIMIT)
		return "more sessions than any limit";
	return NULL;
}
