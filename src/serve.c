// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole serve: the daemon (docs/DESIGN.md, "Plan: one daemon"). Its options, from the
 * configuration file and the command line; the sessions, on every transport together; signals;
 * and reloading.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <stdint.h>
#include <time.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "daemon.h"
#include "forward.h"
#include "ev.h"
#include "given.h"
#include "kmsg.h"
#include "links.h"
#include "ondemand.h"
#include "share.h"
#include "peers.h"
#include "session.h"
#include "util.h"
#include "sdbus.h"

struct options opt;

/* ---- options ---- */

static const struct option long_opts[] = {
	{ "adapter", required_argument, NULL, 'i' },
	{ "channel", required_argument, NULL, 'c' },
	{ "max-sessions", required_argument, NULL, 'n' },
	{ "insecure", no_argument, NULL, 'I' },
	{ "storage", required_argument, NULL, 's' },
	{ "backend", required_argument, NULL, 'Z' },
	{ "no-rfcomm", no_argument, NULL, 'R' },
	{ "no-connectable", no_argument, NULL, 'C' },
	{ "no-sdp", no_argument, NULL, 'S' },
	{ "no-ble", no_argument, NULL, 'B' },
	{ "psm", required_argument, NULL, 'P' },
	{ "name", required_argument, NULL, 'N' },
	{ "no-winsize", no_argument, NULL, 'W' },
	{ "no-pubkey", no_argument, NULL, 'k' },
	{ "idle-timeout", required_argument, NULL, 'T' },
	{ "first-input-timeout", required_argument, NULL, 'F' },
	{ "kmsg", optional_argument, NULL, 'K' },
	{ "config", required_argument, NULL, 'f' },
	{ "control", required_argument, NULL, 'X' },
	{ "control-group", required_argument, NULL, 'G' },
	{ "button", required_argument, NULL, 'b' },
	{ "hold", required_argument, NULL, 'H' },
	{ "no-grab", no_argument, NULL, 'g' },
	{ "led", required_argument, NULL, 'l' },
	{ "pairing-window", required_argument, NULL, 'w' },
	{ "pairing-classic", no_argument, NULL, 'E' },
	{ "forward-psm", required_argument, NULL, 'L' },
	{ "forward-channel", required_argument, NULL, 'J' },
	{ "forward-le-psm", required_argument, NULL, 'Q' },
	{ "le-interval", required_argument, NULL, 'V' },
	{ "on-demand", no_argument, NULL, 'D' },
	{ "on-demand-window", required_argument, NULL, 'O' },
	{ "on-demand-boot", no_argument, NULL, 'U' },
	{ "help", no_argument, NULL, 'h' },
	{ NULL, 0, NULL, 0 }
};

/* "MIN-MAX" in ms (steps of 1.25: "7.5-15"), or "0": into 1.25 ms units; 0, or -1 if it isn't one. */
static int parse_le_interval(const char *a, int *min, int *max)
{
	char *end;
	double lo, hi;

	if (!strcmp(a, "0") || !strcmp(a, "off")) {
		*min = *max = 0;
		return 0;
	}
	lo = strtod(a, &end);
	if (end == a || *end != '-')
		return -1;
	a = end + 1;
	hi = strtod(a, &end);
	if (end == a || *end)
		return -1;
	lo /= 1.25;
	hi /= 1.25;
	if (lo != (int)lo || hi != (int)hi || lo < 6 || hi > 3200 || lo > hi)
		return -1;
	*min = (int)lo;
	*max = (int)hi;
	return 0;
}

/* "15-30 ms", or "the adapter's own", in BUF */
static const char *le_interval_str(char *buf, size_t len)
{
	if (!opt.le_int_min)
		snprintf(buf, len, "the adapter's own");
	else
		snprintf(buf, len, "%g-%g ms", opt.le_int_min * 1.25, opt.le_int_max * 1.25);
	return buf;
}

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
		"      --backend B       auto (the default): through bluetoothd when it runs, else\n"
		"                        share; bluetoothd: only through it, waiting for it (a\n"
		"                        container beside the host's bluetoothd); share: as one of\n"
		"                        the programs on an adapter shared through btshare, with\n"
		"                        no bluetoothd"
#ifdef OWN_BACKEND
		"; own: owning the controller alone"
#endif
		"\n"
		"      --idle-timeout T  log a session out after T with no input from the client\n"
		"                        (seconds, or e.g. 15m, 1h; 0 = never, the default). It\n"
		"                        warns a minute before\n"
		"      --first-input-timeout T\n"
		"                        drop a connection that sends no key within T of\n"
		"                        connecting, without a warning (default 30s; 0 = never)\n"
		"      --no-winsize      don't ask the client's terminal for its size (for clients\n"
		"                        that aren't terminals)\n"
		"      --no-pubkey       no logins with the users' ssh keys (~/.ssh/authorized_keys):\n"
		"                        passwords only, on the console and for forwarding\n"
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
		"BLE:\n"
		"      --no-ble          don't offer the console over BLE\n"
		"      --psm PSM         the L2CAP channel's PSM, 0x80 to 0xff (default 0x%02x);\n"
		"                        0: the GATT service only\n"
		"      --name NAME       advertise as NAME (default: the adapter's name)\n"
		"      --le-interval MIN-MAX\n"
		"                        the LE connection interval to ask of a device that\n"
		"                        connects with one outside it, in ms (default 15-15; 7.5\n"
		"                        at the least; macOS refuses a MIN under 15, and a range\n"
		"                        under 15 wide but 15-15). Shorter is faster:\n"
		"                        downloads from the box at 15 ms are twice as fast as at\n"
		"                        30, macOS's own. It takes more radio time from Wi-Fi on a\n"
		"                        combined chip, and applies to the adapter's outgoing\n"
		"                        connections too. 0: leave the adapter's alone (the\n"
		"                        kernel's default is 30-50)\n"
		"\n"
		"Pairing mode (btconsole pairing --now opens it too):\n"
		"      --button DEV[:KEY] a long press of this input device's key (name or number;\n"
		"                        default: any key on it) opens it, e.g.\n"
		"                        /dev/input/by-path/platform-gpio-keys-event:KEY_RESTART\n"
		"                        (btconsole pairing --list-buttons). Bluetooth and\n"
		"                        virtual input devices are refused\n"
		"      --hold SECONDS    how long to hold it (default 3)\n"
		"      --no-grab         don't take the button for ourselves (then logind and\n"
		"                        others see the press too)\n"
		"      --led NAME        blink /sys/class/leds/NAME while it is open\n"
		"      --pairing-window SECONDS\n"
		"                        how long it stays open (default 120)\n"
		"      --pairing-classic discoverable over classic too, for devices without BLE\n"
		"                        (by default only over BLE: a computer that does both pairs\n"
		"                        over BLE then, and gets the classic key with it)\n"
		"\n"
		"On the air only when asked for (not with bluetoothd):\n"
		"      --on-demand       don't advertise, and take no connection, until the button is\n"
		"                        held or \"btconsole on-demand --now\" asks for it. The button\n"
		"                        opens no pairing mode then. Over BLE only: RFCOMM and classic\n"
		"                        forwarding are off\n"
		"      --on-demand-window SECONDS\n"
		"                        for how long (default 600)\n"
		"      --on-demand-boot  also for that long after the machine started\n"
		"\n"
		"Forwarding (btconsole -L; the access list's forward= says which device may reach\n"
		"which port on localhost; none without it):\n"
		"      --forward-psm PSM the classic L2CAP PSM (default 0x%04x); 0: none\n"
		"      --forward-channel N\n"
		"                        the RFCOMM channel, for clients that have only RFCOMM\n"
		"                        (macOS, Windows; default %d); 0: none\n"
		"      --forward-le-psm PSM\n"
		"                        the LE PSM, for clients whose console is over LE: 0x80 to\n"
		"                        0xff (default 0x%02x); 0: none\n"
		"\n"
		"The daemon:\n"
		"      --config FILE     the configuration file (default %s)\n"
		"      --control PATH    the control socket (default /run/btconsole/control, or\n"
		"                        /var/run/btconsole/control where there is no /run)\n"
		"      --control-group G let group G ask for the status, the paired devices\n"
		"                        and a scan too (root does the rest)\n"
		"\n"
		"  command               run for each session on a pty (its stdin, stdout and\n"
		"                        controlling tty); {pty} becomes the pty name, e.g. pts/3\n"
		"                        (default: agetty --noissue {pty} 115200 xterm-256color;\n"
		"                        without agetty: /usr/libexec/login.sh (OpenWrt), busybox\n"
		"                        getty, or /bin/login)\n",
		DEFAULT_CONFIG, DEFAULT_MAX_SESSIONS, DEFAULT_CHANNEL, DEFAULT_PSM, DEFAULT_FORWARD_PSM, DEFAULT_FORWARD_CHANNEL, DEFAULT_FORWARD_LE_PSM, DEFAULT_CONFIG);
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
	o->want = -1;
	o->max_sessions = DEFAULT_MAX_SESSIONS;
	o->winsize = 1;
	o->pubkey = 1;
	o->kmsg_level = -1;
	o->first_input_ms = 30000;
	o->rfcomm = 1;
	o->channel = DEFAULT_CHANNEL;
	o->sdp = 1;
	o->connectable = 1;
	o->ble = 1;
	o->psm = DEFAULT_PSM;
	o->grab = 1;
	o->hold_ms = 3000;
	o->pairing_window = 120;
	o->on_demand_window = 600;
	o->forward_psm = DEFAULT_FORWARD_PSM;
	o->forward_le_psm = DEFAULT_FORWARD_LE_PSM;
	o->le_int_min = 12;	/* 15 ms: macOS connects at 30, and takes 15 when asked */
	o->le_int_max = 12;
	o->forward_channel = DEFAULT_FORWARD_CHANNEL;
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

/* 0: not an option of the file's; 1: one; 2: one that takes a value and can't do without. */
static int is_option(const char *name)
{
	const struct option *o;

	for (o = long_opts; o->name; o++)
		if (!strcmp(o->name, name) && strcmp(name, "config") && strcmp(name, "help"))
			return o->has_arg == required_argument ? 2 : 1;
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
		if (is_option(k) == 2 && !*v) {
			/* as "--key" it would take the next line for its value, and that line's option
			 * would be lost without a word */
			snprintf(err, errlen, "%s:%d: %s needs a value", path, lineno, k);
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
		case 'Z':
			if (!strcmp(a, "auto"))
				o->want = -1;
			else if (!strcmp(a, "bluetoothd"))
				o->want = BACKEND_BLUETOOTHD;
			else if (!strcmp(a, "own"))
#ifdef OWN_BACKEND
				o->want = BACKEND_OWN;
#else
				return snprintf(err, errlen, "--backend own: this build has no own backend (it is built in with make OWN=1); "
						"without bluetoothd the daemon runs on the share backend"), -1;
#endif
			else if (!strcmp(a, "share"))
				o->want = BACKEND_SHARE;
			else
				return snprintf(err, errlen, "--backend %s: auto, bluetoothd, own or share", a), -1;
			break;
		case 'R': o->rfcomm = 0; break;
		case 'C': o->connectable = 0; break;
		case 'S': o->sdp = 0; break;
		case 'B': o->ble = 0; break;
		case 'P':
			o->psm = strtol(a, NULL, 0);
			if (o->psm && (o->psm < 0x80 || o->psm > 0xff))
				return snprintf(err, errlen, "--psm %s: 0x80 to 0xff, or 0 for no L2CAP channel", a), -1;
			break;
		case 'L':
			o->forward_psm = strtol(a, NULL, 0);
			if (o->forward_psm && !forward_psm_valid(o->forward_psm))
				return snprintf(err, errlen, "--forward-psm %s: odd, its upper byte even, 0x1001 or above "
						"(0x1001, 0x1003, ...), or 0 for none", a), -1;
			break;
		case 'Q':
			o->forward_le_psm = strtol(a, NULL, 0);
			if (o->forward_le_psm && (o->forward_le_psm < 0x80 || o->forward_le_psm > 0xff))
				return snprintf(err, errlen, "--forward-le-psm %s: 0x80 to 0xff, or 0 for none", a), -1;
			break;
		case 'V':
			if (parse_le_interval(a, &o->le_int_min, &o->le_int_max) < 0)
				return snprintf(err, errlen, "--le-interval %s: MIN-MAX in ms, 7.5 to 4000, in steps of "
						"1.25 (15-15, 7.5-15), or 0 for the adapter's own", a), -1;
			break;
		case 'J':
			o->forward_channel = strtol(a, NULL, 10);
			if (o->forward_channel < 0 || o->forward_channel > 30)
				return snprintf(err, errlen, "--forward-channel %s: 1 to 30, or 0 for none", a), -1;
			break;
		case 'N':
			if (!*a || strlen(a) > 248)
				return snprintf(err, errlen, "--name: 1 to 248 characters"), -1;
			o->name = a;
			break;
		case 'W': o->winsize = 0; break;
		case 'k': o->pubkey = 0; break;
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
		case 'b': o->button = a; break;
		case 'H':
			o->hold_ms = (long long)(atof(a) * 1000);
			if (o->hold_ms < 100 || o->hold_ms > 60000)
				return snprintf(err, errlen, "--hold %s: 0.1 to 60 seconds", a), -1;
			break;
		case 'g': o->grab = 0; break;
		case 'l': o->led = a; break;
		case 'w':
			o->pairing_window = strtoul(a, NULL, 10);
			if (o->pairing_window < 10 || o->pairing_window > 3600)
				return snprintf(err, errlen, "--pairing-window %s: 10 to 3600 seconds", a), -1;
			break;
		case 'E': o->pairing_classic = 1; break;
		case 'D': o->on_demand = 1; break;
		case 'U': o->on_demand_boot = 1; break;
		case 'O':
			o->on_demand_window = strtoul(a, NULL, 10);
			if (o->on_demand_window < 10 || o->on_demand_window > 86400)
				return snprintf(err, errlen, "--on-demand-window %s: 10 to 86400 seconds", a), -1;
			break;
		case 'X': o->control = a; break;
		case 'G': o->control_group = a; break;
		case 'h': *help = 1; return 0;
		default:
			return snprintf(err, errlen, "%s: %s", args[optind - 1],
					c == ':' ? "needs a value" : "no such option (btconsole serve --help)"), -1;
		}
	}
	if (o->on_demand_boot && !o->on_demand)
		return snprintf(err, errlen, "--on-demand-boot does nothing without --on-demand"), -1;
	if (o->on_demand && !o->ble)
		return snprintf(err, errlen, "--on-demand is for the console over BLE, and --no-ble turns that off"), -1;
	if (o->on_demand && o->insecure)
		return snprintf(err, errlen, "--on-demand and --insecure: one of them"), -1;
	if (o->on_demand)	/* a classic adapter answers whoever knows its address: only BLE can be off the air */
		o->rfcomm = o->forward_psm = o->forward_channel = 0;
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
	pubkey_enabled = opt.pubkey;
	idle_ms = opt.idle_ms;
	first_input_ms = opt.first_input_ms;
	kmsg_level = opt.kmsg_level;
}

/* ---- sessions ---- */

/*
 * Close every fd from LOW up. The session's process never execs (its command runs in a child of
 * its own), so O_CLOEXEC doesn't close them: what the daemon had open that the event loop doesn't
 * know of (a bluetoothd backend's socketpairs, the bus, ...) would otherwise stay open in it, and
 * hold the other ends of those sockets open for as long as the session lasts.
 */
static void close_from(int low)
{
	DIR *d;
	struct dirent *e;

#ifdef SYS_close_range
	if (syscall(SYS_close_range, (unsigned)low, ~0U, 0) == 0)
		return;
#endif
	d = opendir("/proc/self/fd");
	if (!d) {
		for (int fd = low; fd < 1024; fd++)
			close(fd);
		return;
	}
	while ((e = readdir(d))) {
		int fd = atoi(e->d_name);

		if (fd >= low && fd != dirfd(d))
			close(fd);
	}
	closedir(d);
}

pid_t session_start(int sk, const char *peer, const bdaddr_t *local, const char *link, enum transport t)
{
	char why[128], box[18];
	pid_t pid;

	int closed = !on_air();

	if (closed)
		snprintf(why, sizeof(why), "the console isn't on the air now: ask for it at the box");
	if (closed || peers_may_start(peer, t, why, sizeof(why)) < 0) {
		char msg[200];

		logmsg("%s: refused on %s: %s", peer, transport_name(t), why);
		snprintf(msg, sizeof(msg), "\r\nbtconsole: refused: %s\r\n", why);
		/*
		 * Said if it can be said at once, and never waited for: this is the daemon's loop, and
		 * the socket is a blocking one (the session's). A peer that gives its LE channel no
		 * credits, or doesn't read, would hold up everything else here.
		 */
		if (send(sk, msg, strlen(msg), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno == ENOTSOCK) {
			int fl = fcntl(sk, F_GETFL);

			if (fl >= 0 && fcntl(sk, F_SETFL, fl | O_NONBLOCK) == 0) {
				if (write(sk, msg, strlen(msg)) < 0) { }	/* not said, then */
				fcntl(sk, F_SETFL, fl);
			}
		}
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		ev_close_all();	/* the listeners, the control socket, the signalfd, ... */
		if (sk != 3 && dup3(sk, 3, O_CLOEXEC) == 3)
			sk = 3;
		close_from(sk + 1);	/* and everything else; stdio and the session's socket stay */
		ba2str(local, box);
		session(sk, peer, box, link, opt.command, peers_sessions());
	}
	if (pid < 0) {
		logmsg("fork: %s", strerror(errno));
		return -1;
	}
	peers_session_started(peer, t, pid);
	return pid;
}

static void reap(void)
{
	pid_t pid;

	while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
		peers_session_ended(pid);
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

static const char *duration(long long ms, char *buf, size_t len)
{
	if (!ms)
		return "off";
	snprintf(buf, len, "%llds", ms / 1000);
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
	if (o.want != old.want) {
		say(ud, "restart needed: backend");
		o.want = old.want;
	}
	if (!same_str(o.control, old.control) || !same_str(o.control_group, old.control_group)) {
		say(ud, "restart needed: control socket");
		o.control = old.control;
		o.control_group = old.control_group;
	}
	if (o.on_demand && backend == BACKEND_BLUETOOTHD) {
		say(ud, "error --on-demand can't be used while bluetoothd runs: nothing changed");
		return -1;
	}
	for (i = 0; i < n_overridden; i++)
		say(ud, "ignored (set on command line): %s", overridden[i]);
	opt = o;
	apply_session_options();

	if (opt.max_sessions != old.max_sessions) {
		say(ud, "max-sessions: %d (was %d)%s", opt.max_sessions, old.max_sessions,
		    peers_sessions() > opt.max_sessions ? "; the sessions open go on" : "");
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
	if (opt.pubkey != old.pubkey) {
		say(ud, "keys: %s, for new logins", opt.pubkey ? "the users' authorized_keys" : "off (--no-pubkey)");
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
	if (opt.ble != old.ble || opt.psm != old.psm || opt.insecure != old.insecure || !same_str(opt.name, old.name)) {
		ble_reload(&old, say, ud);
		changes++;
	}
	if (opt.le_int_min != old.le_int_min || opt.le_int_max != old.le_int_max) {
		say(ud, "le-interval: %s, for devices that connect from now on", le_interval_str(a, sizeof(a)));
		links_le_interval();
		changes++;
	}
	if (opt.forward_psm != old.forward_psm || opt.forward_channel != old.forward_channel ||
	    opt.forward_le_psm != old.forward_le_psm || opt.ble != old.ble) {
		forward_reload(&old, say, ud);
		changes++;
	}
	if (!same_str(opt.button, old.button) || opt.grab != old.grab || opt.hold_ms != old.hold_ms ||
	    !same_str(opt.led, old.led) || opt.pairing_window != old.pairing_window ||
	    opt.pairing_classic != old.pairing_classic) {
		pairing_reload(&old, say, ud);
		changes++;
	}
	if (opt.on_demand != old.on_demand || opt.on_demand_window != old.on_demand_window ||
	    opt.on_demand_boot != old.on_demand_boot) {
		ondemand_reload(&old, say, ud);
		changes++;
	}
	if (backend == BACKEND_OWN && (opt.rfcomm != old.rfcomm || opt.connectable != old.connectable))
		own_reload();
	if (backend == BACKEND_SHARE && (opt.le_int_min != old.le_int_min || opt.le_int_max != old.le_int_max))
		share_reload();
	changes += given_reload(say, ud);
	if (!changes)
		say(ud, "no changes");
	return 0;
}

/* ---- the backend ---- */

enum backend backend;

/* Does org.bluez have an owner on the system bus? */
static int bluetoothd_on_bus(void)
{
	sd_bus *bus = NULL;
	sd_bus_message *m = NULL;
	int owned = 0;

	if (sd_bus_open_system(&bus) >= 0 &&
	    sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			       "NameHasOwner", NULL, &m, "s", "org.bluez") >= 0)
		sd_bus_message_read(m, "b", &owned);
	sd_bus_message_unref(m);
	sd_bus_unref(bus);
	return owned;
}

/*
 * bluetoothd if org.bluez has an owner on the system bus; else the share backend. --backend
 * bluetoothd waits for bluetoothd instead (until SIGTERM or SIGINT, which are blocked here: -1);
 * --backend own and --backend share don't look.
 */
static int choose_backend(void)
{
	struct timespec two = { 2, 0 };
	sigset_t stop;

	if (opt.want == BACKEND_OWN) {
		backend = BACKEND_OWN;
		logmsg("backend: own (--backend own)");
		return 0;
	}
	if (opt.want == BACKEND_SHARE) {
		backend = BACKEND_SHARE;
		logmsg("backend: share (--backend share)");
		return 0;
	}
	sigemptyset(&stop);
	sigaddset(&stop, SIGTERM);
	sigaddset(&stop, SIGINT);
	for (int waiting = 0;; waiting = 1) {
		if (bluetoothd_on_bus()) {
			backend = BACKEND_BLUETOOTHD;
			logmsg("backend: bluetoothd (org.bluez is on the system bus)");
			return 0;
		}
		if (opt.want != BACKEND_BLUETOOTHD)
			break;
		if (!waiting)
			logmsg("waiting for bluetoothd on the system bus (--backend bluetoothd)");
		if (sigtimedwait(&stop, NULL, &two) > 0)
			return -1;
	}
	backend = BACKEND_SHARE;
	logmsg("backend: share (no bluetoothd)");
	return 0;
}

/*
 * The backend can't change while running: when bluetoothd appears on the bus under the own
 * backend (started by hand, or by D-Bus activation when a client asks for org.bluez), or goes
 * away under its own, stop; the init system starts the daemon again, on the other backend. It
 * never shares the controller with bluetoothd.
 */
static int backend_changed;
static sd_bus *watch_bus;

/* The daemon's one connection to the system bus, for the bluetoothd backend too (bluez.c). */
sd_bus *serve_bus(void)
{
	return watch_bus;
}

static int on_name_owner(sd_bus_message *m, void *ud, sd_bus_error *e)
{
	const char *name, *old, *new;

	if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0 || strcmp(name, "org.bluez"))
		return 0;
	if ((backend != BACKEND_BLUETOOTHD && *new && opt.want < 0) || (backend == BACKEND_BLUETOOTHD && !*new)) {
		logmsg("bluetoothd %s the system bus: stopping, to start again on the %s backend",
		       *new ? "appeared on" : "left", *new ? "bluetoothd" : "share");
		backend_changed = 1;
		ev_stop();
	}
	return 0;
}

static short bus_prepare(int fd, void *ud, int *timeout_ms)
{
	uint64_t t;
	int r;

	while ((r = sd_bus_process(watch_bus, NULL)) > 0)
		;
	if (sd_bus_get_timeout(watch_bus, &t) >= 0 && t != UINT64_MAX) {
		struct timespec ts;
		uint64_t now;

		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
		*timeout_ms = t <= now ? 0 : (t - now) / 1000 >= INT_MAX ? INT_MAX : (int)((t - now + 999) / 1000);
	}
	r = sd_bus_get_events(watch_bus);
	return r > 0 ? r : POLLIN;
}

static void bus_io(int fd, short revents, void *ud)
{
	int r;

	while ((r = sd_bus_process(watch_bus, NULL)) > 0)
		;
	if (r < 0) {
		logmsg("system bus: %s: stopping", strerror(-r));
		ev_del(fd);
		if (backend == BACKEND_BLUETOOTHD) {
			backend_changed = 1;	/* nothing works without it: the init system starts us again */
			ev_stop();
		}
	}
}

static void watch_backend(void)
{
	if (sd_bus_open_system(&watch_bus) < 0) {
		watch_bus = NULL;	/* no bus: no bluetoothd can come either */
		return;
	}
	if (sd_bus_match_signal(watch_bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
				"NameOwnerChanged", on_name_owner, NULL) < 0) {
		sd_bus_unref(watch_bus);
		watch_bus = NULL;
		return;
	}
	ev_add_prepared(sd_bus_get_fd(watch_bus), bus_prepare, bus_io, NULL);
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
	static const struct peers_env env = { links_disconnect, kill };
	static const struct peers_env share_env = { share_disconnect, kill };
	char err[256];
	sigset_t sigs;
	int help, sfd, i, failed;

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

	if (choose_backend() < 0)
		return 1;
	if (opt.on_demand && backend == BACKEND_BLUETOOTHD) {
		/* and not the console all the time instead */
		logmsg("--on-demand can't be used while bluetoothd runs: stop and disable bluetoothd, or take on-demand out");
		return 1;
	}
	/* on a shared adapter a link is ended only when no other program uses the device */
	peers_init(backend == BACKEND_SHARE ? &share_env : &env);
	if ((backend == BACKEND_OWN && own_start() < 0) || (backend == BACKEND_SHARE && share_start() < 0))
		return 1;
	links_start();
	watch_backend();
	if (backend == BACKEND_BLUETOOTHD && bluez_start() < 0)
		return 1;
	given_start();
	ondemand_start();
	if (!opt.rfcomm && !opt.ble)
		logmsg("no transport to offer the console on (--no-rfcomm, --no-ble)");
	if (rfcomm_start() < 0)
		return 1;
	ble_start();
	forward_start();
	pairing_start();
	control_start();
	logmsg("btconsole " VERSION ": the console%s%s, at most %d sessions, sessions run %s",
	       opt.rfcomm ? " over RFCOMM" : "", opt.ble ? (opt.rfcomm ? " and BLE" : " over BLE") : "",
	       opt.max_sessions, opt.command[0]);

	failed = ev_run() < 0;

	/*
	 * Hang up the sessions; each hangs up its command on the pty. Only them: the process group
	 * can be a supervisor's (runsv), which a kill(0) would take down too.
	 */
	peers_kill_all(SIGTERM);
	ondemand_end();
	pairing_end();
	ble_stop("stopping");
	forward_stop();
	rfcomm_stop();
	if (backend == BACKEND_OWN)
		own_stop();
	else if (backend == BACKEND_SHARE)
		share_stop();
	else
		bluez_stop();
	links_stop();
	control_stop();
	/* a failure, for Restart=on-failure; 75 (EX_TEMPFAIL): only to start again on the other backend */
	return backend_changed ? 75 : failed ? 1 : 0;
}
