// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A console that is on the air only when asked for (ondemand.h). It is a gate, and the transports ask it
 * (on_air()): the advertisement is there only while it is open (share.c, own.c), and a new session
 * (serve.c) or control channel for forwards (forward.c) is refused while it is closed. Over LE only: the
 * classic transports are off with --on-demand, since a classic adapter answers whoever knows its address.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ev.h"
#include "ondemand.h"
#include "own.h"
#include "share.h"
#include "util.h"

static long long open_until;	/* now_ms(); 0: closed */
static unsigned timer;

int on_air(void)
{
	return !opt.on_demand || open_until != 0;
}

static void advertise(void)
{
	if (backend == BACKEND_OWN)
		own_advertise();
	else if (backend == BACKEND_SHARE)
		share_advertise();
}

static void time_up(void *ud)
{
	(void)ud;
	timer = 0;
	ondemand_close("its time is up");
}

static void open_for(unsigned secs)
{
	ev_cancel(timer);
	open_until = now_ms() + secs * 1000LL;
	timer = ev_after(secs * 1000LL, time_up, NULL);
}

int ondemand_open(unsigned secs)
{
	int was = open_until != 0;

	if (!opt.on_demand)
		return -1;
	open_for(secs);
	logmsg("on demand: the console is on the air for %u s", secs);
	if (!was) {
		pairing_led_on();
		advertise();
	}
	return 0;
}

int ondemand_close(const char *why)
{
	if (!open_until)
		return 0;
	ev_cancel(timer);
	timer = 0;
	open_until = 0;
	logmsg("on demand: the console is off the air (%s)", why);
	pairing_closed();
	advertise();
	return 1;
}

void ondemand_start(void)
{
	struct timespec up;

	if (!opt.on_demand)
		return;
	/* the machine's start, and not the daemon's: a restart of that alone opens nothing */
	if (opt.on_demand_boot && clock_gettime(CLOCK_BOOTTIME, &up) == 0 && up.tv_sec < (long long)opt.on_demand_window) {
		unsigned left = opt.on_demand_window - (unsigned)up.tv_sec;

		open_for(left);
		pairing_led_on();
		logmsg("on demand: the console is on the air for %u s, as the machine has just started", left);
		return;
	}
	logmsg("on demand: the console isn't on the air until it is asked for (%sbtconsole on-demand --now)",
	       opt.button ? "the button, or " : "");
}

void ondemand_end(void)
{
	ev_cancel(timer);
	timer = 0;
	open_until = 0;
}

void ondemand_reload(const struct options *old, say_fn say, void *ud)
{
	if (opt.on_demand != old->on_demand) {
		if (!opt.on_demand)
			ondemand_close("on-demand was turned off");
		say(ud, "on-demand: %s", opt.on_demand ? "on: not on the air until it is asked for" : "off: always on the air");
		advertise();
	}
	if (opt.on_demand_window != old->on_demand_window)
		say(ud, "on-demand-window: %u s, from the next time it opens", opt.on_demand_window);
	if (opt.on_demand_boot != old->on_demand_boot)
		say(ud, "on-demand-boot: %s, from the machine's next start", opt.on_demand_boot ? "on" : "off");
}

void ondemand_status(say_fn say, void *ud)
{
	if (opt.on_demand && open_until)
		say(ud, "on-demand open left=%llds", (open_until - now_ms() + 999) / 1000);
	else if (opt.on_demand)
		say(ud, "on-demand closed");
}

/* ---- the command ---- */

static void usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole on-demand --now [--window SECONDS]\n"
		"       btconsole on-demand --stop\n"
		"\n"
		"For a box whose btconsole serve runs with on-demand, and isn't on the air until it is\n"
		"asked for. A button does it too (button, in btconsole serve's configuration).\n"
		"\n"
		"      --now               put the console on the air now; again: for that long from now\n"
		"  -w, --window SECONDS    for how long (default: the daemon's on-demand-window, 600 s)\n"
		"      --stop              take it off the air; who is connected stays connected\n"
		"      --control PATH      the daemon's control socket\n");
}

int ondemand_main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "now", no_argument, NULL, 'N' },
		{ "window", required_argument, NULL, 'w' },
		{ "stop", no_argument, NULL, 'S' },
		{ "control", required_argument, NULL, 'X' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	const char *control = NULL;
	char line[64] = "on-demand\n", answer[256] = "";
	int now = 0, stop = 0, c, fd;
	unsigned long window = 0;

	while ((c = getopt_long(argc, argv, "w:h", opts, NULL)) != -1) {
		switch (c) {
		case 'N': now = 1; break;
		case 'w':
			window = strtoul(optarg, NULL, 10);
			if (window < 10 || window > 86400) {
				fprintf(stderr, "on-demand: --window %s: 10 to 86400 seconds\n", optarg);
				return 2;
			}
			break;
		case 'S': stop = 1; break;
		case 'X': control = optarg; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (now == stop || optind < argc || (stop && window)) {
		usage(stderr);
		return 2;
	}
	if (stop)
		snprintf(line, sizeof(line), "on-demand stop\n");
	else if (window)
		snprintf(line, sizeof(line), "on-demand %lu\n", window);
	fd = control_request(control, line, answer, sizeof(answer));
	if (fd < 0) {
		fprintf(stderr, "btconsole on-demand: %s\n", errno == ENOENT ? "btconsole serve isn't running" : answer);
		return 1;
	}
	if (control_read_line(fd, answer, sizeof(answer)) <= 0)
		snprintf(answer, sizeof(answer), "error no answer from btconsole serve");
	close(fd);
	if (!strncmp(answer, "error ", 6)) {
		fprintf(stderr, "btconsole on-demand: %s\n", !strncmp(answer + 6, "on-demand: ", 11) ? answer + 17 : answer + 6);
		return 1;
	}
	fprintf(stderr, "on-demand: %s\n", answer);
	return 0;
}
