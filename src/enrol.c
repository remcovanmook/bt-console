// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Enrolment passkey: a second gate after pairing.
 *
 * Pairing on a headless box is "just works", so anyone in range during pairing mode can pair.
 * With a passkey set, a paired device gets no login prompt until it has entered the passkey
 * once; it's then enrolled and goes straight to login from then on.
 *
 *   btconsole passkey set [--enrol-existing]   set it (asks twice); stores a SHA-512-crypt hash
 *   btconsole passkey clear                    turn enrolment off: every paired device gets in
 *   btconsole passkey status
 *
 * Files: /etc/btconsole/passkey (hash, 0600) and /var/lib/btconsole/enrolled
 * ("ADDRESS  date  name" lines).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "enrol.h"
#include "sha512crypt.h"

/* make SYSCONFDIR=... passes it, for the binary to look where make install puts the files */
#ifndef SYSCONFDIR
#define SYSCONFDIR	"/etc"
#endif
#ifndef CONF_DIR
#define CONF_DIR	SYSCONFDIR "/btconsole"
#endif
#ifndef STATE_DIR
#define STATE_DIR	"/var/lib/btconsole"
#endif
#define PASSKEY_FILE	CONF_DIR "/passkey"
#define ENROLLED_FILE	STATE_DIR "/enrolled"

#define MAX_TRIES	3
#define FAIL_DELAY	3	/* seconds after each wrong passkey */
#define PROMPT_TIMEOUT	60	/* seconds to type it */
/* $6$ at 200k rounds: about 0.2 s on a laptop, a second or so on a small ARM board. Checked once per device. */
#define HASH_ROUNDS	200000

/*
 * -1: there is no passkey file. Otherwise 0, with its first line in buf: a file that exists
 * but can't be read or doesn't hold a hash still means a passkey is set, and enrol_session()
 * refuses until it is set again. A mistake in it must not let anyone in.
 */
static int read_hash(char *buf, size_t len)
{
	FILE *f = fopen(PASSKEY_FILE, "re");
	char *nl;

	buf[0] = 0;
	if (!f)
		return errno == ENOENT ? -1 : 0;
	if (!fgets(buf, len, f))
		buf[0] = 0;
	fclose(f);
	nl = strchr(buf, '\n');
	if (nl)
		*nl = 0;
	return 0;
}

int enrol_required(void)
{
	char hash[512];

	return read_hash(hash, sizeof(hash)) == 0;
}

int enrol_check(const char *address)
{
	char line[512];
	int found = 0;
	FILE *f = fopen(ENROLLED_FILE, "re");

	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = !strncasecmp(line, address, 17) && (line[17] == ' ' || line[17] == '\t');
	fclose(f);
	return found;
}

int enrol_add(const char *address, const char *name)
{
	char date[32];
	time_t now = time(NULL);
	FILE *f;

	if (enrol_check(address))
		return 0;
	mkdir(STATE_DIR, 0700);
	{	/* root's own: created 0600, whatever the daemon's umask */
		int fd = open(ENROLLED_FILE, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);

		f = fd >= 0 ? fdopen(fd, "a") : NULL;
		if (!f && fd >= 0)
			close(fd);
	}
	if (!f)
		return -1;
	strftime(date, sizeof(date), "%Y-%m-%d", localtime(&now));
	fprintf(f, "%.17s  %s  %s\n", address, date, name ? name : "");
	return fclose(f);
}

int enrol_remove(const char *address)
{
	char line[512], tmp[] = ENROLLED_FILE ".XXXXXX";
	FILE *in = fopen(ENROLLED_FILE, "re"), *out;
	int fd, removed = 0;

	if (!in)
		return 0;
	fd = mkstemp(tmp);
	out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) {
		fclose(in);
		return -1;
	}
	while (fgets(line, sizeof(line), in)) {
		if (!strncasecmp(line, address, 17)) {
			removed = 1;
			continue;
		}
		fputs(line, out);
	}
	fclose(in);
	fchmod(fileno(out), 0600);
	if (fclose(out) != 0 || rename(tmp, ENROLLED_FILE) < 0) {
		unlink(tmp);
		return -1;
	}
	return removed;
}

/* ---- the prompt, on the RFCOMM socket, before any getty ---- */

static int sock_write(int sk, const char *s)
{
	size_t len = strlen(s);

	while (len) {
		ssize_t n = write(sk, s, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		s += n;
		len -= n;
	}
	return 0;
}

/* A line from the client, echoing '*'. -1 on disconnect or timeout. */
static int seen_input;	/* this process is one session */

static int read_line(int sk, char *buf, size_t len)
{
	size_t n = 0;
	time_t deadline = time(NULL) + PROMPT_TIMEOUT;

	for (;;) {
		struct pollfd p = { .fd = sk, .events = POLLIN };
		int left = (int)(deadline - time(NULL));
		char c;

		if (left <= 0 || poll(&p, 1, left * 1000) <= 0)
			return -1;
		if (read(sk, &c, 1) != 1)
			return -1;
		if (!seen_input++ && c == '\r')
			continue;	/* the client's wake-up CR on connecting (see session()) */
		if (c == '\r' || c == '\n') {
			buf[n] = 0;
			sock_write(sk, "\r\n");
			return 0;
		}
		if (c == 0x7f || c == 0x08) {
			if (n) {
				n--;
				sock_write(sk, "\b \b");
			}
		} else if (c == 0x03 || c == 0x04) {
			return -1;
		} else if (n + 1 < len && (unsigned char)c >= 0x20) {
			buf[n++] = c;
			sock_write(sk, "*");
		}
	}
}

int enrol_session(int sk, const char *peer)
{
	char hash[512], input[256];
	int tries, ok;

	if (read_hash(hash, sizeof(hash)) < 0)
		return 0;	/* no passkey: nothing to enrol */
	if (strncmp(hash, "$6$", 3)) {
		fprintf(stderr, "%s: refused: %s isn't a $6$ hash; set the passkey again with \"btconsole passkey set\"\n",
			peer, PASSKEY_FILE);
		sock_write(sk, "\r\nThis console's passkey needs to be set again.\r\n");
		return -1;
	}

	sock_write(sk, "\r\nThis device isn't enrolled on this console yet.\r\n");
	if (tries_wait("passkey", peer)) {
		/* counted over its sessions: a new connection isn't three new tries */
		fprintf(stderr, "%s: too many wrong passkeys: none is looked at for %ld s\n", peer, tries_wait("passkey", peer));
		sock_write(sk, "Too many wrong passkeys from this device: try again later.\r\n");
		sleep(1);
		return -1;
	}
	for (tries = 1; tries <= MAX_TRIES; tries++) {
		sock_write(sk, "btconsole passkey: ");
		if (read_line(sk, input, sizeof(input)) < 0) {
			fprintf(stderr, "%s: enrolment abandoned\n", peer);
			return -1;
		}
		if (!input[0]) {	/* just Enter (clients send one on connect): ask again */
			tries--;
			continue;
		}
		/* again, with one to check: another connection of the device may have used the tries up */
		if (tries_wait("passkey", peer)) {
			explicit_bzero(input, sizeof(input));
			fprintf(stderr, "%s: too many wrong passkeys meanwhile: this one isn't looked at\n", peer);
			sock_write(sk, "Too many wrong passkeys from this device: try again later.\r\n");
			return -1;
		}
		ok = sha512_crypt_check(input, hash) == 1;
		explicit_bzero(input, sizeof(input));
		if (ok) {
			tries_right("passkey", peer, "-");
			if (enrol_add(peer, NULL) < 0)
				fprintf(stderr, "%s: enrolled, but %s: %s\n", peer, ENROLLED_FILE, strerror(errno));
			else
				fprintf(stderr, "%s: enrolled\n", peer);
			sock_write(sk, "Enrolled.\r\n");
			return 0;
		}
		fprintf(stderr, "%s: wrong passkey (attempt %d of %d)\n", peer, tries, MAX_TRIES);
		/* before the delay: hanging up early doesn't save the count */
		if (tries_wrong("passkey", peer, "-") < 0)
			fprintf(stderr, "%s: the count of wrong passkeys can't be kept (%s): no limit on them\n", peer, strerror(errno));
		sleep(FAIL_DELAY);
		sock_write(sk, "Wrong passkey.\r\n");
		if (tries_wait("passkey", peer))
			break;
	}
	return -1;
}

/* ---- wrong secrets, by device (enrol.h) ---- */

#define TRIES_DIR	STATE_DIR "/tries"
#define TRIES_FREE	3
#define TRIES_WAIT	30
#define TRIES_WAIT_MAX	600
#define TRIES_FORGET	900

static void tries_path(char *out, size_t len, const char *kind, const char *peer)
{
	char addr[40];
	size_t i;

	/* an address, as the kernel wrote it, or "@" and a given key's name; nothing else gets into a file name */
	for (i = 0; i < sizeof(addr) - 1 && peer[i]; i++)
		addr[i] = isxdigit((unsigned char)peer[i]) || (peer[0] == '@' && (isalnum((unsigned char)peer[i]) || strchr("@._", peer[i]))) ?
			  peer[i] : '-';
	addr[i] = 0;
	snprintf(out, len, TRIES_DIR "/%s.%s", kind, addr);
}

struct tries {
	long wrong;
	long long last, until;
	int others;	/* the wrong ones were for more than one user */
	char user[33];	/* whom they were for; "-": nobody in particular */
};

static int tries_read(const char *path, struct tries *t)
{
	FILE *f = fopen(path, "re");
	long long now = time(NULL);
	int n;

	memset(t, 0, sizeof(*t));
	if (!f)
		return -1;
	n = fscanf(f, "%ld %lld %lld %d %32s", &t->wrong, &t->last, &t->until, &t->others, t->user);
	fclose(f);
	/*
	 * Not a record, an old one, or one from a clock that has since gone back (a board without one,
	 * started again): none of these counts. A wait written by a later clock would otherwise last
	 * until the clock caught up, and this console is for when little else works.
	 */
	if (n != 5 || t->wrong < 0 || now - t->last >= TRIES_FORGET || t->last > now + 60 ||
	    t->until > now + TRIES_WAIT_MAX) {
		unlink(path);
		memset(t, 0, sizeof(*t));
		return -1;
	}
	return 0;
}

/* One at a time through the count of a device: its sessions are processes of their own. -1: no lock. */
static int tries_lock(void)
{
	int fd;

	mkdir(STATE_DIR, 0700);
	mkdir(TRIES_DIR, 0700);
	fd = open(TRIES_DIR "/lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd >= 0 && flock(fd, LOCK_EX) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

long tries_wait(const char *kind, const char *peer)
{
	long long now = time(NULL);
	char path[160];
	struct tries t;

	tries_path(path, sizeof(path), kind, peer);
	if (tries_read(path, &t) < 0 || t.until <= now)
		return 0;
	return (long)(t.until - now);
}

int tries_wrong(const char *kind, const char *peer, const char *user)
{
	long long now = time(NULL);
	char path[160], tmp[176];
	long wait = TRIES_WAIT, i;
	struct tries t;
	int fd, lock = tries_lock(), rc = -1, e;
	FILE *f;

	tries_path(path, sizeof(path), kind, peer);
	tries_read(path, &t);
	if (!t.wrong)
		snprintf(t.user, sizeof(t.user), "%s", user && *user ? user : "-");
	else if (strcmp(t.user, user && *user ? user : "-"))
		t.others = 1;
	if (++t.wrong >= TRIES_FREE) {
		for (i = TRIES_FREE; i < t.wrong && wait < TRIES_WAIT_MAX; i++)
			wait *= 2;
		t.until = now + (wait > TRIES_WAIT_MAX ? TRIES_WAIT_MAX : wait);
	}
	snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
	unlink(tmp);	/* one a process of this number left, long ago */
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (f) {
		fprintf(f, "%ld %lld %lld %d %s\n", t.wrong, now, t.until, t.others, t.user);
		if (fclose(f) == 0 && rename(tmp, path) == 0)
			rc = 0;
	} else if (fd >= 0) {
		close(fd);
	}
	e = errno;
	if (rc < 0)
		unlink(tmp);
	if (lock >= 0)
		close(lock);
	errno = e;
	return rc;
}

void tries_right(const char *kind, const char *peer, const char *user)
{
	char path[160];
	struct tries t;
	int lock = tries_lock();

	tries_path(path, sizeof(path), kind, peer);
	/* the wrong ones were for this user, and for nobody else: then they are forgiven. Another
	 * user's right password doesn't buy more tries at this one's. */
	if (tries_read(path, &t) == 0 && !t.others && !strcmp(t.user, user && *user ? user : "-"))
		unlink(path);
	if (lock >= 0)
		close(lock);
}

/* ---- btconsole passkey ---- */

/* read_secret's terminal: put back if a signal ends or stops the program at the prompt */
static int secret_fd = -1;
static struct termios secret_tio, secret_noecho;

static void secret_restore(int sig)
{
	struct sigaction dfl = { .sa_handler = SIG_DFL };
	struct sigaction again = { .sa_handler = secret_restore, .sa_flags = SA_RESTART };
	sigset_t set;

	tcsetattr(secret_fd, TCSAFLUSH, &secret_tio);
	sigaction(sig, &dfl, NULL);
	sigemptyset(&set);
	sigaddset(&set, sig);
	sigprocmask(SIG_UNBLOCK, &set, NULL);
	raise(sig);		/* ends the program, or (^Z) stops it until fg */
	/* back after ^Z: echo off again for the rest of the passkey */
	sigaction(sig, &again, NULL);
	tcsetattr(secret_fd, TCSAFLUSH, &secret_noecho);
}

/* From the terminal without echo; without one, a line from stdin (for scripts). */
static int read_secret(const char *prompt, char *buf, size_t len)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP };
	struct sigaction sa = { .sa_handler = secret_restore, .sa_flags = SA_RESTART }, saved[5];
	struct termios old, noecho;
	size_t i;
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	char *nl;

	if (fd < 0) {
		if (!fgets(buf, len, stdin))
			buf[0] = 0;
	} else {
		FILE *in = fdopen(fd, "r+");

		if (!in) {
			close(fd);
			return -1;
		}
		fputs(prompt, in);
		fflush(in);
		tcgetattr(fd, &old);
		noecho = old;
		noecho.c_lflag &= ~ECHO;
		/* Ctrl-C (or ^Z, a hangup) at the prompt mustn't leave the terminal without echo */
		secret_fd = fd;
		secret_tio = old;
		secret_noecho = noecho;
		sigemptyset(&sa.sa_mask);
		for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
			sigaction(sigs[i], &sa, &saved[i]);
		tcsetattr(fd, TCSAFLUSH, &noecho);
		if (!fgets(buf, len, in))
			buf[0] = 0;
		tcsetattr(fd, TCSAFLUSH, &old);
		for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
			sigaction(sigs[i], &saved[i], NULL);
		secret_fd = -1;
		fputs("\n", in);
		fclose(in);
	}
	nl = strchr(buf, '\n');
	if (nl)
		*nl = 0;
	return 0;
}

static int passkey_set(int enrol_existing)
{
	char a[256], b[256], hash[SHA512_CRYPT_MAX], tmp[] = PASSKEY_FILE ".XXXXXX";
	int fd, r;

	if (read_secret("New btconsole passkey: ", a, sizeof(a)) < 0 ||
	    read_secret("Again: ", b, sizeof(b)) < 0)
		return 1;
	if (strcmp(a, b)) {
		fprintf(stderr, "btconsole: the two don't match\n");
		return 1;
	}
	if (strlen(a) < 8) {
		fprintf(stderr, "btconsole: use at least 8 characters; it's typed once per device\n");
		return 1;
	}
	r = sha512_crypt_new(a, HASH_ROUNDS, hash, sizeof(hash));
	explicit_bzero(a, sizeof(a));
	explicit_bzero(b, sizeof(b));
	if (r < 0) {
		fprintf(stderr, "btconsole: hashing the passkey: %s\n", strerror(errno));
		return 1;
	}
	mkdir(CONF_DIR, 0700);
	fd = mkstemp(tmp);
	if (fd < 0 || dprintf(fd, "%s\n", hash) < 0 || fchmod(fd, 0600) < 0 || close(fd) < 0 ||
	    rename(tmp, PASSKEY_FILE) < 0) {
		fprintf(stderr, "btconsole: writing %s: %s\n", PASSKEY_FILE, strerror(errno));
		unlink(tmp);
		return 1;
	}
	printf("passkey set: paired devices now enrol once with it before they get a login prompt\n");

	{
		char addrs[64][18], names[64][128];
		int n = bonded_devices ? bonded_devices(addrs, names, 64) : 0, i, todo = 0;

		for (i = 0; i < n; i++)
			todo += !enrol_check(addrs[i]);
		if (todo && !enrol_existing && isatty(STDIN_FILENO)) {
			char answer[16] = "";

			printf("These paired devices aren't enrolled:\n");
			for (i = 0; i < n; i++)
				if (!enrol_check(addrs[i]))
					printf("  %s  %s\n", addrs[i], names[i]);
			printf("Enrol them now, so they don't need the passkey? [y/N] ");
			fflush(stdout);
			enrol_existing = fgets(answer, sizeof(answer), stdin) && (answer[0] == 'y' || answer[0] == 'Y');
		}
		for (i = 0; enrol_existing && i < n; i++)
			if (!enrol_check(addrs[i]) && enrol_add(addrs[i], names[i]) == 0)
				printf("enrolled %s (%s)\n", names[i], addrs[i]);
	}
	return 0;
}

int passkey_main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";

	if (!strcmp(cmd, "set"))
		return passkey_set(argc > 2 && !strcmp(argv[2], "--enrol-existing"));
	if (!strcmp(cmd, "clear")) {
		if (unlink(PASSKEY_FILE) < 0 && errno != ENOENT) {
			perror(PASSKEY_FILE);
			return 1;
		}
		printf("passkey cleared: every paired device gets a login prompt (enrolments kept in %s)\n",
		       ENROLLED_FILE);
		return 0;
	}
	if (!strcmp(cmd, "status")) {
		char line[512];
		int n = 0;
		FILE *f;

		printf("passkey: %s\n", enrol_required() ? "set (" PASSKEY_FILE ")" : "not set: paired devices get in directly");
		f = fopen(ENROLLED_FILE, "re");
		while (f && fgets(line, sizeof(line), f))
			n++;
		if (f)
			fclose(f);
		printf("enrolled devices: %d (%s)\n", n, ENROLLED_FILE);
		return 0;
	}
	fprintf(stderr,
		"usage: btconsole passkey set [--enrol-existing]   set the enrolment passkey (asks twice)\n"
		"       btconsole passkey clear                    turn enrolment off\n"
		"       btconsole passkey status\n");
	return !strcmp(cmd, "-h") || !strcmp(cmd, "--help") ? 0 : 2;
}
