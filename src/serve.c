// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole serve: the daemon (docs/DESIGN.md, "Plan: one daemon"). Its options, from the
 * configuration file and the command line; the sessions, on every transport together; signals;
 * and reloading.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "daemon.h"
#include "ev.h"
#include "kmsg.h"
#include "session.h"
#include "util.h"

struct options opt;

/* ---- options ---- */

static const struct option long_opts[] = {
	{ "adapter", required_argument, NULL, 'i' },
	{ "channel", required_argument, NULL, 'c' },
	{ "max-sessions", required_argument, NULL, 'n' },
	{ "insecure", no_argument, NULL, 'I' },
	{ "storage", required_argument, NULL, 's' },
	{ "no-rfcomm", no_argument, NULL, 'R' },
	{ "no-connectable", no_argument, NULL, 'C' },
	{ "no-sdp", no_argument, NULL, 'S' },
	{ "no-winsize", no_argument, NULL, 'W' },
	{ "idle-timeout", required_argument, NULL, 'T' },
	{ "first-input-timeout", required_argument, NULL, 'F' },
	{ "kmsg", optional_argument, NULL, 'K' },
	{ "config", required_argument, NULL, 'f' },
	{ "control", required_argument, NULL, 'X' },
	{ "control-group", required_argument, NULL, 'G' },
	{ "help", no_argument, NULL, 'h' },
	{ NULL, 0, NULL, 0 }
};

static void serve_usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole serve [options] [-- command ...]\n"
		"\n"
		"The console server: one console, the same on every transport. Options come from\n"
		"%s (one a line, its long name without the dashes:\n"
		"\"kmsg warn\", \"idle-timeout 15m\"; \"command ...\" for the session command), then\n"
		"from the command line, which wins. SIGHUP or \"btconsole reload\" reads them again.\n"
		"\n"
		"The console, on every transport:\n"
		"  -i, --adapter ADAPTER only this adapter (default: every adapter, including ones\n"
		"                        plugged in later). hciN: keep it connectable; an address:\n"
		"                        that adapter only, whichever hciN it gets\n"
		"  -n, --max-sessions N  sessions open at once, on every transport together\n"
		"                        (default %d)\n"
		"      --insecure        accept any device, paired or not, and unencrypted links\n"
		"      --storage DIR     bluetoothd's state directory, to check bonds (default\n"
		"                        /var/lib/bluetooth)\n"
		"      --idle-timeout T  log a session out after T with no input from the client\n"
		"                        (seconds, or e.g. 15m, 1h; 0 = never, the default). It\n"
		"                        warns a minute before\n"
		"      --first-input-timeout T\n"
		"                        drop a connection that sends no key within T of\n"
		"                        connecting, without a warning (default 30s; 0 = never)\n"
		"      --no-winsize      don't ask the client's terminal for its size (for clients\n"
		"                        that aren't terminals)\n"
		"      --kmsg[=LEVEL]    put the kernel log (/dev/kmsg) on every console connection,\n"
		"                        at the login prompt and in sessions, as a serial console\n"
		"                        with console=ttyS0 would: LEVEL and more urgent (emerg,\n"
		"                        alert, crit, err, warn, notice, info, debug or 0-7;\n"
		"                        default info). Only new messages, unless the client asks\n"
		"                        for the buffered log (btconsole --dmesg). Any paired\n"
		"                        device sees it without logging in\n"
		"\n"
		"RFCOMM:\n"
		"      --no-rfcomm       don't offer the console over RFCOMM\n"
		"  -c, --channel N       RFCOMM channel (default %d)\n"
		"      --no-connectable  don't manage the adapter's connectable setting\n"
		"      --no-sdp          don't publish a Serial Port SDP record\n"
		"\n"
		"The daemon:\n"
		"      --config FILE     the configuration file (default %s)\n"
		"      --control PATH    the control socket (default /run/btconsole/control, or\n"
		"                        /var/run/btconsole/control where there is no /run)\n"
		"      --control-group G let group G ask for the status too (root does the rest)\n"
		"\n"
		"  command               run for each session on a pty (its stdin, stdout and\n"
		"                        controlling tty); {pty} becomes the pty name, e.g. pts/3\n"
		"                        (default: agetty --noissue {pty} 115200 xterm-256color;\n"
		"                        without agetty: /usr/libexec/login.sh (OpenWrt), busybox\n"
		"                        getty, or /bin/login)\n",
		DEFAULT_CONFIG, DEFAULT_MAX_SESSIONS, DEFAULT_CHANNEL, DEFAULT_CONFIG);
}

/* The command line serve was started with, for each reload. */
static int cmd_argc;
static char **cmd_argv;

/* Options the file sets and the command line sets again, which wins: the last parse's, by name. */
static const char *overridden[32];
static int n_overridden;

static const char *option_name(int code)
{
	const struct option *o;

	for (o = long_opts; o->name; o++)
		if (o->val == code)
			return o->name;
	return "?";
}

static void defaults(struct options *o)
{
	memset(o, 0, sizeof(*o));
	o->storage = "/var/lib/bluetooth";
	o->max_sessions = DEFAULT_MAX_SESSIONS;
	o->winsize = 1;
	o->kmsg_level = -1;
	o->first_input_ms = 30000;
	o->rfcomm = 1;
	o->channel = DEFAULT_CHANNEL;
	o->sdp = 1;
	o->connectable = 1;
}

/* A line's words, as an argv (for "command" in the file). */
static char **split_words(const char *s)
{
	char **v = calloc(64, sizeof(*v)), *copy = strdup(s), *save = NULL, *w;
	int n = 0;

	if (!v || !copy)
		return NULL;
	for (w = strtok_r(copy, " \t", &save); w && n < 63; w = strtok_r(NULL, " \t", &save))
		v[n++] = w;
	return n ? v : NULL;
}

static int is_option(const char *name)
{
	const struct option *o;

	for (o = long_opts; o->name; o++)
		if (!strcmp(o->name, name) && strcmp(name, "config") && strcmp(name, "help"))
			return 1;
	return 0;
}

/*
 * The configuration file as arguments ("--key=value"), appended to args; the session command
 * from a "command" line into *command. 0, or -1 with err set. A missing file is no error.
 */
static int read_config(const char *path, char **args, int *n, int max, char ***command, char *err, size_t errlen)
{
	FILE *f = fopen(path, "re");
	char line[512];
	int lineno = 0;

	if (!f)
		return errno == ENOENT ? 0 : (snprintf(err, errlen, "%s: %s", path, strerror(errno)), -1);
	while (fgets(line, sizeof(line), f)) {
		char *k = line, *v, *end;

		lineno++;
		while (isspace((unsigned char)*k))
			k++;
		if (!*k || *k == '#')
			continue;
		end = k + strlen(k);
		while (end > k && isspace((unsigned char)end[-1]))
			*--end = 0;
		for (v = k; *v && !isspace((unsigned char)*v) && *v != '='; v++)
			;
		if (*v)
			*v++ = 0;
		while (isspace((unsigned char)*v) || *v == '=')
			v++;
		if (!strcmp(k, "command")) {
			if (!(*command = split_words(v))) {
				snprintf(err, errlen, "%s:%d: command: no command given", path, lineno);
				fclose(f);
				return -1;
			}
			continue;
		}
		if (!is_option(k)) {
			snprintf(err, errlen, "%s:%d: %s: no such option", path, lineno, k);
			fclose(f);
			return -1;
		}
		if (*n >= max - 1 || asprintf(&args[*n], *v ? "--%s=%s" : "--%s", k, v) < 0) {
			snprintf(err, errlen, "%s: too many options", path);
			fclose(f);
			return -1;
		}
		(*n)++;
	}
	fclose(f);
	return 0;
}

/* Options from the file and then the command line, into o; 0, or -1 with err set. */
static int parse_options(struct options *o, char *err, size_t errlen, int *help)
{
	static char *args[256];
	char **file_command = NULL;
	const char *config = DEFAULT_CONFIG;
	unsigned char from_file[256] = { 0 }, from_cmd[256] = { 0 };
	int n = 0, i, c, n_file;

	defaults(o);
	*help = 0;
	/* where the file is, before reading it */
	for (i = 1; i < cmd_argc && strcmp(cmd_argv[i], "--"); i++) {
		if (!strcmp(cmd_argv[i], "--config") && i + 1 < cmd_argc)
			config = cmd_argv[i + 1];
		else if (!strncmp(cmd_argv[i], "--config=", 9))
			config = cmd_argv[i] + 9;
	}
	args[n++] = "serve";
	if (read_config(config, args, &n, 200, &file_command, err, errlen) < 0)
		return -1;
	n_file = n;
	for (i = 1; i < cmd_argc && n < 255; i++)
		args[n++] = cmd_argv[i];
	args[n] = NULL;

	optind = 0;
	opterr = 0;
	n_overridden = 0;
	while ((c = getopt_long(n, args, "+i:c:n:h", long_opts, NULL)) != -1) {
		const char *a = optarg;

		/* the file's options are single "--key=value" words before the command line's */
		if (c > 0 && c < 256) {
			if (optind <= n_file)
				from_file[c] = 1;
			else if (from_file[c] && !from_cmd[c]++ && n_overridden < 32)
				overridden[n_overridden++] = option_name(c);
		}
		switch (c) {
		case 'i':
			if (parse_adapter(a, &o->sel) < 0)
				return snprintf(err, errlen, "--adapter %s: not hciN or an address", a), -1;
			o->adapter = a;
			break;
		case 'c':
			o->channel = atoi(a);
			if (o->channel < 1 || o->channel > 30)
				return snprintf(err, errlen, "--channel %s: 1 to 30", a), -1;
			break;
		case 'n':
			o->max_sessions = atoi(a);
			if (o->max_sessions < 1 || o->max_sessions > MAX_SESSIONS_LIMIT)
				return snprintf(err, errlen, "--max-sessions %s: 1 to %d", a, MAX_SESSIONS_LIMIT), -1;
			break;
		case 'I': o->insecure = 1; break;
		case 's': o->storage = a; break;
		case 'R': o->rfcomm = 0; break;
		case 'C': o->connectable = 0; break;
		case 'S': o->sdp = 0; break;
		case 'W': o->winsize = 0; break;
		case 'T': case 'F':
			if ((*(c == 'T' ? &o->idle_ms : &o->first_input_ms) = parse_duration_ms(a)) < 0)
				return snprintf(err, errlen, "--%s %s: give seconds, or a number with s, m or h",
						c == 'T' ? "idle-timeout" : "first-input-timeout", a), -1;
			break;
		case 'K':
			if ((o->kmsg_level = a ? kmsg_parse_level(a) : KMSG_DEFAULT_LEVEL) < 0)
				return snprintf(err, errlen, "--kmsg=%s: a level (emerg, alert, crit, err, warn, notice, "
						"info, debug, 0-7)", a), -1;
			break;
		case 'f': break;	/* read above */
		case 'X': o->control = a; break;
		case 'G': o->control_group = a; break;
		case 'h': *help = 1; return 0;
		default:
			return snprintf(err, errlen, "%s: %s", args[optind - 1],
					c == ':' ? "needs a value" : "no such option (btconsole serve --help)"), -1;
		}
	}
	if (optind < n && file_command && n_overridden < 32)
		overridden[n_overridden++] = "command";
	if (optind < n)
		o->command = args + optind;
	else if (file_command)
		o->command = file_command;
	else if (!(o->command = default_command()))
		return snprintf(err, errlen, "no agetty, getty or login found: give the session command after --"), -1;
	/* the parse keeps pointers into args: a copy of it for each parse that is kept */
	if (o->command == args + optind) {
		char **copy = calloc(n - optind + 1, sizeof(*copy));

		if (!copy)
			return snprintf(err, errlen, "out of memory"), -1;
		memcpy(copy, args + optind, (n - optind) * sizeof(*copy));
		o->command = copy;
	}
	return 0;
}

/* What the sessions read from session.c and kmsg.c: new sessions start with these. */
static void apply_session_options(void)
{
	winsize_enabled = opt.winsize;
	idle_ms = opt.idle_ms;
	first_input_ms = opt.first_input_ms;
	kmsg_level = opt.kmsg_level;
}

/* ---- sessions ---- */

static struct sess {
	pid_t pid;
	char peer[18];
	const char *transport;
	long started;
} sess[MAX_SESSIONS_LIMIT];
static int n_sess;

int sessions_open(void)
{
	return n_sess;
}

pid_t session_start(int sk, const char *peer, const char *link, const char *transport)
{
	pid_t pid;

	if (n_sess >= opt.max_sessions) {
		static const char msg[] = "\r\nbtconsole: too many sessions\r\n";

		logmsg("%s: refused, %d sessions open", peer, n_sess);
		write_all(sk, msg, sizeof(msg) - 1);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		ev_close_all();	/* the listeners, the control socket, the signalfd, ... */
		session(sk, peer, link, opt.command, n_sess);
	}
	if (pid < 0) {
		logmsg("fork: %s", strerror(errno));
		return -1;
	}
	sess[n_sess].pid = pid;
	snprintf(sess[n_sess].peer, sizeof(sess[n_sess].peer), "%s", peer);
	sess[n_sess].transport = transport;
	sess[n_sess].started = now_ms();
	n_sess++;
	return pid;
}

static void reap(void)
{
	pid_t pid;
	int i;

	while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
		for (i = 0; i < n_sess; i++)
			if (sess[i].pid == pid) {
				sess[i] = sess[--n_sess];
				break;
			}
}

int sessions_drop(const char *peer)
{
	int i, n = 0;

	for (i = 0; i < n_sess; i++)
		if (!strcasecmp(sess[i].peer, peer)) {
			kill(sess[i].pid, SIGTERM);	/* it hangs up its command, then the link */
			n++;
		}
	if (n)
		logmsg("%s: ending %d session%s, as asked", peer, n, n > 1 ? "s" : "");
	return n;
}

void sessions_status(say_fn say, void *ud)
{
	long now = now_ms();
	int i;

	say(ud, "sessions open=%d max=%d", n_sess, opt.max_sessions);
	for (i = 0; i < n_sess; i++)
		say(ud, "session pid=%d peer=%s transport=%s age=%lds", (int)sess[i].pid, sess[i].peer,
		    sess[i].transport, (now - sess[i].started) / 1000);
}

/* ---- reloading ---- */

static int same_str(const char *a, const char *b)
{
	return a == b || (a && b && !strcmp(a, b));
}

static int same_command(char **a, char **b)
{
	while (*a && *b && !strcmp(*a, *b))
		a++, b++;
	return !*a && !*b;
}

static const char *duration(long ms, char *buf, size_t len)
{
	if (!ms)
		return "off";
	snprintf(buf, len, "%lds", ms / 1000);
	return buf;
}

int daemon_reload(say_fn say, void *ud)
{
	struct options old = opt, o;
	char err[256], a[32], b[32];
	int help, changes = 0, i;

	if (parse_options(&o, err, sizeof(err), &help) < 0) {
		say(ud, "error %s: nothing changed", err);
		return -1;
	}
	/* what can't change while running keeps its old value until a restart */
	if (!same_str(o.adapter, old.adapter)) {
		say(ud, "restart needed: adapter");
		o.adapter = old.adapter;
		o.sel = old.sel;
	}
	if (!same_str(o.storage, old.storage)) {
		say(ud, "restart needed: storage");
		o.storage = old.storage;
	}
	if (!same_str(o.control, old.control) || !same_str(o.control_group, old.control_group)) {
		say(ud, "restart needed: control socket");
		o.control = old.control;
		o.control_group = old.control_group;
	}
	for (i = 0; i < n_overridden; i++)
		say(ud, "ignored (set on command line): %s", overridden[i]);
	opt = o;
	apply_session_options();

	if (opt.max_sessions != old.max_sessions) {
		say(ud, "max-sessions: %d (was %d)%s", opt.max_sessions, old.max_sessions,
		    n_sess > opt.max_sessions ? "; the sessions open go on" : "");
		changes++;
	}
	if (opt.idle_ms != old.idle_ms) {
		say(ud, "idle-timeout: %s (was %s), for new sessions", duration(opt.idle_ms, a, sizeof(a)),
		    duration(old.idle_ms, b, sizeof(b)));
		changes++;
	}
	if (opt.first_input_ms != old.first_input_ms) {
		say(ud, "first-input-timeout: %s (was %s)", duration(opt.first_input_ms, a, sizeof(a)),
		    duration(old.first_input_ms, b, sizeof(b)));
		changes++;
	}
	if (opt.winsize != old.winsize) {
		say(ud, "window size: %s, for new sessions", opt.winsize ? "asked" : "not asked");
		changes++;
	}
	if (opt.kmsg_level != old.kmsg_level) {
		say(ud, "kmsg: %s, for new sessions", opt.kmsg_level < 0 ? "off" : kmsg_level_name(opt.kmsg_level));
		changes++;
	}
	if (opt.insecure != old.insecure) {
		say(ud, "insecure: %s", opt.insecure ? "on: any device, paired or not" : "off");
		changes++;
	}
	if (!same_command(opt.command, old.command)) {
		say(ud, "command: %s, for new sessions", opt.command[0]);
		changes++;
	}
	if (opt.rfcomm != old.rfcomm || opt.channel != old.channel || opt.sdp != old.sdp ||
	    opt.connectable != old.connectable || opt.insecure != old.insecure) {
		rfcomm_reload(&old, say, ud);
		changes++;
	}
	if (!changes)
		say(ud, "no changes");
	return 0;
}

/* ---- the daemon ---- */

static void log_say(void *ud, const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	logmsg("reload: %s", line);
}

static void on_signal(int fd, short revents, void *ud)
{
	struct signalfd_siginfo si;

	if (read(fd, &si, sizeof(si)) != sizeof(si))
		return;
	switch (si.ssi_signo) {
	case SIGCHLD:
		reap();
		break;
	case SIGHUP:
		logmsg("SIGHUP: reading the configuration again");
		daemon_reload(log_say, NULL);
		break;
	default:
		logmsg("signal %d: stopping", si.ssi_signo);
		ev_stop();
	}
}

int serve_main(int argc, char **argv)
{
	char err[256];
	sigset_t sigs;
	int help, sfd, i;

	cmd_argc = argc;
	cmd_argv = argv;
	if (parse_options(&opt, err, sizeof(err), &help) < 0) {
		logmsg("%s", err);
		return 2;
	}
	if (help) {
		serve_usage(stdout);
		return 0;
	}
	apply_session_options();
	for (i = 0; i < n_overridden; i++)
		logmsg("%s: set in %s and on the command line, which wins", overridden[i], "the configuration file");

	/* Block the signals we handle; they're read from a signalfd. Sessions need them blocked. */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);
	ev_add(sfd, POLLIN, on_signal, NULL);

	if (!opt.rfcomm)
		logmsg("no transport to offer the console on (--no-rfcomm)");
	if (rfcomm_start() < 0)
		return 1;
	control_start();
	logmsg("btconsole " VERSION ": the console%s, at most %d sessions, sessions run %s",
	       opt.rfcomm ? " over RFCOMM" : "", opt.max_sessions, opt.command[0]);

	ev_run();

	/*
	 * Hang up the sessions; each hangs up its command on the pty. Only them: the process group
	 * can be a supervisor's (runsv), which a kill(0) would take down too.
	 */
	for (i = 0; i < n_sess; i++)
		kill(sess[i].pid, SIGTERM);
	rfcomm_stop();
	control_stop();
	return 0;
}
