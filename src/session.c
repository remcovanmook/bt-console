// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * One console session: the session command (a getty) on a pseudo-terminal, relayed to a connected
 * stream socket: an RFCOMM or L2CAP channel socket, or one whose other end the daemon bridges to
 * the GATT service (gattd.c, bluez.c). See docs/DESIGN.md.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <linux/sockios.h>

#include "access.h"
#include "auth.h"
#include "forward.h"
#include "enrol.h"
#include "passwd.h"
#include "kmsg.h"
#include "link.h"
#include "session.h"
#include "term.h"
#include "util.h"

/*
 * The default session command: the first of these that's installed, so the same binary does the
 * usual thing on Debian-likes (util-linux agetty), OpenWrt (login.sh: a login or a root shell, as
 * system.@system[0].ttylogin says for its serial console), Alpine and other busybox systems.
 */
static const char *const default_commands[][6] = {
	{ "/sbin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/sbin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/bin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL },
	{ "/usr/libexec/login.sh", NULL },
	{ "/sbin/getty", "-i", "115200", "{pty}", "xterm-256color", NULL },
	{ "/bin/login", NULL },
};

char **default_command(void)
{
	size_t i;

	for (i = 0; i < sizeof(default_commands) / sizeof(default_commands[0]); i++)
		if (access(default_commands[i][0], X_OK) == 0)
			return (char **)default_commands[i];
	return NULL;
}

/*
 * Who the client is to the access list (access_who()), and to the count of wrong passwords: its address, or,
 * where its key is for any client and it can take any address, that key. This process is one session.
 */
static char acl_who[ACCESS_WHO], tries_who[40];
static int given_key;	/* its link's key was given to both sides: no enrolment passkey is asked */

/* ---- one console session: getty on a pty, relayed to the RFCOMM socket ---- */

static const char *const login_paths[] = { "/bin/login", "/usr/bin/login", "/sbin/login" };

static const char *find_login(void)
{
	size_t i;

	for (i = 0; i < sizeof(login_paths) / sizeof(login_paths[0]); i++)
		if (access(login_paths[i], X_OK) == 0)
			return login_paths[i];
	return NULL;
}

/*
 * How the session logs in, once the key login (key_login(), below) has had its say: as before (the
 * session command, or the name prompt of login_as()), or straight into login(1) as one user:
 * with its password, or with none (-f: a key, or nopasswd).
 */
enum login_how { LOGIN_AS_BEFORE, LOGIN_PASSWORD, LOGIN_NO_PASSWORD };

struct login_plan {
	enum login_how how;
	char user[33];
	int own;	/* LOGIN_PASSWORD: the password is checked here, not by login(1) (password_login()) */
};

/* The pty as a getty leaves it: login(1) and its password prompt read lines. */
static void cooked(void)
{
	struct termios t;

	if (tcgetattr(STDIN_FILENO, &t) == 0) {
		t.c_lflag |= ICANON | ECHO | ECHOE | ECHOK | ISIG;
		t.c_iflag |= ICRNL;
		t.c_oflag |= OPOST | ONLCR;
		tcsetattr(STDIN_FILENO, TCSANOW, &t);
	}
}

/*
 * login(1) gets TERM (-p keeps it) and a PATH, not the rest of the daemon's environment: -p would
 * hand that on to the user's shell.
 */
static void login_env(void)
{
	const char *t = getenv("TERM");
	char term[64];

	snprintf(term, sizeof(term), "%s", t && *t ? t : "xterm-256color");
	clearenv();
	setenv("TERM", term, 1);
	setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
}

/* A line from the terminal that isn't shown, as login(1) reads a password. 0, or -1 (hung up). */
static int read_hidden(const char *prompt, char *out, size_t len)
{
	struct termios t, quiet;
	int have = tcgetattr(STDIN_FILENO, &t) == 0, ok;

	printf("%s", prompt);
	fflush(stdout);
	if (have) {
		quiet = t;
		quiet.c_lflag &= ~(tcflag_t)ECHO;
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
	}
	ok = fgets(out, (int)len, stdin) != NULL;
	if (have)
		tcsetattr(STDIN_FILENO, TCSANOW, &t);
	printf("\n");
	fflush(stdout);
	if (!ok)
		return -1;
	out[strcspn(out, "\r\n")] = 0;
	return 0;
}

/*
 * NAME's password, asked and checked here, and then login(1) for a user who is logged in already
 * (-f), as after a key. Where the access list says who may log in, login(1) can't be left to ask:
 * after a wrong password it asks for a user name again, any name, and the list never hears of it.
 * So the name stays the one the list allowed. The check is the forwarding login's (passwd.c:
 * unix_chkpwd, or the shadow file); login -f still runs PAM's account and session rules. Wrong
 * ones are counted by device over its sessions (enrol.h). Doesn't return.
 */
static void __attribute__((noreturn)) password_login(const char *peer, const char *name, const char *login, int logfd)
{
	char pw[256], why[300];
	int tries, r;

	cooked();
	if (tries_wait("password", tries_who)) {
		dprintf(logfd, "%s: too many wrong passwords: none is looked at for %ld s\n", peer, tries_wait("password", tries_who));
		printf("\nToo many wrong passwords from this device: try again later.\n");
		fflush(stdout);
		sleep(1);
		_exit(0);
	}
	for (tries = 0; tries < 3; tries++) {
		if (read_hidden("Password: ", pw, sizeof(pw)) < 0)
			_exit(0);
		why[0] = 0;
		/* again, now that there is one to check: another session of the device may have used
		 * up the tries while this one sat at its prompt */
		if (tries_wait("password", tries_who)) {
			explicit_bzero(pw, sizeof(pw));
			dprintf(logfd, "%s: too many wrong passwords meanwhile: this one isn't looked at\n", peer);
			printf("Too many wrong passwords from this device: try again later.\n");
			fflush(stdout);
			sleep(1);
			_exit(0);
		}
		r = name ? passwd_check(name, pw, why, sizeof(why)) : 0;
		explicit_bzero(pw, sizeof(pw));
		if (r == 1) {
			tries_right("password", tries_who, name);
			dprintf(logfd, "%s: logged in as %s with the password\n", peer, name);
			login_env();
			execl(login, "login", "-p", "-f", name, (char *)NULL);
			dprintf(logfd, "exec %s: %s\n", login, strerror(errno));
			_exit(127);
		}
		if (name)
			dprintf(logfd, "%s: %s\n", peer, why[0] ? why : "the password check failed");
		if (r < 0) {
			printf("\nPasswords can't be checked on this console.\n");
			fflush(stdout);
			sleep(1);
			_exit(0);
		}
		/* before the delay: hanging up early doesn't save the count */
		if (tries_wrong("password", tries_who, name ? name : "-") < 0)
			dprintf(logfd, "%s: the count of wrong passwords can't be kept (%s): no limit on them\n", peer, strerror(errno));
		sleep(3);
		printf("Login incorrect\n");
		fflush(stdout);
		if (tries_wait("password", tries_who))
			break;	/* a name that isn't allowed goes round as an allowed one does: three prompts */
	}
	_exit(0);
}

/* login(1) for one user, as LP says: doesn't return. */
static void __attribute__((noreturn)) login_plan_exec(const struct login_plan *lp, const char *peer, const char *login,
						      int logfd)
{
	if (lp->how == LOGIN_PASSWORD && lp->own)
		password_login(peer, lp->user, login, logfd);
	cooked();
	login_env();
	if (lp->how == LOGIN_NO_PASSWORD)
		execl(login, "login", "-p", "-f", lp->user, (char *)NULL);
	else
		execl(login, "login", "-p", lp->user, (char *)NULL);
	dprintf(logfd, "exec %s: %s\n", login, strerror(errno));
	_exit(127);
}

/*
 * An access list line with user names (access.c): ask the name here, as a getty would, and hand
 * only an allowed one to login(1), which asks the password. A name that isn't allowed gets the
 * same "Login incorrect" as a wrong password; the log says which it was. LOGFD: the server's log.
 */
static void login_as(const struct access_rule *r, const char *peer, const struct link_info *li, const char *login,
		     int logfd)
{
	char host[256] = "", name[128];
	struct access_rule ur;

	cooked();
	gethostname(host, sizeof(host) - 1);
	if (r->forced[0] && r->nlines <= 1) {
		snprintf(name, sizeof(name), "%s", r->forced);
		ur = *r;
		if (ur.key) {
			dprintf(logfd, "%s: user %s logs in with a key only, and gave none (access list line %d)\n",
				peer, name, ur.line);
			printf("\nThis user logs in with a key only.\n");
			fflush(stdout);
			sleep(1);
			_exit(0);
		}
	} else {
		for (;;) {
			char *nl;

			printf("\n%s login: ", host);
			fflush(stdout);
			if (!fgets(name, sizeof(name), stdin))
				_exit(0);
			nl = strchr(name, '\n');
			if (nl)
				*nl = 0;
			if (!name[0])
				continue;	/* Enter on its own: ask again, as a getty does */
			/*
			 * The name's own line: the device may have one per user (access.c), and that
			 * line's sc and mitm count for this name, as for a key or a named user.
			 */
			if (!access_valid_user(name))
				dprintf(logfd, "%s: not a user name: refused\n", peer);
			else if (access_console(ACCESS_FILE, acl_who, name, li, &ur) <= 0)
				dprintf(logfd, "%s: user %s: %s\n", peer, name, ur.why);
			else if (!ur.key && !ur.command[0])
				break;
			else
				dprintf(logfd, "%s: user %s %s (access list line %d)\n", peer, name,
					ur.key ? "logs in with a key only" : "has a line that runs a command", ur.line);
			/* a name that doesn't get in is asked a password all the same, and told what a wrong
			 * one is told: which names the list allows isn't for the prompt to give away */
			password_login(peer, NULL, login, logfd);
		}
	}
	login_env();
	if (ur.nopasswd) {
		/* the access list vouches for this device: no password (login -f, as a getty's autologin) */
		dprintf(logfd, "%s: logged in as %s without a password (access list line %d)\n", peer, name, ur.line);
		execl(login, "login", "-p", "-f", name, (char *)NULL);
	} else {
		dprintf(logfd, "%s: login as %s\n", peer, name);
		password_login(peer, name, login, logfd);
	}
	dprintf(logfd, "exec %s: %s\n", login, strerror(errno));
	_exit(127);
}

static void exec_command(char **command, const char *pty_path, const struct access_rule *users,
			 const struct login_plan *lp, const char *peer, const struct link_info *li)
{
	const char *pty_name = pty_path + strlen("/dev/");
	char *argv[64];
	sigset_t none;
	int i, logfd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);

	for (i = 0; command[i] && i < 63; i++)
		argv[i] = strcmp(command[i], "{pty}") ? command[i] : (char *)pty_name;
	argv[i] = NULL;

	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGPIPE, SIG_DFL);
	setsid();
	/* for commands that don't set it themselves, as a getty does (login.sh, a shell) */
	setenv("TERM", "xterm-256color", 0);
	/*
	 * Give the command the pty as its controlling terminal and stdio, so any command works
	 * (a shell, picocom on a UART, ...). A getty given {pty} opens it again itself.
	 */
	i = open(pty_path, O_RDWR);
	if (i >= 0) {
		ioctl(i, TIOCSCTTY, 0);
		dup2(i, STDIN_FILENO);
		dup2(i, STDOUT_FILENO);
		dup2(i, STDERR_FILENO);
		if (i > STDERR_FILENO)
			close(i);
	}
	if (lp->how != LOGIN_AS_BEFORE)
		login_plan_exec(lp, peer, find_login(), logfd);
	if (users)
		login_as(users, peer, li, find_login(), logfd);
	execv(argv[0], argv);
	logmsg("exec %s: %s", argv[0], strerror(errno));
	_exit(127);
}

/* ---- terminal size (see term.h) ---- */

int winsize_enabled = 1;

/*
 * --idle-timeout: a session with no input from the client for this long is logged out, with a
 * warning a minute before. Input, not output: a forgotten "top" or "tail -f" mustn't keep a
 * logged-in console open for good. 0: off.
 */
long long idle_ms;
#define IDLE_WARN_MS	60000

/*
 * --first-input-timeout: a connection that hasn't sent a key this long after connecting is
 * dropped, without a warning; nobody is there to read one. The client's wake-up CR and its
 * terminal-size replies don't count. 0: off.
 */
long long first_input_ms = 30000;

#define WINSIZE_QUERY	"\033[18t" "\0337\033[999;999H\033[6n\0338" "\033[?2048h"
#define PROBE_MS	3000	/* how long a reply to the start-up query counts as one */

struct sess {
	int master;
	const char *peer;
	int probing, got_report, app_2048, reenable;
	unsigned short rows, cols;
};

static void set_size(struct sess *s, int rows, int cols, int ypx, int xpx, const char *how)
{
	struct winsize ws = { .ws_row = rows, .ws_col = cols, .ws_xpixel = xpx, .ws_ypixel = ypx };

	if (rows < 2 || cols < 2 || rows > 9999 || cols > 9999)
		return;
	if (rows == s->rows && cols == s->cols)
		return;
	if (!s->rows)
		logmsg("%s: terminal %dx%d (%s)", s->peer, cols, rows, how);
	s->rows = rows;
	s->cols = cols;
	ioctl(s->master, TIOCSWINSZ, &ws);	/* the kernel sends SIGWINCH to the foreground */
}

/* Sequences from the client: size reports are taken out (unless a program asked for them). */
static int input_csi(void *ud, const struct csi *c)
{
	struct sess *s = ud;

	if (c->priv || c->inter)
		return 0;
	if (c->final == 't' && c->nparam >= 3 && c->param[0] == 8) {		/* reply to CSI 18 t */
		set_size(s, c->param[1], c->param[2], 0, 0, "size report");
		if (s->probing && !s->got_report) {
			s->got_report = 1;
			return 1;
		}
		return 0;	/* a program in the session asked */
	}
	if (c->final == 't' && c->nparam >= 3 && c->param[0] == 48) {		/* mode 2048 */
		set_size(s, c->param[1], c->param[2], c->nparam > 3 ? c->param[3] : 0,
			 c->nparam > 4 ? c->param[4] : 0, "resize report");
		return !s->app_2048;
	}
	if (c->final == 'R' && c->nparam == 2 && s->probing) {			/* our cursor query */
		if (!s->got_report)
			set_size(s, c->param[0], c->param[1], 0, 0, "cursor position");
		s->probing = 0;
		return 1;
	}
	return 0;
}

/* Sequences from the session: notice a program switching mode 2048 itself. */
static int output_csi(void *ud, const struct csi *c)
{
	struct sess *s = ud;

	if (c->priv == '?' && (c->final == 'h' || c->final == 'l') && csi_has_param(c, 2048)) {
		s->app_2048 = c->final == 'h';
		s->reenable = c->final == 'l';	/* we still want the reports */
	}
	return 0;
}

/*
 * "btconsole ping": a client that sends PING_MARKER first gets one pong line and no session.
 * Every client sends its first byte (a CR) as soon as it connects, so waiting for that byte costs
 * them nothing; only something that sends nothing waits PING_WAIT_MS before its login prompt.
 * A Mac's first bytes over RFCOMM come 180 to 340 ms after the channel is ours (IOBluetooth says
 * late that it is open); at 300 ms about one connection in three was taken for a terminal that
 * sends nothing: a ping got a session and no pong, and a key login its user's password prompt.
 * What isn't a ping is handed back in PRE for the session to use as its first input. (Not
 * MSG_PEEK: after a peek on RFCOMM, a read can block for good once the client hangs up.)
 * KMSG_REPLAY_MARKER in front is taken out, and sets *REPLAY.
 *
 * A client that logs in with a key starts with its "auth" message (auth.h) instead; that is kept in
 * AUTH for after the access list, and what came after it, up to and with the wake-up CR, dropped.
 */
#define PING_WAIT_MS	1000
#define AUTH_WAIT_MS	2000	/* for the rest of an auth message once it has begun (LE: in pieces) */
#define AUTH_MSG_MAX	1024
#define AUTH_MSGS_MAX	32	/* a login's messages: six keys, their answers, a token; not a stream of them */
#define FIRST_BYTES_MAX_MS	10000	/* and no longer than this in all, however the bytes trickle in */

static const char marker[] = PING_MARKER, replay_marker[] = KMSG_REPLAY_MARKER;
#define MLEN	(sizeof(marker) - 1)
#define RLEN	(sizeof(replay_marker) - 1)

static const char auth_osc[] = AUTH_OSC;
#define ALEN	(sizeof(auth_osc) - 1)

/* 1: a ping, 2: the replay marker, 3: an auth message (to its BEL), 0: can't tell yet, -1: none of them */
static int classify(const char *b, size_t n)
{
	if (n >= ALEN && !memcmp(b, auth_osc, ALEN))
		return memchr(b, '\a', n) ? 3 : 0;
	if (n < ALEN && !memcmp(b, auth_osc, n))
		return 0;
	if (n >= RLEN && !memcmp(b, replay_marker, RLEN))
		return 2;
	if (n >= MLEN && !memcmp(b, marker, MLEN))
		return 1;
	if ((n < RLEN && !memcmp(b, replay_marker, n)) || (n < MLEN && !memcmp(b, marker, n)))
		return 0;
	return -1;
}

static int ping_check(int sk, const char *peer, const char *link, int sessions, char *pre, size_t prelen, ssize_t *npre,
		      int *replay, char *auth, size_t authlen)
{
	char host[256] = "?", msg[512];
	struct access_rule refused;
	long long end = now_ms() + PING_WAIT_MS, last = now_ms() + FIRST_BYTES_MAX_MS;
	struct sysinfo si;
	size_t have = 0;
	int len, c, scrubbed = 0;

	*npre = 0;
	auth[0] = 0;
	for (;;) {
		struct pollfd p = { .fd = sk, .events = POLLIN };
		long long left = end - now_ms();
		ssize_t n;

		if (left <= 0 || poll(&p, 1, left) <= 0)
			break;
		if (have == prelen) {
			have = 0;	/* a full buffer that's still an auth message: not one of ours */
			continue;
		}
		n = recv(sk, pre + have, prelen - have, MSG_DONTWAIT);
		if (n == 0)
			break;			/* gone: the session's own read sees that */
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			break;
		}
		have += n;
		while ((c = classify(pre, have)) >= 2) {
			if (c == 2) {
				memmove(pre, pre + RLEN, have - RLEN);
				have -= RLEN;
				*replay = 1;
			} else {
				size_t m = (char *)memchr(pre, '\a', have) - pre;

				snprintf(auth, authlen, "%.*s", (int)(m - ALEN), pre + ALEN);
				memmove(pre, pre + m + 1, have - m - 1);
				have -= m + 1;
			}
		}
		if (c == 0 && have >= ALEN && end - now_ms() < AUTH_WAIT_MS)
			end = now_ms() + AUTH_WAIT_MS;	/* an auth message on its way */
		if (end > last)
			end = last;	/* a byte now and then doesn't keep a session waiting, and its slot taken */
		if (c == 1)
			goto pong;
		if (c < 0 && auth[0]) {
			char *cr = memchr(pre, '\r', have);

			if (!cr)
				continue;	/* the wake-up CR: the rest is dropped up to it */
			memmove(pre, cr + 1, have - (cr + 1 - pre));
			have -= cr + 1 - pre;
			scrubbed = 1;
			break;
		}
		if (c < 0)
			break;			/* not a ping */
	}
	if (auth[0] && !scrubbed)
		have = 0;	/* no wake-up CR (--no-cr), or not yet: what came after the message goes too */
	*npre = have;
	return 0;

pong:
	gethostname(host, sizeof(host) - 1);
	if (enrol_required() && !given_key && !enrol_check(peer)) {
		/* paired, but hasn't entered the enrolment passkey: no more than its name */
		len = snprintf(msg, sizeof(msg), "\r\nbtconsole-pong host=%s enrolled=no %s\r\n", host, link ? link : "");
	} else if (!access_lookup(ACCESS_FILE, acl_who, NULL, &refused) && !refused.noconsole) {
		/* nor a device the access list refuses or doesn't have, or when the list can't be read */
		len = snprintf(msg, sizeof(msg), "\r\nbtconsole-pong host=%s access=no %s\r\n", host, link ? link : "");
	} else {
		if (sysinfo(&si) < 0)
			si.uptime = -1;
		len = snprintf(msg, sizeof(msg), "\r\nbtconsole-pong host=%s version=%s uptime=%lld sessions=%d %s\r\n",
			       host, VERSION, (long long)si.uptime, sessions, link ? link : "");
	}
	write_all(sk, msg, len);
	logmsg("%s: ping", peer);
	/*
	 * Let the client hang up first: closing straight after the write can overtake the data
	 * (IOBluetooth on macOS reports the close and drops what was still on its way).
	 */
	{
		struct pollfd p = { .fd = sk, .events = POLLIN };
		long long until = now_ms() + 2000;
		char junk[64];

		while (now_ms() < until && poll(&p, 1, (int)(until - now_ms())) > 0) {
			ssize_t n = recv(sk, junk, sizeof(junk), MSG_DONTWAIT);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR) ||
			    (n < 0 && (p.revents & (POLLHUP | POLLERR))))
				break;
		}
	}
	return 1;
}

/* Refused: say so to the client (MSG), say why in the log (WHY), and end. */
static void __attribute__((noreturn)) deny(int sk, const char *peer, const char *why, const char *msg)
{
	char line[200];
	int len = snprintf(line, sizeof(line), "\r\n[%s] %s\r\n", prog, msg);

	logmsg("%s: refused: %s", peer, why);
	write_all(sk, line, len);
	sleep(1);		/* let it arrive before the link goes */
	shutdown(sk, SHUT_RDWR);
	_exit(0);
}

/* ---- logging in with a key (auth.c) ---- */

int pubkey_enabled = 1;

#define AUTH_NEXT_MS	10000	/* for the client's next key, after a "no" */

static void auth_send(int sk, const char *msg)
{
	char b[300];
	int n = snprintf(b, sizeof(b), AUTH_OSC "%s\a", msg);

	write_all(sk, b, n);
}

/*
 * The client's next auth message into MSG, by DEADLINE (ms): 1; 0: none came; -1: it's gone.
 * Whatever else comes meanwhile is dropped: keys typed ahead of the login.
 */
static int auth_read(int sk, char *msg, size_t len, long long deadline)
{
	static char buf[AUTH_MSG_MAX + 64];
	static size_t have;

	for (;;) {
		char *esc = memchr(buf, 0x1b, have), *bel;
		struct pollfd p = { .fd = sk, .events = POLLIN };
		long long left;
		ssize_t n;

		while (esc && (size_t)(buf + have - esc) >= ALEN && memcmp(esc, auth_osc, ALEN))
			esc = memchr(esc + 1, 0x1b, buf + have - esc - 1);
		if (!esc || ((size_t)(buf + have - esc) < ALEN && memcmp(esc, auth_osc, buf + have - esc))) {
			have = 0;	/* nothing of ours here */
		} else {
			memmove(buf, esc, buf + have - esc);
			have -= esc - buf;
			bel = memchr(buf, '\a', have);
			if (bel) {
				snprintf(msg, len, "%.*s", (int)(bel - buf - ALEN), buf + ALEN);
				memmove(buf, bel + 1, buf + have - bel - 1);
				have -= bel + 1 - buf;
				return 1;
			}
			if (have == sizeof(buf))
				have = 0;	/* too long to be ours */
		}
		left = deadline - now_ms();
		if (left <= 0 || poll(&p, 1, left) <= 0)
			return 0;
		n = recv(sk, buf + have, sizeof(buf) - have, MSG_DONTWAIT);
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
			return -1;
		if (n > 0)
			have += n;
	}
}

/*
 * The client's key login (auth.h), FIRST its first message: the keys it offers, one by one; a
 * challenge for one that would log in, "no" for the others. Ends with LP set, or as before
 * (LOGIN_AS_BEFORE): no key worked and the client named no user, so the name is asked as it was.
 * KEYS 0 (--no-pubkey): "off", and only the user name counts.
 */
static void key_login(int sk, const char *peer, const char *box, const char *first, const struct link_info *li, int keys,
		      struct login_plan *lp)
{
	struct access_rule ur;
	struct auth a;
	char msg[AUTH_MSG_MAX], why[400], reply[200], desc[120], via[40] = "";
	int r, ok, got, fwd, msgs = 0;

	memset(&a, 0, sizeof(a));
	lp->how = LOGIN_AS_BEFORE;
	/* forward=1: the client's forwards log in beside this console (their login counts here) */
	fwd = auth_field(first, "forward", reply, sizeof(reply)) && !strcmp(reply, "1");
	r = auth_offer(&a, first, why, sizeof(why));
	if (r < 0) {
		logmsg("%s: key login: %s", peer, why);
		auth_send(sk, "off");
		return;
	}
	if (!keys) {
		auth_send(sk, "off");
		r = 0;
	}
	while (r == 1) {
		ok = access_console(ACCESS_FILE, acl_who, a.user, li, &ur) > 0;
		if (!ok)
			snprintf(why, sizeof(why), "%s", ur.why);
		else if (ur.command[0] && !(ok = 0))
			snprintf(why, sizeof(why), "access list line %d runs a command", ur.line);
		if (ok)
			ok = auth_key_allowed(&a, why, sizeof(why));
		auth_describe(&a, desc, sizeof(desc));
		if (ok) {
			auth_challenge(&a, box, reply, sizeof(reply));
			auth_send(sk, reply);
		} else {
			logmsg("%s: %s for %s won't do: %s", peer, desc, a.user, why);
			auth_send(sk, "no");
		}
		for (;;) {
			got = auth_read(sk, msg, sizeof(msg), now_ms() + (a.challenged ? AUTH_SIG_MS : AUTH_NEXT_MS));
			if (got < 0) {
				shutdown(sk, SHUT_RDWR);
				_exit(0);
			}
			if (got == 0) {
				logmsg("%s: key login: no answer from the client%s", peer, a.challenged ? " to the challenge" : "");
				goto fallback;
			}
			if (++msgs > AUTH_MSGS_MAX) {
				logmsg("%s: key login: more messages than a login takes: closed", peer);
				shutdown(sk, SHUT_RDWR);
				_exit(0);
			}
			if (auth_field(msg, "via", via, sizeof(via)))
				continue;	/* its forwards' token, early: it counts once the keys are through */
			if (strncmp(msg, "sig=", 4))
				break;	/* the next key, or none */
			if (auth_check(&a, "console", box, msg + 4, why, sizeof(why))) {
				logmsg("%s: logged in as %s with %s (%s; access list line %d)", peer, a.user, desc, a.where, ur.line);
				auth_send(sk, "ok");
				lp->how = LOGIN_NO_PASSWORD;
				snprintf(lp->user, sizeof(lp->user), "%s", a.user);
				return;
			}
			logmsg("%s: %s for %s: %s", peer, desc, a.user, why);
			auth_send(sk, "no");
		}
		if (!strcmp(msg, "none"))
			break;
		r = auth_offer(&a, msg, why, sizeof(why));
		if (r < 0) {
			logmsg("%s: key login: %s", peer, why);
			break;
		}
	}
fallback:
	/*
	 * The client's forwarding channel logged in as this user (or is logging in, its password
	 * being asked now, beside this console): that login counts here too, as ssh's shared
	 * connections do, so the password isn't asked twice. Which console is that client's, the
	 * token says that its channel was given ("auth via=TOKEN"): the device's address would let
	 * in anyone on a computer with several users. A client from before 0.7.2 has no token, and
	 * logs in here as if it forwarded nothing.
	 */
	if (a.user[0] && access_console(ACCESS_FILE, acl_who, a.user, li, &ur) > 0 && !ur.command[0]) {
		long long start = now_ms(), token_since = 0;

		for (;;) {
			int st = forward_login_state(peer, a.user);
			long long now = now_ms();

			if (st == FWD_IN || st == FWD_REFUSED || (st == FWD_NONE && now - start >= (fwd ? FORWARD_EXPECT_MS : 0)))
				break;		/* none, one that was refused, or one that has no token for us */
			if (st == FWD_TOKEN && !token_since)
				token_since = now;
			if ((token_since && now - token_since >= FORWARD_TOKEN_MS) || now - start >= FORWARD_LOGIN_WAIT_MS)
				break;		/* logged in, and this console isn't its client's */
			if (!via[0]) {
				got = auth_read(sk, msg, sizeof(msg), now + 300);
				if (got < 0) {
					shutdown(sk, SHUT_RDWR);
					_exit(0);
				}
				if (got == 0 || !auth_field(msg, "via", via, sizeof(via)))
					continue;
			}
			if (st != FWD_TOKEN) {	/* early: its channel is still logging in */
				usleep(200 * 1000);
				continue;
			}
			if (forward_token_use(peer, a.user, via)) {
				logmsg("%s: logged in as %s: its forwarding channel did (access list line %d)", peer, a.user, ur.line);
				auth_send(sk, "ok via=forward");
				lp->how = LOGIN_NO_PASSWORD;
				snprintf(lp->user, sizeof(lp->user), "%s", a.user);
				return;
			}
			logmsg("%s: a token for %s's console that no forwarding channel of the device gave", peer, a.user);
			break;
		}
	}
	if (!a.explicit)
		return;		/* no user named: the name prompt, as before */
	ok = access_console(ACCESS_FILE, acl_who, a.user, li, &ur);
	if (ok <= 0)
		deny(sk, peer, ur.why, ok ? "This console needs a better pairing from this device." : "Login incorrect.");
	if (ur.key) {
		snprintf(why, sizeof(why), "user %s logs in with a key only (access list line %d), and no key of the client's did",
			 a.user, ur.line);
		deny(sk, peer, why, "This user logs in with a key only.");
	}
	if (ur.command[0])
		return;		/* the line's command decides */
	snprintf(lp->user, sizeof(lp->user), "%s", a.user);
	if (ur.nopasswd) {
		logmsg("%s: logged in as %s without a password (access list line %d)", peer, a.user, ur.line);
		lp->how = LOGIN_NO_PASSWORD;
	} else {
		logmsg("%s: login as %s", peer, a.user);
		lp->how = LOGIN_PASSWORD;
		/* where the list says who logs in (names, or lines beside this one), the name is held here */
		lp->own = ur.prompt || ur.nlines > 1;
	}
}

/* command= from the access list: split at spaces (no quoting), in place. */
static void split_command(char *s, char **argv, int max)
{
	int n = 0;
	char *save = NULL, *w;

	for (w = strtok_r(s, " \t", &save); w && n < max - 1; w = strtok_r(NULL, " \t", &save))
		argv[n++] = w;
	argv[n] = NULL;
}

/* ---- serve --kmsg: kernel log lines between the session's output (kmsg.h) ---- */

/*
 * Bytes written to the link that haven't gone out yet, above which kmsg lines wait (and, with the
 * queue full, are dropped): the session's own output mustn't queue up behind the kernel log.
 */
#define KMSG_BACKLOG	4096
#define KMSG_RETRY_MS	50	/* how soon to look again while lines wait */
#define KMSG_UNSAFE_MS	200	/* how long a line waits for the output to end a sequence */

/*
 * A Bluetooth LE credit-based channel (the client's L2CAP channel) refuses any one write longer
 * than the far end's MTU with EMSGSIZE, stream socket or not: everything to the link goes in
 * pieces no longer than that.
 */
#ifndef SOL_BLUETOOTH
#define SOL_BLUETOOTH	274
#endif
#ifndef BT_SNDMTU
#define BT_SNDMTU	12
#endif

struct out {
	int sk, family;
	size_t mtu;		/* longest single write the link takes; 0: no limit */
	const char *peer;
	int send_failed;	/* logged once */
	struct kmsg *km;	/* NULL: no --kmsg */
	int col0;		/* the last byte out ended a line */
	struct esc_track esc;	/* inside an escape sequence ... */
	int utf8;		/* ... or a UTF-8 character: no line goes in there */
	long long last_ms;		/* the session's last output */
	int dead;		/* the link takes nothing more: said once, and nothing more is tried */
};

static int sess_sfd = -1;	/* the session loop's signalfd: a write that waits looks at it too */

static long long link_backlog(const struct out *o)
{
	int v, sndbuf;
	socklen_t l = sizeof(sndbuf);

	if (ioctl(o->sk, SIOCOUTQ, &v) < 0)
		return 0;
	if (o->family != AF_BLUETOOTH)
		return v;	/* AF_UNIX (the BLE bridge): bytes the other end hasn't read */
	/* Bluetooth sockets answer with the room left in the send buffer */
	if (getsockopt(o->sk, SOL_SOCKET, SO_SNDBUF, &sndbuf, &l) < 0)
		return 0;
	return sndbuf - v > 0 ? sndbuf - v : 0;
}

static void track(struct out *o, const uint8_t *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (esc_track(&o->esc, b[i]))
			continue;
		if (o->utf8 && (b[i] & 0xc0) == 0x80)
			o->utf8--;
		else
			o->utf8 = b[i] >= 0xf0 ? 3 : b[i] >= 0xe0 ? 2 : b[i] >= 0xc0 ? 1 : 0;
	}
	if (n)
		o->col0 = b[n - 1] == '\n';
}

#define LINK_STALL_MS	30000

/* Write all of BUF in pieces the link takes, waiting for room (but see below). */
static int link_write(const struct out *o, const void *buf, size_t n)
{
	const char *p = buf;

	long long stalled = 0;	/* when the wait for room began; 0: not waiting */

	if (o->dead)
		return -1;
	while (n) {
		size_t len = o->mtu && n > o->mtu ? o->mtu : n;
		ssize_t w = send(o->sk, p, len, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (w < 0 && errno == ENOTSOCK)
			w = write(o->sk, p, len);
		if (w > 0) {
			p += w;
			n -= (size_t)w;
			stalled = 0;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
			goto dead;
		/*
		 * No room: the client isn't reading as fast as the session writes. Wait for it, but not
		 * for good: a client that takes nothing for LINK_STALL_MS has a session nobody is at,
		 * which neither the idle timeout nor a signal would reach from in here. A signal waits
		 * that long at most (the command ending is one too, with its last output still to go:
		 * so it doesn't end the wait).
		 */
		{
			struct pollfd q = { .fd = o->sk, .events = POLLOUT };
			int r;

			if (!stalled)
				stalled = now_ms();	/* since when nothing has gone out */
			r = poll(&q, 1, 250);
			if (r < 0 && errno != EINTR)
				goto dead;
			if (r > 0 && (q.revents & (POLLERR | POLLHUP | POLLNVAL))) {
				errno = ECONNRESET;
				goto dead;
			}
			if (r > 0)
				usleep(10 * 1000);	/* "room" and then none after all (some links say so): not a spin */
			if (now_ms() - stalled >= LINK_STALL_MS) {
				logmsg("%s: the client has taken no output for %d s: hung up", o->peer, LINK_STALL_MS / 1000);
				errno = ETIMEDOUT;
				goto dead;
			}
		}
	}
	return 0;
dead:
	((struct out *)o)->dead = 1;
	return -1;
}

/* Finish a kmsg line that was half sent: the session's output can't go in the middle of it. */
static int kmsg_finish_line(struct out *o)
{
	struct kmsg *k = o->km;
	const char *start, *nl;
	size_t n;

	if (!k || !kmsg_mid_line(k))
		return 0;
	start = k->q + k->off;
	nl = memchr(start, '\n', kmsg_pending(k));
	n = nl ? (size_t)(nl - start) + 1 : kmsg_pending(k);
	if (link_write(o, start, n) < 0)
		return -1;
	kmsg_sent(k, n);
	o->col0 = 1;
	return 0;
}

/* The session's output (or our own messages) to the link. */
static int out_write(struct out *o, const void *buf, size_t n)
{
	if (kmsg_finish_line(o) < 0 || link_write(o, buf, n) < 0)
		return -1;
	track(o, buf, n);
	o->last_ms = now_ms();
	return 0;
}

/* Send what kmsg lines the link has room for, without waiting. 1: some are still waiting. */
static int kmsg_flush(struct out *o)
{
	struct kmsg *k = o->km;
	ssize_t n;

	if (!k || !kmsg_pending(k))
		return 0;
	if ((o->esc.state || o->utf8) && now_ms() - o->last_ms < KMSG_UNSAFE_MS)
		return 1;	/* mid-sequence: let the session finish it */
	if (link_backlog(o) >= KMSG_BACKLOG)
		return 1;
	if (!kmsg_mid_line(k) && !o->col0) {
		/*
		 * The session's output is mid-line (a prompt, say): ours starts on a line of its own.
		 * The CRLF goes in the same send as the line, so that nothing is sent when the link
		 * can't take the line now.
		 */
		char buf[2 + 1024];
		size_t len = sizeof(buf) - 2;

		if (o->mtu && len > o->mtu - 2)
			len = o->mtu > 2 ? o->mtu - 2 : 0;
		if (len > kmsg_pending(k))
			len = kmsg_pending(k);

		memcpy(buf, "\r\n", 2);
		memcpy(buf + 2, k->q + k->off, len);
		n = send(o->sk, buf, len + 2, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n == 1 && link_write(o, "\n", 1) < 0)
			return 0;
		if (n > 0) {
			o->col0 = 1;
			if (n > 2)
				kmsg_sent(k, n - 2);
		}
	} else {
		size_t len = kmsg_pending(k);

		if (o->mtu && len > o->mtu)
			len = o->mtu;
		n = send(o->sk, k->q + k->off, len, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n > 0)
			kmsg_sent(k, n);
	}
	if (n > 0) {
		o->esc.state = 0;
		o->utf8 = 0;
		if (!kmsg_mid_line(k))
			o->col0 = 1;
	} else if (errno != EAGAIN && errno != EINTR && !o->send_failed) {
		o->send_failed = 1;
		logmsg("%s: kernel log: send: %s", o->peer, strerror(errno));
	}
	return kmsg_pending(k) > 0;
}

void session(int sk, const char *peer, const char *box, const char *link, char **command, int sessions)
{
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	struct csi_scan in_scan = { .hold = 1 }, out_scan = { .hold = 0 };
	struct sess st = { .peer = peer };
	char buf[4096], pts[64], pre[AUTH_MSG_MAX + 64], auth[AUTH_MSG_MAX];
	struct login_plan lp = { LOGIN_AS_BEFORE, "", 0 };
	struct link_info li = LINK_UNKNOWN;
	struct access_rule rule;
	int named = 0;
	const struct access_rule *users = NULL;
	static char *own_argv[64];
	ssize_t npre = 0;
	uint8_t fbuf[sizeof(buf) + CSI_SCAN_SLACK];
	/*
	 * The client's input, on its way to the pty: written as the pty takes it, never waited on (a
	 * program that stops reading must not stop the session from being hung up). The client is
	 * read while a read's worth fits.
	 */
	static uint8_t inq[64 * 1024];
	size_t inq_len = 0;
	long long probe_end = 0, last_input = now_ms(), first_end = first_input_ms ? last_input + first_input_ms : 0;
	int master, hold, sfd, first_input = 1, warned = 0, replay = 0;
	struct sockaddr_storage ss;
	socklen_t sslen = sizeof(ss);
	struct out out = { .sk = sk, .peer = peer };
	struct kmsg km;
	sigset_t sigs;
	pid_t pid;

	/*
	 * Until there is a pty and a command, nothing needs hanging up: a SIGTERM (btconsole drop, the
	 * daemon stopping) ends the process at once, also at the ping or the passkey prompt, which
	 * wait on the client. The daemon blocks them; they are blocked again for the signalfd.
	 */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_UNBLOCK, &sigs, NULL);

	if (link)
		link_parse(link, &li);
	if (given_facts && link)
		given_facts(&li, box, peer);	/* the key's name, which the report doesn't say */
	access_who(acl_who, peer, &li);
	snprintf(tries_who, sizeof(tries_who), "%s%s", li.anyclient ? "@" : "", li.anyclient ? li.key : peer);
	given_key = li.given == 1;

	if (ping_check(sk, peer, link, sessions, pre, sizeof(pre), &npre, &replay, auth, sizeof(auth))) {
		shutdown(sk, SHUT_RDWR);
		_exit(0);
	}

	/*
	 * How the link is protected, for the client to warn about before anything is typed (link.h);
	 * a terminal ignores it. Not for a client that isn't a terminal (--no-winsize).
	 */
	if (link && winsize_enabled) {
		char osc[200];
		int len = snprintf(osc, sizeof(osc), LINK_OSC "%s\a", link);

		write_all(sk, osc, len);
	}

	/* The access list: may this device have a console, and which (access.c)? */
	if (access_lookup(ACCESS_FILE, acl_who, NULL, &rule)) {
		char why[160];

		/*
		 * What the line asks of the link. Where the device has a line per user and the name
		 * comes later (the prompt, a key, a named user), each name's own line says it then
		 * (access_console()): this first line is only one of them.
		 */
		named = rule.nlines > 1 && !rule.command[0] && command == default_command() && find_login();
		if (!(named ? access_console_any(ACCESS_FILE, acl_who, &li, why, sizeof(why)) : access_link_ok(&rule, &li, why, sizeof(why))))
			deny(sk, peer, why, "This console needs a better pairing from this device.");
		if (rule.command[0]) {
			split_command(rule.command, own_argv, sizeof(own_argv) / sizeof(own_argv[0]));
			command = own_argv;
		} else if (named && !rule.prompt) {
			/*
			 * A line for everyone, and other lines beside it: the name is asked here too, not by
			 * login(1), so that a user with a line of their own gets that line, with what it
			 * says (noconsole, key, sc), and not the one for everyone else.
			 */
			users = &rule;
		} else if (rule.prompt) {
			if (command != default_command())
				deny(sk, peer, "the access list names users, but sessions run a command of their own, not a login",
				     "This console isn't set up for this device.");
			if (!find_login())
				deny(sk, peer, "the access list names users, and there is no login(1)",
				     "This console isn't set up for this device.");
			users = &rule;
		}
	} else {
		deny(sk, peer, rule.why, "This device has no access to this console.");
	}

	/* With an enrolment passkey set, a paired device enters it once before its first login. */
	if (enrol_required() && !given_key && !enrol_check(peer)) {
		npre = 0;		/* the client's wake-up CR; the prompt would skip it anyway */
		if (enrol_session(sk, peer) < 0) {
			shutdown(sk, SHUT_RDWR);
			_exit(0);
		}
		first_input = 0;	/* the passkey prompt had the client's first byte */
		first_end = 0;		/* and someone typed it: no first-input timeout */
		last_input = now_ms();	/* the idle timeout counts from here, not from connecting */
	}

	/*
	 * A client that said who it is (auth.h): its keys, or the user it named. Only where the session
	 * is a login: not for a command (command=, serve's own), nor without login(1).
	 */
	if (auth[0]) {
		if (command == default_command() && find_login())
			key_login(sk, peer, box, auth, &li, pubkey_enabled, &lp);
		else
			auth_send(sk, "off");
		if (lp.how != LOGIN_AS_BEFORE) {
			users = NULL;
			first_end = 0;	/* someone is there: the client logged in, or named its user */
			last_input = now_ms();
		} else if (first_end) {
			/* the login took its time (keys, a wait for the forwards'): the prompt's begins now */
			first_end = now_ms() + first_input_ms;
		}
	}

	sigprocmask(SIG_BLOCK, &sigs, NULL);	/* the signalfd's, below */
	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
	if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
	    ptsname_r(master, pts, sizeof(pts))) {
		logmsg("%s: no pty: %s", peer, strerror(errno));
		_exit(1);
	}
	ioctl(master, TIOCSWINSZ, &ws);
	st.master = master;
	/* Ask the terminal its size, and for resize reports; the replies come in with the input. */
	if (winsize_enabled && write_all(sk, WINSIZE_QUERY, sizeof(WINSIZE_QUERY) - 1) == 0) {
		st.probing = 1;
		probe_end = now_ms() + PROBE_MS;
	}

	if (getsockname(sk, (struct sockaddr *)&ss, &sslen) == 0)
		out.family = ss.ss_family;
	if (out.family == AF_BLUETOOTH) {
		uint16_t mtu = 0;
		socklen_t ml = sizeof(mtu);

		/* L2CAP answers; RFCOMM doesn't, and takes writes of any length */
		if (getsockopt(sk, SOL_BLUETOOTH, BT_SNDMTU, &mtu, &ml) == 0 && mtu >= 16)
			out.mtu = mtu;
	}
	if (kmsg_level >= 0) {
		if (kmsg_open(&km, kmsg_level, replay) < 0) {
			logmsg("%s: /dev/kmsg: %s: no kernel log on this console", peer, strerror(errno));
		} else {
			out.km = &km;
			if (replay)
				logmsg("%s: kernel log from the start", peer);
		}
	}

	/*
	 * Keep the pty slave open ourselves. Without it the master reports a hangup (and reads fail
	 * with EIO) whenever nobody has it open, e.g. before the getty opens it. login's vhangup()
	 * hangs this descriptor up too; it's reopened below.
	 */
	hold = open(pts, O_RDWR | O_NOCTTY | O_CLOEXEC);

	pid = fork();
	if (pid < 0) {
		logmsg("%s: fork: %s", peer, strerror(errno));
		_exit(1);
	}
	if (pid == 0) {
		close(sk);
		exec_command(command, pts, users, &lp, peer, &li);
	}
	logmsg("%s: session started on %s (pid %d)", peer, pts, pid);

	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	sess_sfd = sfd;

	for (;;) {
		/* first: the queue's room decides whether kmsg is read this time */
		int kmsg_waiting = kmsg_flush(&out);
		int room = sizeof(inq) - inq_len >= sizeof(fbuf);
		struct pollfd p[4] = {
			{ .fd = sk, .events = room ? POLLIN : 0 },
			{ .fd = master, .events = POLLIN | (inq_len ? POLLOUT : 0) },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = out.km && kmsg_want_read(out.km) ? out.km->fd : -1, .events = POLLIN },
		};
		ssize_t n;
		long long now = now_ms();
		int timeout = kmsg_waiting ? KMSG_RETRY_MS : -1, r;

		if (st.probing && now >= probe_end)
			st.probing = 0;	/* no (complete) reply: a client that isn't a terminal */
		if (st.probing && (timeout < 0 || probe_end - now < timeout))
			timeout = (int)(probe_end - now);
		if (in_scan.len && (timeout < 0 || timeout > FLUSH_MS))
			timeout = FLUSH_MS;
		if (npre)
			timeout = 0;	/* the bytes ping_check read come first */
		if (idle_ms) {
			long long warn_at = last_input + idle_ms - IDLE_WARN_MS, end = last_input + idle_ms;
			long long next = !warned && idle_ms >= 2 * IDLE_WARN_MS && warn_at > now ? warn_at : end;

			if (timeout < 0 || next - now < timeout)
				timeout = next <= now ? 0 : next - now > INT_MAX ? INT_MAX : (int)(next - now);
		}
		if (first_end && (timeout < 0 || first_end - now < timeout))
			timeout = first_end <= now ? 0 : first_end - now > INT_MAX ? INT_MAX : (int)(first_end - now);
		r = poll(p, 4, timeout);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (first_end && now_ms() >= first_end) {
			logmsg("%s: no input within %lld s of connecting: dropped", peer, first_input_ms / 1000);
			break;
		}
		if (idle_ms) {
			char msg[96];
			int len;

			now = now_ms();
			if (now >= last_input + idle_ms) {
				len = snprintf(msg, sizeof(msg), "\r\n[%s] no input: logged out\r\n", prog);
				out_write(&out, msg, len);
				logmsg("%s: no input for %lld s: logged out", peer, idle_ms / 1000);
				break;
			}
			if (!warned && idle_ms >= 2 * IDLE_WARN_MS && now >= last_input + idle_ms - IDLE_WARN_MS) {
				warned = 1;
				len = snprintf(msg, sizeof(msg),
					       "\r\n[%s] no input for %lld min: logging out in 1 min\r\n",
					       prog, (idle_ms - IDLE_WARN_MS) / 60000);
				out_write(&out, msg, len);
			}
		}
		if (p[3].revents && out.km)
			kmsg_read(out.km);
		if (r == 0 && !npre) {
			n = csi_flush(&in_scan, fbuf);	/* e.g. the Escape key on its own */
			if (n)
				first_end = 0;
			if (n && write_all(master, fbuf, n) < 0)
				break;
			continue;
		}

		if (p[2].revents) {
			struct signalfd_siginfo si;
			int status;

			if (read(sfd, &si, sizeof(si)) != sizeof(si))
				continue;
			if (si.ssi_signo != SIGCHLD)
				break;
			if (waitpid(pid, &status, WNOHANG) == pid) {
				/* Send what the session printed last, then end. */
				fcntl(master, F_SETFL, O_NONBLOCK);
				{	/* what is there, not what something left running on the pty goes on writing */
					size_t left = 256 * 1024;

					while (left && (n = read(master, buf, sizeof(buf) < left ? sizeof(buf) : left)) > 0 &&
					       out_write(&out, buf, n) == 0)
						left -= (size_t)n;
				}
				if (winsize_enabled)
					out_write(&out, "\033[?2048l", 8);
				out_write(&out, END_MARKER, sizeof(END_MARKER) - 1);
				if (WIFSIGNALED(status))
					logmsg("%s: session ended (signal %d)", peer, WTERMSIG(status));
				else
					logmsg("%s: session ended (exit %d)", peer, WEXITSTATUS(status));
				shutdown(sk, SHUT_RDWR);
				_exit(0);
			}
		}

		if (!room && (p[0].revents & (POLLHUP | POLLERR))) {
			logmsg("%s: disconnected", peer);
			break;
		}
		if ((room && p[0].revents) || npre) {
			if (npre) {
				memcpy(buf, pre, npre);
				n = npre;
				npre = 0;
			} else {
				/*
				 * Not a blocking read: after the client hangs up, RFCOMM can report
				 * POLLHUP with nothing to read and no end-of-file either.
				 */
				n = recv(sk, buf, sizeof(buf), MSG_DONTWAIT);
				if (n < 0 && (errno == EAGAIN || errno == EINTR) &&
				    !(p[0].revents & (POLLHUP | POLLERR)))
					continue;
			}
			if (n <= 0) {
				logmsg("%s: disconnected", peer);
				break;
			}
			/*
			 * KMSG_REPLAY_MARKER that came after ping_check stopped waiting (a slow BLE
			 * link): it still starts the client's first input, and is taken out here.
			 */
			if (first_input && (size_t)n >= RLEN && !memcmp(buf, replay_marker, RLEN)) {
				memmove(buf, buf + RLEN, n - RLEN);
				n -= RLEN;
				if (out.km && !replay) {
					kmsg_rewind(out.km);
					logmsg("%s: kernel log from the start", peer);
				}
				replay = 1;
				if (!n)
					continue;
			}
			if (winsize_enabled)
				n = csi_feed(&in_scan, (uint8_t *)buf, n, fbuf, input_csi, &st);
			else
				memcpy(fbuf, buf, n);
			if (n) {	/* what someone typed: a terminal's own reports (its size) aren't that */
				last_input = now_ms();
				warned = 0;
			}
			/*
			 * The clients send a CR on connecting, to wake a getty that's already waiting
			 * (rfcomm watch, a serial getty). The command here has only just started: a
			 * getty flushes it, but login(1) would take it as an empty user name, and a
			 * shell would print a second prompt.
			 */
			if (n && first_input) {
				first_input = 0;
				if (fbuf[0] == '\r')
					memmove(fbuf, fbuf + 1, --n);
			}
			if (n) {
				first_end = 0;	/* a key: someone is there */
				memcpy(inq + inq_len, fbuf, n);
				inq_len += n;
			}
		}

		if (inq_len) {		/* to the pty, as much as it takes now */
			n = write(master, inq, inq_len);
			if (n > 0) {
				memmove(inq, inq + n, inq_len - n);
				inq_len -= n;
			} else if (n < 0 && errno != EAGAIN && errno != EINTR && errno != EIO) {
				break;
			}
		}

		if (p[1].revents & POLLIN) {
			n = read(master, buf, sizeof(buf));
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				continue;
			if (n > 0) {
				if (winsize_enabled)
					csi_feed(&out_scan, (uint8_t *)buf, n, fbuf, output_csi, &st);
				if (out_write(&out, buf, n) < 0) {
					logmsg("%s: write: %s", peer, strerror(errno));
					break;
				}
				if (st.reenable) {
					st.reenable = 0;
					out_write(&out, "\033[?2048h", 8);
				}
				continue;
			}
		}
		if (p[1].revents & (POLLHUP | POLLERR | POLLIN)) {
			/*
			 * No one has the slave open: login's vhangup() hung up our descriptor too.
			 * Reopen it. If that fails (the hangup is still in progress), wait briefly.
			 */
			if (hold >= 0)
				close(hold);
			hold = open(pts, O_RDWR | O_NOCTTY | O_CLOEXEC);
			if (hold < 0)
				usleep(20000);
		}
	}

	/* Link gone or told to stop: hang up the session. */
	if (winsize_enabled)
		if (send(sk, "\033[?2048l", 8, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) { }	/* if it takes it: the link may be full or gone */
	kill(-pid, SIGHUP);
	kill(pid, SIGHUP);
	_exit(0);
}
