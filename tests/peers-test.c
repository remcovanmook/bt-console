// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The peer table (src/peers.c) against a fake event loop with its own clock and a fake backend
 * that records what the table asks of it. After every event the invariants must hold
 * (peers_check), and each scenario checks what was asked: links dropped, sessions signalled.
 *
 *   cc -Isrc -o tests/peers-test tests/peers-test.c src/peers.c && tests/peers-test
 */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "daemon.h"
#include "ev.h"
#include "peers.h"
#include "util.h"

struct options opt;
const char *prog = "peers-test";
static int verbose;

/* ---- a fake loop: timers on a clock of our own ---- */

static long clock_ms = 1000000;
static struct { unsigned id; long at; ev_timer_cb cb; void *ud; } timers[32];
static unsigned next_id = 1;

long long now_ms(void) { return clock_ms; }

void logmsg(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;
	va_start(ap, fmt);
	fputs("    log: ", stdout);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

unsigned ev_after(long long ms, ev_timer_cb cb, void *ud)
{
	int i;

	for (i = 0; i < 32 && timers[i].id; i++)
		;
	if (i == 32)
		abort();
	timers[i].id = next_id++;
	timers[i].at = clock_ms + ms;
	timers[i].cb = cb;
	timers[i].ud = ud;
	return timers[i].id;
}

void ev_cancel(unsigned id)
{
	int i;

	for (i = 0; id && i < 32; i++)
		if (timers[i].id == id)
			timers[i].id = 0;
}

static int pending_timers(void)
{
	int i, n = 0;

	for (i = 0; i < 32; i++)
		n += timers[i].id != 0;
	return n;
}

/* ---- a fake backend ---- */

static char log_[4096];

static void note(const char *fmt, ...)
{
	va_list ap;
	size_t n = strlen(log_);

	va_start(ap, fmt);
	vsnprintf(log_ + n, sizeof(log_) - n, fmt, ap);
	va_end(ap);
}

static void fake_disconnect(int index, const char *addr, enum bearer b)
{
	note("disconnect %d %s %s;", index, addr, b == BEARER_CLASSIC ? "classic" : "le");
}

static int fake_kill(pid_t pid, int sig)
{
	note("kill %d %d;", (int)pid, sig);
	return 0;
}

/* ---- the harness ---- */

static int failures, checks;
static const char *scenario;

static void check(int ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL  %s: %s\n        asked: %s\n", scenario, what, log_);
	}
}

static void invariants(const char *after)
{
	const char *broken = peers_check();

	checks++;
	if (broken) {
		failures++;
		printf("FAIL  %s: after %s: %s\n", scenario, after, broken);
	}
}

/* Let ms go by, running the timers that come due, in order. */
static void pass(long ms)
{
	long end = clock_ms + ms;

	for (;;) {
		int i, first = -1;

		for (i = 0; i < 32; i++)
			if (timers[i].id && timers[i].at <= end && (first < 0 || timers[i].at < timers[first].at))
				first = i;
		if (first < 0)
			break;
		clock_ms = timers[first].at;
		timers[first].id = 0;
		timers[first].cb(timers[first].ud);
		invariants("a timer");
	}
	clock_ms = end;
}

static void begin(const char *name)
{
	static const struct peers_env env = { fake_disconnect, fake_kill };

	scenario = name;
	memset(timers, 0, sizeof(timers));
	memset(&opt, 0, sizeof(opt));
	opt.max_sessions = 8;
	log_[0] = 0;
	peers_init(&env);
	if (verbose)
		printf("-- %s\n", name);
}

static void end(void)
{
	invariants("the end");
}

#define A	"AA:BB:CC:DD:EE:01"
#define B	"AA:BB:CC:DD:EE:02"
#define EV(x)	do { x; invariants(#x); } while (0)

int main(int argc, char **argv)
{
	char why[128];

	verbose = argc > 1 && !strcmp(argv[1], "-v");

	begin("a classic session ends: its link is dropped after the idle period");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS - 1);
	check(!strstr(log_, "disconnect"), "not dropped before the idle period");
	pass(1);
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") != NULL, "dropped after it");
	check(peers_may_start(A, T_RFCOMM, why, sizeof(why)) < 0, "no new session on a link being dropped");
	EV(peers_link_down(A, BEARER_CLASSIC));
	check(peers_may_start(A, T_RFCOMM, why, sizeof(why)) == 0, "a session may start once it is gone");
	check(pending_timers() == 0, "no timer left");
	end();

	begin("a reconnect within the idle period keeps the link");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_ended(100));
	pass(1000);
	EV(peers_session_started(A, T_RFCOMM, 101));
	pass(10 * CLASSIC_IDLE_MS);
	check(!strstr(log_, "disconnect"), "not dropped while a session runs");
	EV(peers_session_ended(101));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect") != NULL, "dropped after the second session");
	end();

	begin("an LE connection drops the classic link a session used and left idle");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_ended(100));
	pass(5000);
	check(!strstr(log_, "disconnect"), "not dropped 5 s after the session");
	EV(peers_link_up(1, A, BEARER_LE, 0));
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") && !strstr(log_, " le;"), "dropped when LE came up");
	EV(peers_link_down(A, BEARER_CLASSIC));
	check(pending_timers() == 0, "no timer left");
	end();

	begin("an LE connection leaves a classic link alone that is new, or in use");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));	/* the race's RFCOMM attempt */
	EV(peers_link_up(1, A, BEARER_LE, 0));
	check(!strstr(log_, "disconnect"), "a new link kept");
	EV(peers_link_down(A, BEARER_LE));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_link_up(1, A, BEARER_LE, 0));
	check(!strstr(log_, "disconnect"), "a link with a session kept");
	EV(peers_session_ended(100));
	check(peers_forward_open(A, 0, why, sizeof(why)) == 0, "a forward opens");
	EV(peers_link_down(A, BEARER_LE));
	EV(peers_link_up(1, A, BEARER_LE, 0));
	check(!strstr(log_, "disconnect"), "a link with a forward kept");
	EV(peers_forward_closed(A, 0));
	end();

	begin("a link no session used is left alone (pairing, someone else's profile)");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	pass(60000);
	check(!strstr(log_, "disconnect"), "not dropped");
	EV(peers_link_down(A, BEARER_CLASSIC));
	check(peers_check() == NULL && pending_timers() == 0, "forgotten");
	end();

	begin("an LE session ending drops nothing");
	EV(peers_link_up(1, A, BEARER_LE, 0));
	EV(peers_session_started(A, T_CHANNEL, 100));
	EV(peers_session_ended(100));
	pass(60000);
	check(!strstr(log_, "disconnect"), "LE link not dropped");
	end();

	begin("the classic link of a device that also has an LE session");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_link_up(1, A, BEARER_LE, 0));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_started(A, T_CHANNEL, 101));
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") && !strstr(log_, " le;"),
	      "classic dropped, LE kept");
	end();

	begin("forwards over LE: a classic link being dropped doesn't stop them, nor they it");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_link_up(1, A, BEARER_LE, 0));
	EV(peers_session_started(A, T_RFCOMM, 100));
	check(peers_forward_open(A, 1, why, sizeof(why)) == 0, "a forward over LE opens");
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") && !strstr(log_, " le;"),
	      "classic dropped, LE kept");
	check(peers_forward_open(A, 1, why, sizeof(why)) == 0, "another over LE, the classic link going");
	check(peers_forward_open(A, 0, why, sizeof(why)) < 0, "none over classic");
	EV(peers_forward_closed(A, 1));
	EV(peers_forward_closed(A, 1));
	EV(peers_link_down(A, BEARER_CLASSIC));
	EV(peers_link_down(A, BEARER_LE));
	check(peers_check() == NULL && pending_timers() == 0, "forgotten");
	end();

	begin("a session with no link event yet (bluetoothd's box, or the event comes late)");
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_link_up(2, A, BEARER_CLASSIC, -1));	/* late, and it says which adapter */
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect 2 ") != NULL, "dropped on the adapter the event named");
	end();

	begin("forwards keep a classic link, as sessions do; the last one closing starts the idle period");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	check(peers_forward_open(A, 0, why, sizeof(why)) == 0, "a forward opens");
	EV((void)0);
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_ended(100));
	pass(10 * CLASSIC_IDLE_MS);
	check(!strstr(log_, "disconnect"), "not dropped while a forward is open");
	check(peers_forward_open(A, 0, why, sizeof(why)) == 0, "a second forward");
	EV(peers_forward_closed(A, 0));
	pass(10 * CLASSIC_IDLE_MS);
	check(!strstr(log_, "disconnect"), "not dropped while one is left");
	EV(peers_forward_closed(A, 0));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") != NULL, "dropped after the last one");
	check(peers_forward_open(A, 0, why, sizeof(why)) < 0, "no new forward on a link being dropped");
	EV(peers_link_down(A, BEARER_CLASSIC));
	check(pending_timers() == 0, "no timer left");
	end();

	begin("a forward with no link event yet; the device is forgotten once it closes and the link is gone");
	check(peers_forward_open(B, 0, why, sizeof(why)) == 0, "a forward opens");
	EV((void)0);
	EV(peers_link_down(B, BEARER_CLASSIC));
	EV(peers_forward_closed(B, 0));
	check(pending_timers() == 0 && peers_sessions_of(B) == 0, "forgotten");
	end();

	begin("at most PEER_FORWARDS forwards from one device");
	{
		int k, ok = 1;

		for (k = 0; k < PEER_FORWARDS; k++)
			ok &= peers_forward_open(A, 0, why, sizeof(why)) == 0;
		check(ok, "PEER_FORWARDS open");
		check(peers_forward_open(A, 0, why, sizeof(why)) < 0, "one more is refused");
		for (k = 0; k < PEER_FORWARDS; k++)
			peers_forward_closed(A, 0);
		EV((void)0);
	}
	end();

	begin("the link goes down under a session");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_link_down(A, BEARER_CLASSIC));	/* the session is ending */
	EV(peers_session_ended(100));
	pass(60000);
	check(!strstr(log_, "disconnect"), "nothing to drop");
	check(pending_timers() == 0, "no timer left");
	end();

	begin("--max-sessions counts every transport");
	opt.max_sessions = 3;
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_started(A, T_CHANNEL, 101));
	EV(peers_session_started(B, T_CHANNEL, 102));
	check(peers_sessions() == 3, "three sessions");
	check(peers_may_start(B, T_RFCOMM, why, sizeof(why)) < 0, "a fourth refused");
	EV(peers_session_ended(101));
	check(peers_may_start(B, T_RFCOMM, why, sizeof(why)) == 0, "allowed again");
	end();

	begin("the service: one session, and none next to the channel's");
	EV(peers_session_started(A, T_CHANNEL, 100));
	check(peers_may_start(B, T_SERVICE, why, sizeof(why)) < 0, "no service session next to the channel");
	EV(peers_session_ended(100));
	check(peers_may_start(B, T_SERVICE, why, sizeof(why)) == 0, "the service once the channel is free");
	EV(peers_session_started(B, T_SERVICE, 101));
	check(peers_may_start(A, T_SERVICE, why, sizeof(why)) < 0, "a second service session refused");
	check(peers_may_start(A, T_CHANNEL, why, sizeof(why)) < 0, "the channel refused while the service has one");
	check(peers_may_start(A, T_RFCOMM, why, sizeof(why)) == 0, "RFCOMM is no concern of the service's");
	end();

	begin("drop: every session signalled, every link disconnected, once");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_link_up(1, A, BEARER_LE, 0));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_started(A, T_CHANNEL, 101));
	check(peers_drop(A) == 2, "two sessions");
	check(strstr(log_, "kill 100 15;") && strstr(log_, "kill 101 15;"), "both signalled");
	check(strstr(log_, "classic;") && strstr(log_, " le;"), "both links");
	log_[0] = 0;
	EV(peers_session_ended(100));
	EV(peers_session_ended(101));
	pass(CLASSIC_IDLE_MS * 2);
	check(!strstr(log_, "disconnect"), "not asked twice");
	EV(peers_link_down(A, BEARER_CLASSIC));
	EV(peers_link_down(A, BEARER_LE));
	check(peers_drop(A) == 0, "nothing left to drop");
	end();

	begin("an adapter goes away: its links with it");
	EV(peers_link_up(1, A, BEARER_CLASSIC, -1));
	EV(peers_link_up(2, B, BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_adapter_gone(1));
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS);
	check(!strstr(log_, "disconnect"), "nothing dropped on a gone adapter");
	end();

	begin("addresses in either case are one device");
	EV(peers_link_up(1, "aa:bb:cc:dd:ee:01", BEARER_CLASSIC, -1));
	EV(peers_session_started(A, T_RFCOMM, 100));
	EV(peers_session_ended(100));
	pass(CLASSIC_IDLE_MS);
	check(strstr(log_, "disconnect 1 AA:BB:CC:DD:EE:01 classic;") != NULL, "one device");
	end();

	begin("an unknown process ending changes nothing");
	check(peers_session_ended(4242) == 0, "not ours");
	end();

	printf("%s peers (%d checks%s)\n", failures ? "FAIL " : "ok   ", checks, failures ? ", some failed" : "");
	return failures != 0;
}
