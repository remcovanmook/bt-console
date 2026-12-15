// SPDX-License-Identifier: GPL-2.0-or-later
/* The daemon's event loop (ev.h). */
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include "ev.h"
#include "util.h"

#define MAX_SOURCES	384
#define MAX_TIMERS	256

static struct source {
	int fd;			/* -1: free */
	short events;
	ev_fd_cb cb;
	ev_prepare_cb prepare;
	void *ud;
	unsigned gen;		/* a slot reused during a dispatch isn't called with the old revents */
} sources[MAX_SOURCES];
static int n_sources;
static unsigned gen;

static struct timer {
	unsigned id;		/* 0: free */
	long long at;
	ev_timer_cb cb;
	void *ud;
} timers[MAX_TIMERS];
static unsigned next_id = 1;
static int stopping;

static struct source *find(int fd)
{
	int i;

	for (i = 0; i < n_sources; i++)
		if (sources[i].fd == fd)
			return &sources[i];
	return NULL;
}

static int add(int fd, short events, ev_prepare_cb prepare, ev_fd_cb cb, void *ud)
{
	struct source *s = find(fd);
	int i;

	if (fd < 0)
		return -1;
	if (!s) {
		for (i = 0; i < n_sources && sources[i].fd >= 0; i++)
			;
		if (i == MAX_SOURCES) {
			logmsg("event loop: no room for another descriptor");
			return -1;
		}
		if (i == n_sources)
			n_sources++;
		s = &sources[i];
	}
	*s = (struct source){ .fd = fd, .events = events, .cb = cb, .prepare = prepare, .ud = ud, .gen = ++gen };
	return 0;
}

int ev_add(int fd, short events, ev_fd_cb cb, void *ud)
{
	return add(fd, events, NULL, cb, ud);
}

int ev_add_prepared(int fd, ev_prepare_cb prepare, ev_fd_cb cb, void *ud)
{
	return add(fd, 0, prepare, cb, ud);
}

void ev_set_events(int fd, short events)
{
	struct source *s = find(fd);

	if (s)
		s->events = events;
}

void ev_del(int fd)
{
	struct source *s = fd >= 0 ? find(fd) : NULL;

	if (!s)
		return;
	s->fd = -1;
	while (n_sources && sources[n_sources - 1].fd < 0)
		n_sources--;
}

unsigned ev_after(long long ms, ev_timer_cb cb, void *ud)
{
	int i;

	for (i = 0; i < MAX_TIMERS && timers[i].id; i++)
		;
	if (i == MAX_TIMERS) {
		logmsg("event loop: no room for another timer");
		return 0;
	}
	if (!next_id)
		next_id = 1;
	timers[i] = (struct timer){ .id = next_id++, .at = now_ms() + (ms > 0 ? ms : 0), .cb = cb, .ud = ud };
	return timers[i].id;
}

void ev_cancel(unsigned id)
{
	int i;

	for (i = 0; id && i < MAX_TIMERS; i++)
		if (timers[i].id == id)
			timers[i].id = 0;
}

void ev_close_all(void)
{
	int i;

	for (i = 0; i < n_sources; i++)
		if (sources[i].fd >= 0)
			close(sources[i].fd);
	n_sources = 0;
	memset(timers, 0, sizeof(timers));
}

void ev_stop(void)
{
	stopping = 1;
}

/* Run the timers that are due; the ms until the next, or -1. */
static int run_timers(void)
{
	long long now = now_ms(), next = -1;
	int i;

	for (i = 0; i < MAX_TIMERS; i++)
		if (timers[i].id && timers[i].at <= now) {
			struct timer t = timers[i];

			timers[i].id = 0;
			t.cb(t.ud);
			now = now_ms();
		}
	for (i = 0; i < MAX_TIMERS; i++)
		if (timers[i].id && (next < 0 || timers[i].at - now < next))
			next = timers[i].at > now ? timers[i].at - now : 0;
	return next > 0x7fffffff ? 0x7fffffff : (int)next;
}

static unsigned filled_gen[MAX_SOURCES];	/* each slot's gen when ev_fill filled it */

int ev_fill(struct pollfd *p, int max, int *timeout)
{
	int i, n, t = run_timers();

	if (t >= 0 && (*timeout < 0 || t < *timeout))
		*timeout = t;
	n = n_sources < max ? n_sources : max;
	for (i = 0; i < n; i++) {
		struct source *s = &sources[i];

		p[i] = (struct pollfd){ .fd = s->fd, .events = s->events };
		filled_gen[i] = s->gen;
		if (s->fd >= 0 && s->prepare) {
			t = -1;
			p[i].events = s->events = s->prepare(s->fd, s->ud, &t);
			if (t >= 0 && (*timeout < 0 || t < *timeout))
				*timeout = t;
		}
	}
	return n;
}

void ev_dispatch(const struct pollfd *p, int n)
{
	int i;

	for (i = 0; i < n && !stopping; i++) {
		struct source *s = &sources[i];

		/* a prepared source (sd-bus) is called every round: it has timeouts of its own */
		if (s->fd >= 0 && s->gen == filled_gen[i] && (p[i].revents || s->prepare))
			s->cb(s->fd, p[i].revents, s->ud);
	}
}

int ev_run(void)
{
	stopping = 0;
	while (!stopping) {
		struct pollfd p[MAX_SOURCES];
		int n, timeout = -1;

		n = ev_fill(p, MAX_SOURCES, &timeout);
		if (stopping)
			break;
		if (poll(p, n, timeout) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			return -1;
		}
		ev_dispatch(p, n);
	}
	return 0;
}
