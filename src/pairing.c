// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pairing mode, for headless boxes (docs/DESIGN.md, "Pairing mode").
 *
 * In the daemon: the window, on either backend (own.c, bluez.c), opened by a long press of a
 * button (--button, --hold) or over the control socket, with an LED blinking while it is open
 * (--led). The window makes the adapter discoverable and pairable for --pairing-window seconds,
 * accepts the first device that pairs ("just works": the box has no display or keyboard to
 * confirm a passkey), and closes again. Paired devices are not marked trusted. It is
 * discoverable over BLE only, classic staying connectable: a computer that does both pairs over
 * BLE then and derives the classic key with it, where Windows, finding the box over classic,
 * pairs over classic only and has no key for BLE. --classic (the daemon's --pairing-classic for
 * the button) makes it discoverable over classic too, for devices without BLE.
 *
 * The CLI, a client of the control socket:
 *
 *   btconsole pairing --now [--window SECONDS] [--classic] [--detach]   open pairing mode now
 *   btconsole pairing --stop                                close it
 *   btconsole pairing --list-buttons                        input devices and their keys
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "daemon.h"
#include "devices.h"
#include "ev.h"
#include "ondemand.h"
#include "share.h"
#include "util.h"

#define BUTTON_RETRY_MS	10000	/* a button device that went away (USB): try again this often */

/* ---- keys ---- */

static const struct {
	const char *name;
	int code;
} key_names[] = {
	{ "KEY_POWER", KEY_POWER }, { "KEY_RESTART", KEY_RESTART }, { "KEY_WPS_BUTTON", KEY_WPS_BUTTON },
	{ "KEY_PROG1", KEY_PROG1 }, { "KEY_PROG2", KEY_PROG2 }, { "KEY_CONFIG", KEY_CONFIG },
	{ "KEY_SETUP", KEY_SETUP }, { "KEY_CONNECT", KEY_CONNECT }, { "KEY_BLUETOOTH", KEY_BLUETOOTH },
	{ "KEY_VENDOR", KEY_VENDOR }, { "KEY_BACK", KEY_BACK }, { "KEY_ESC", KEY_ESC },
	{ "BTN_0", BTN_0 }, { "BTN_1", BTN_1 }, { "BTN_2", BTN_2 }, { "BTN_3", BTN_3 },
	{ NULL, 0 }
};

static const char *key_name(int code)
{
	int i;

	for (i = 0; key_names[i].name; i++)
		if (key_names[i].code == code)
			return key_names[i].name;
	return NULL;
}

static int parse_key(const char *s)
{
	char *end;
	long long v;
	int i;

	for (i = 0; key_names[i].name; i++)
		if (!strcasecmp(s, key_names[i].name))
			return key_names[i].code;
	v = strtol(s, &end, 0);
	return (*s && !*end && v >= 0 && v <= KEY_MAX) ? (int)v : -2;
}

/*
 * DEVICE[:KEY] into the device's path and the key (-1: any key on it). by-path names can contain
 * colons themselves, so only a suffix that is a key, or that isn't part of an existing path, is
 * split off. 0, or -1 with why.
 */
static int pairing_parse_button(const char *spec, char *dev, size_t len, int *key, char *why, size_t wlen)
{
	const char *colon = strrchr(spec, ':');

	*key = -1;
	snprintf(dev, len, "%s", spec);
	if (colon && (parse_key(colon + 1) >= 0 || access(spec, F_OK) < 0)) {
		*key = parse_key(colon + 1);
		if (*key < 0)
			return snprintf(why, wlen, "unknown key %s (a number; see btconsole pairing --list-buttons)",
					colon + 1), -1;
		snprintf(dev, len, "%.*s", (int)(colon - spec), spec);
	}
	return 0;
}

/* ---- in the daemon: the LED ---- */

static char led[PATH_MAX];		/* /sys/class/leds/NAME while blinking, or "" */
static char led_trigger[64], led_brightness[16];

static int sysfs_write(const char *dir, const char *file, const char *val)
{
	char path[PATH_MAX + 32];
	int fd, r;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	r = write(fd, val, strlen(val)) < 0 ? -1 : 0;
	close(fd);
	return r;
}

static void sysfs_read(const char *dir, const char *file, char *buf, size_t len)
{
	char path[PATH_MAX + 32];
	ssize_t n;
	int fd;

	buf[0] = 0;
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, buf, len - 1);
	close(fd);
	buf[n > 0 ? n : 0] = 0;
}

void pairing_led_on(void)
{
	char triggers[4096], *s, *e;

	if (!opt.led || led[0])
		return;
	snprintf(led, sizeof(led), "/sys/class/leds/%s", opt.led);
	/* the active trigger ("[name]") and brightness, to restore them afterwards */
	sysfs_read(led, "trigger", triggers, sizeof(triggers));
	s = strchr(triggers, '[');
	e = s ? strchr(s, ']') : NULL;
	if (s && e && (size_t)(e - s - 1) < sizeof(led_trigger))
		snprintf(led_trigger, sizeof(led_trigger), "%.*s", (int)(e - s - 1), s + 1);
	else
		strcpy(led_trigger, "none");
	sysfs_read(led, "brightness", led_brightness, sizeof(led_brightness));
	if (sysfs_write(led, "trigger", "timer") < 0) {
		logmsg("LED %s: %s", opt.led, strerror(errno));
		led[0] = 0;
		return;
	}
	sysfs_write(led, "delay_on", "150");
	sysfs_write(led, "delay_off", "150");
}

void pairing_closed(void)
{
	if (!led[0] || (opt.on_demand && on_air()) || pairing_left() > 0)
		return;
	sysfs_write(led, "trigger", led_trigger);
	if (!strcmp(led_trigger, "none") && led_brightness[0])
		sysfs_write(led, "brightness", led_brightness);
	led[0] = 0;
}

/* ---- in the daemon: the window, on either backend ---- */

int pairing_open(unsigned secs, int classic, char *why, size_t len)
{
	int ble = !classic, r;

	if (ble && !opt.ble) {
		logmsg("pairing mode: discoverable over classic too: BLE is off (--no-ble)");
		ble = 0;
	}
	r = backend == BACKEND_OWN ? own_pair_open(secs, ble, why, len) :
	    backend == BACKEND_SHARE ? share_pair_open(secs, ble, why, len) : bluez_pair_open(secs, ble, why, len);

	if (r == 0)
		pairing_led_on();
	return r;
}

void pairing_stop(void)
{
	if (backend == BACKEND_OWN)
		own_pair_stop();
	else if (backend == BACKEND_SHARE)
		share_pair_stop();
	else
		bluez_pair_stop();
}

long long pairing_left(void)
{
	return backend == BACKEND_OWN ? own_pair_left() : backend == BACKEND_SHARE ? share_pair_left() : bluez_pair_left();
}

/* ---- in the daemon: the button ---- */

static int button = -1, button_key = -1;
static char button_dev[PATH_MAX];
static unsigned hold_timer, retry_timer;

static void button_close(void)
{
	if (hold_timer)
		ev_cancel(hold_timer);
	if (retry_timer)
		ev_cancel(retry_timer);
	hold_timer = retry_timer = 0;
	if (button >= 0) {
		ev_del(button);
		close(button);
		button = -1;
	}
}

static void held(void *ud)
{
	char why[128];

	hold_timer = 0;
	logmsg("button held for %.1f s", opt.hold_ms / 1000.0);
	if (opt.on_demand) {	/* and never pairing mode: whoever stands at the box may press it, and would be let in */
		ondemand_open(opt.on_demand_window);
		return;
	}
	if (pairing_left())
		logmsg("pairing mode is open already");
	else if (pairing_open(opt.pairing_window, opt.pairing_classic, why, sizeof(why)) < 0)
		logmsg("pairing mode: %s", why);
}

static void button_retry(void *ud);

static void on_button(int fd, short revents, void *ud)
{
	struct input_event ie[16];
	ssize_t n = read(fd, ie, sizeof(ie));
	size_t i;

	if (n < 0 && errno == EAGAIN)
		return;
	if (n <= 0) {
		logmsg("button %s: %s: trying again every %d s", button_dev, n < 0 ? strerror(errno) : "gone",
		       BUTTON_RETRY_MS / 1000);
		button_close();
		retry_timer = ev_after(BUTTON_RETRY_MS, button_retry, NULL);
		return;
	}
	for (i = 0; i < n / sizeof(ie[0]); i++) {
		if (ie[i].type != EV_KEY || (button_key >= 0 && ie[i].code != button_key))
			continue;
		if (ie[i].value == 1 && !hold_timer)
			hold_timer = ev_after(opt.hold_ms, held, NULL);
		else if (ie[i].value == 0 && hold_timer) {
			ev_cancel(hold_timer);
			hold_timer = 0;
		}
	}
}

/* 0, -1 (don't try again), -2 (not there: try again) */
static int button_open(int quiet)
{
	struct input_id id;
	char why[160];
	int fd;

	if (pairing_parse_button(opt.button, button_dev, sizeof(button_dev), &button_key, why, sizeof(why)) < 0) {
		logmsg("button: %s", why);
		return -1;
	}
	fd = open(button_dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (!quiet)
			logmsg("button %s: %s: trying again every %d s", button_dev, strerror(errno), BUTTON_RETRY_MS / 1000);
		return -2;
	}
	/* a key that arrives over Bluetooth (an AVRCP remote, a keyboard) is not a physical press */
	if (ioctl(fd, EVIOCGID, &id) == 0 && (id.bustype == BUS_BLUETOOTH || id.bustype == BUS_VIRTUAL)) {
		logmsg("button %s is a %s input device: use a physical button", button_dev,
		       id.bustype == BUS_BLUETOOTH ? "Bluetooth" : "virtual");
		close(fd);
		return -1;
	}
	/* so that logind's power or reboot handling for that button doesn't fire */
	if (opt.grab && ioctl(fd, EVIOCGRAB, 1) < 0)
		logmsg("button %s: exclusive access failed (%s): other programs still see it", button_dev,
		       strerror(errno));
	button = fd;
	ev_add(fd, POLLIN, on_button, NULL);
	logmsg("hold %s%s%s for %.1f s to %s", button_dev, button_key >= 0 ? " key " : "",
	       button_key >= 0 ? (key_name(button_key) ? key_name(button_key) : "?") : "", opt.hold_ms / 1000.0,
	       opt.on_demand ? "put the console on the air" : "open pairing mode");
	return 0;
}

static void button_retry(void *ud)
{
	retry_timer = 0;
	if (opt.button && button_open(1) == -2)
		retry_timer = ev_after(BUTTON_RETRY_MS, button_retry, NULL);
}

void pairing_start(void)
{
	if (opt.button && button_open(0) == -2)
		retry_timer = ev_after(BUTTON_RETRY_MS, button_retry, NULL);
}

void pairing_end(void)
{
	button_close();
	if (pairing_left())
		pairing_stop();
	pairing_closed();
}

static int same(const char *a, const char *b)
{
	return a == b || (a && b && !strcmp(a, b));
}

void pairing_reload(const struct options *old, say_fn say, void *ud)
{
	if (!same(opt.button, old->button) || opt.grab != old->grab) {
		button_close();
		pairing_start();
		say(ud, "button: %s", opt.button ? (button >= 0 ? opt.button : "not opened (see the log)") : "none");
	}
	if (opt.hold_ms != old->hold_ms)
		say(ud, "hold: %.1f s", opt.hold_ms / 1000.0);
	if (opt.pairing_window != old->pairing_window)
		say(ud, "pairing-window: %u s, from the next time it opens", opt.pairing_window);
	if (opt.pairing_classic != old->pairing_classic)
		say(ud, "pairing-classic: %s, from the next time the button opens it", opt.pairing_classic ? "on" : "off");
	if (!same(opt.led, old->led))
		say(ud, "led: %s, from the next time pairing mode opens", opt.led ? opt.led : "none");
}

void pairing_status(say_fn say, void *ud)
{
	/* the backend's status says whether the window is open */
	if (opt.button)
		say(ud, "button %s %s hold=%.1fs window=%us", button_dev[0] ? button_dev : opt.button,
		    button >= 0 ? "ready" : "missing", opt.hold_ms / 1000.0, opt.on_demand ? opt.on_demand_window : opt.pairing_window);
}

/* ---- the CLI ---- */

#define BITS_LONG (sizeof(long) * 8)
#define TEST_BIT(bit, arr) ((arr[(bit) / BITS_LONG] >> ((bit) % BITS_LONG)) & 1)

static int list_buttons(void)
{
	const char *dir = "/dev/input/by-path";
	struct dirent *d;
	DIR *dp = opendir(dir);
	int listed = 0, denied = 0;

	if (!dp) {
		dp = opendir(dir = "/dev/input");
		if (!dp) {
			perror("/dev/input");
			return 1;
		}
	}
	while ((d = readdir(dp))) {
		unsigned long keys[KEY_MAX / BITS_LONG + 1];
		char path[PATH_MAX], name[128] = "?";
		struct input_id id;
		int fd, k, shown = 0;

		if (d->d_name[0] == '.' || (strcmp(dir, "/dev/input") == 0 && strncmp(d->d_name, "event", 5)))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, d->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			denied += errno == EACCES || errno == EPERM;
			continue;
		}
		listed++;
		ioctl(fd, EVIOCGNAME(sizeof(name)), name);
		memset(keys, 0, sizeof(keys));
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
		if (ioctl(fd, EVIOCGID, &id) < 0)
			id.bustype = 0;
		printf("%s  (%s%s)\n", path, name, id.bustype == BUS_BLUETOOTH ? ", Bluetooth: not usable" : "");
		for (k = 0; k < KEY_MAX && shown < 12; k++) {
			if (!TEST_BIT(k, keys))
				continue;
			printf("    key %d%s%s\n", k, key_name(k) ? " " : "", key_name(k) ? key_name(k) : "");
			shown++;
		}
		close(fd);
	}
	closedir(dp);
	if (!listed) {
		fprintf(stderr, denied ? "btconsole pairing: no input device could be read: run it as root\n"
				       : "btconsole pairing: no input devices\n");
		return 1;
	}
	return 0;
}

static void pairing_usage(FILE *f)
{
	fprintf(f,
		"usage: btconsole pairing --now [options]\n"
		"       btconsole pairing --stop\n"
		"       btconsole pairing --list-buttons\n"
		"\n"
		"Asks btconsole serve to open pairing mode: the box is discoverable over BLE and\n"
		"pairable until the first device pairs, or for the window. A computer that does both\n"
		"pairs over BLE and gets the classic key with it (in Windows' Add device, choose\n"
		"Show all devices). A button that opens it is set in btconsole serve's\n"
		"configuration (button, hold, led; see btconsole serve --help).\n"
		"\n"
		"      --now               open pairing mode now; at a terminal, wait until it\n"
		"                          closes (Ctrl-C closes it)\n"
		"  -w, --window SECONDS    how long it stays open (default: the daemon's\n"
		"                          pairing-window, 120 s)\n"
		"      --classic           discoverable over classic too, for a device without BLE\n"
		"      --detach            return as soon as it is open (as without a terminal)\n"
		"      --stop              close it\n"
		"      --control PATH      the daemon's control socket\n"
		"      --list-buttons      show input devices and their keys, for button\n");
}

static void say_line(const char *line)
{
	if (!strncmp(line, "paired ", 7))
		fprintf(stderr, "pairing: paired with %s\n", line + 7);
	else if (!strncmp(line, "refused ", 8))
		fprintf(stderr, "pairing: %s tried to pair, but is paired here already: "
			"\"btconsole devices remove %s\" first, then pair\n", line + 8, line + 8);
	else if (!strncmp(line, "closed", 6))
		fprintf(stderr, "pairing: closed%s%s%s\n", line[6] ? " (" : "", line[6] ? line + 7 : "", line[6] ? ")" : "");
	else
		fprintf(stderr, "pairing: %s\n", line);
}

int pairing_main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "now", no_argument, NULL, 'N' },
		{ "window", required_argument, NULL, 'w' },
		{ "detach", no_argument, NULL, 'D' },
		{ "classic", no_argument, NULL, 'C' },
		{ "stop", no_argument, NULL, 'S' },
		{ "control", required_argument, NULL, 'X' },
		{ "list-buttons", no_argument, NULL, 'L' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	const char *control = NULL;
	int now = 0, stop = 0, detach = 0, classic = 0, c, fd, sfd, closed = 0;
	unsigned window = 0;
	char line[64], answer[256] = "";
	sigset_t sigs;

	while ((c = getopt_long(argc, argv, "w:h", opts, NULL)) != -1) {
		switch (c) {
		case 'N': now = 1; break;
		case 'w':
			window = strtoul(optarg, NULL, 10);
			if (window < 10 || window > 3600) {
				fprintf(stderr, "pairing: --window %s: 10 to 3600 seconds\n", optarg);
				return 2;
			}
			break;
		case 'D': detach = 1; break;
		case 'C': classic = 1; break;
		case 'S': stop = 1; break;
		case 'X': control = optarg; break;
		case 'L': return list_buttons();
		case 'h': pairing_usage(stdout); return 0;
		default: pairing_usage(stderr); return 2;
		}
	}
	if (now == stop || optind < argc || (stop && classic)) {
		pairing_usage(stderr);
		return 2;
	}
	if (stop)
		snprintf(line, sizeof(line), "pair stop\n");
	else if (window)
		snprintf(line, sizeof(line), "%s %u\n", classic ? "pair-classic" : "pair", window);
	else
		snprintf(line, sizeof(line), "%s\n", classic ? "pair-classic" : "pair");
	fd = control_request(control, line, answer, sizeof(answer));
	if (fd < 0) {
		fprintf(stderr, "btconsole pairing: %s\n", errno == ENOENT ? "btconsole serve isn't running" : answer);
		return 1;
	}
	if (control_read_line(fd, answer, sizeof(answer)) <= 0 || strncmp(answer, stop ? "closed" : "open", stop ? 6 : 4)) {
		/* "error pair: WHY": WHY is the news */
		const char *why = !strncmp(answer, "error pair: ", 12) ? answer + 12 : answer;

		fprintf(stderr, "btconsole pairing: %s\n", why[0] ? why : "no answer from btconsole serve");
		close(fd);
		return 1;
	}
	say_line(stop ? answer : "open: pair from the other device now");
	if (stop || detach || !isatty(STDIN_FILENO)) {
		close(fd);
		return 0;
	}

	/* at a terminal: until it closes; Ctrl-C closes it (closing the connection alone doesn't) */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGTERM);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	while (!closed) {
		struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = sfd, .events = POLLIN } };

		if (poll(p, 2, -1) < 0 && errno != EINTR)
			break;
		if (p[1].revents) {
			int s = control_request(control, "pair stop\n", answer, sizeof(answer));

			if (s >= 0 && control_read_line(s, answer, sizeof(answer)) > 0)
				say_line(answer);
			if (s >= 0)
				close(s);
			break;
		}
		if (p[0].revents) {
			if (control_read_line(fd, answer, sizeof(answer)) <= 0) {
				fprintf(stderr, "pairing: btconsole serve went away\n");
				break;
			}
			say_line(answer);
			closed = !strncmp(answer, "closed", 6) || !strncmp(answer, "paired ", 7);
		}
	}
	close(fd);
	return 0;
}
