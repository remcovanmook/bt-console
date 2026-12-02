// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btconsole: a login console over Bluetooth RFCOMM, and a client for it.
 *
 *   btconsole serve [options] [-- command ...]   run the console server (as root)
 *   btconsole pairing [options]                   pairing mode, e.g. on a button press (pairing.c)
 *   btconsole <address> [channel]                 connect to a console ("~." quits)
 *
 * The server accepts RFCOMM connections itself and runs a getty on a pseudo-terminal for each
 * one, instead of BlueZ's rfcomm(1) approach of a getty on the kernel's /dev/rfcommN tty:
 *  - rfcomm(1) waits for its getty in a ppoll() loop with a 200 ns timeout, so it spins a CPU
 *    core for as long as a session is open. Everything here blocks in poll().
 *  - login(1) calls vhangup() on its terminal. On an RFCOMM tty a hangup closes the Bluetooth
 *    link, so the session dies as soon as a user name is entered. A pty takes the hangup.
 *  - No CONFIG_BT_RFCOMM_TTY needed, several sessions at once, and the adapter is kept
 *    connectable (page scan) through the kernel's management socket.
 *
 * Socket and SDP code follow BlueZ's tools/rfcomm.c and tools/sdptool.c (GPL-2.0-or-later).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <bluetooth/rfcomm.h>
#include <bluetooth/sdp.h>
#include <bluetooth/sdp_lib.h>

#ifdef HAVE_PAIRING
int pairing_main(int argc, char **argv);
#endif

#ifndef VERSION
#define VERSION "0.1"
#endif

#define DEFAULT_CHANNEL 22
#define DEFAULT_MAX_SESSIONS 4

static const char *default_command[] = {
	"/sbin/agetty", "--noissue", "{pty}", "115200", "xterm-256color", NULL
};

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= n;
	}
	return 0;
}

/* ---- adapter management (kernel mgmt API) ---- */

#define MGMT_OP_SET_CONNECTABLE	0x0007
#define MGMT_EV_CMD_COMPLETE	0x0001
#define MGMT_EV_CMD_STATUS	0x0002
#define MGMT_EV_INDEX_ADDED	0x0004
#define MGMT_EV_NEW_SETTINGS	0x0006
#define MGMT_SETTING_POWERED	(1 << 0)
#define MGMT_SETTING_CONNECTABLE (1 << 1)

struct mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

static int mgmt_open(void)
{
	struct sockaddr_hci addr;
	int fd;

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.hci_family = AF_BLUETOOTH;
	addr.hci_dev = HCI_DEV_NONE;
	addr.hci_channel = HCI_CHANNEL_CONTROL;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void mgmt_set_connectable(int fd, uint16_t index)
{
	struct {
		struct mgmt_hdr hdr;
		uint8_t val;
	} __attribute__((packed)) cmd = {
		{ htobs(MGMT_OP_SET_CONNECTABLE), htobs(index), htobs(1) }, 1
	};

	if (write(fd, &cmd, sizeof(cmd)) < 0)
		logmsg("hci%u: set connectable: %s", index, strerror(errno));
}

/*
 * bluetoothd doesn't keep the adapter connectable, and it resets when the adapter is powered
 * off or re-added. Watch the settings and turn it back on whenever it goes off.
 */
static void mgmt_event(int fd, uint16_t index)
{
	uint8_t buf[512];
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) >= (ssize_t)sizeof(struct mgmt_hdr)) {
		struct mgmt_hdr *h = (struct mgmt_hdr *)buf;
		uint16_t ev = btohs(h->opcode), idx = btohs(h->index);
		uint8_t *p = buf + sizeof(*h);
		size_t plen = n - sizeof(*h);
		uint32_t settings;

		if (idx != index)
			continue;
		switch (ev) {
		case MGMT_EV_INDEX_ADDED:
			mgmt_set_connectable(fd, index);
			break;
		case MGMT_EV_NEW_SETTINGS:
			if (plen < 4)
				break;
			settings = bt_get_le32(p);
			if ((settings & MGMT_SETTING_POWERED) && !(settings & MGMT_SETTING_CONNECTABLE)) {
				logmsg("hci%u: no longer connectable, turning it back on", index);
				mgmt_set_connectable(fd, index);
			}
			break;
		case MGMT_EV_CMD_COMPLETE:
		case MGMT_EV_CMD_STATUS:
			if (plen < 3 || bt_get_le16(p) != MGMT_OP_SET_CONNECTABLE)
				break;
			if (p[2])
				logmsg("hci%u: set connectable failed, mgmt status 0x%02x", index, p[2]);
			else
				logmsg("hci%u: connectable", index);
			break;
		}
	}
}

/* ---- SDP record (needs bluetoothd --compat for the local SDP socket) ---- */

static sdp_session_t *sdp_publish(uint8_t channel)
{
	sdp_session_t *sess;
	sdp_record_t *rec;
	uuid_t root_uuid, sp_uuid, l2cap_uuid, rfcomm_uuid;
	sdp_profile_desc_t profile;
	sdp_list_t *root, *svclass, *profiles, *l2cap, *rfcomm, *apseq, *aproto;
	sdp_data_t *ch;
	int err;

	sess = sdp_connect(BDADDR_ANY, BDADDR_LOCAL, SDP_RETRY_IF_BUSY);
	if (!sess) {
		logmsg("no local SDP server (run bluetoothd with --compat to publish a Serial Port record): %s",
		       strerror(errno));
		return NULL;
	}

	rec = sdp_record_alloc();
	sdp_uuid16_create(&root_uuid, PUBLIC_BROWSE_GROUP);
	root = sdp_list_append(NULL, &root_uuid);
	sdp_set_browse_groups(rec, root);

	sdp_uuid16_create(&sp_uuid, SERIAL_PORT_SVCLASS_ID);
	svclass = sdp_list_append(NULL, &sp_uuid);
	sdp_set_service_classes(rec, svclass);

	sdp_uuid16_create(&profile.uuid, SERIAL_PORT_PROFILE_ID);
	profile.version = 0x0100;
	profiles = sdp_list_append(NULL, &profile);
	sdp_set_profile_descs(rec, profiles);

	sdp_uuid16_create(&l2cap_uuid, L2CAP_UUID);
	l2cap = sdp_list_append(NULL, &l2cap_uuid);
	apseq = sdp_list_append(NULL, l2cap);
	sdp_uuid16_create(&rfcomm_uuid, RFCOMM_UUID);
	ch = sdp_data_alloc(SDP_UINT8, &channel);
	rfcomm = sdp_list_append(NULL, &rfcomm_uuid);
	sdp_list_append(rfcomm, ch);
	apseq = sdp_list_append(apseq, rfcomm);
	aproto = sdp_list_append(NULL, apseq);
	sdp_set_access_protos(rec, aproto);

	sdp_set_info_attr(rec, "Serial Port", NULL, "btconsole");

	err = sdp_record_register(sess, rec, 0);

	sdp_data_free(ch);
	sdp_list_free(root, NULL);
	sdp_list_free(svclass, NULL);
	sdp_list_free(profiles, NULL);
	sdp_list_free(l2cap, NULL);
	sdp_list_free(rfcomm, NULL);
	sdp_list_free(apseq, NULL);
	sdp_list_free(aproto, NULL);

	if (err < 0) {
		logmsg("SDP: registering the Serial Port record failed: %s", strerror(errno));
		sdp_record_free(rec);
		sdp_close(sess);
		return NULL;
	}
	/* The record lives as long as this connection to the SDP server. */
	fcntl(sess->sock, F_SETFD, FD_CLOEXEC);
	logmsg("SDP: Serial Port record published for channel %u", channel);
	return sess;
}

/* ---- one console session: getty on a pty, relayed to the RFCOMM socket ---- */

static void exec_command(char **command, const char *pty_path)
{
	const char *pty_name = pty_path + strlen("/dev/");
	char *argv[64];
	sigset_t none;
	int i;

	for (i = 0; command[i] && i < 63; i++)
		argv[i] = strcmp(command[i], "{pty}") ? command[i] : (char *)pty_name;
	argv[i] = NULL;

	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGPIPE, SIG_DFL);
	setsid();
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
	execv(argv[0], argv);
	logmsg("exec %s: %s", argv[0], strerror(errno));
	_exit(127);
}

static void session(int sk, const char *peer, char **command)
{
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	char buf[4096], pts[64];
	int master, hold, sfd;
	sigset_t sigs;
	pid_t pid;

	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
	    ptsname_r(master, pts, sizeof(pts))) {
		logmsg("%s: no pty: %s", peer, strerror(errno));
		_exit(1);
	}
	ioctl(master, TIOCSWINSZ, &ws);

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
		exec_command(command, pts);
	}
	logmsg("%s: session started on %s (pid %d)", peer, pts, pid);

	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = sk, .events = POLLIN },
			{ .fd = master, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
		};
		ssize_t n;

		if (poll(p, 3, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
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
				while ((n = read(master, buf, sizeof(buf))) > 0)
					write_all(sk, buf, n);
				if (WIFSIGNALED(status))
					logmsg("%s: session ended (signal %d)", peer, WTERMSIG(status));
				else
					logmsg("%s: session ended (exit %d)", peer, WEXITSTATUS(status));
				shutdown(sk, SHUT_RDWR);
				_exit(0);
			}
		}

		if (p[0].revents) {
			n = read(sk, buf, sizeof(buf));
			if (n <= 0) {
				logmsg("%s: disconnected", peer);
				break;
			}
			if (write_all(master, buf, n) < 0)
				break;
		}

		if (p[1].revents & POLLIN) {
			n = read(master, buf, sizeof(buf));
			if (n > 0) {
				if (write_all(sk, buf, n) < 0) {
					logmsg("%s: write: %s", peer, strerror(errno));
					break;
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
	kill(-pid, SIGHUP);
	kill(pid, SIGHUP);
	_exit(0);
}

/* ---- server ---- */

/*
 * Is the peer bonded, i.e. did bluetoothd store a link key for it? An encrypted link alone
 * doesn't prove that: with no pairing agent the kernel accepts "just works" pairing without
 * bonding from any device, which gives an encrypted link with a throwaway key.
 */
static int peer_bonded(int sk, const bdaddr_t *peer, const char *storage)
{
	struct sockaddr_rc local;
	socklen_t len = sizeof(local);
	char la[18], pa[18], path[PATH_MAX], line[256];
	int found = 0;
	FILE *f;

	if (getsockname(sk, (struct sockaddr *)&local, &len) < 0)
		return 0;
	ba2str(&local.rc_bdaddr, la);
	ba2str(peer, pa);
	snprintf(path, sizeof(path), "%s/%s/%s/info", storage, la, pa);
	f = fopen(path, "re");
	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f))
		found = !strncmp(line, "[LinkKey]", 9);
	fclose(f);
	return found;
}

static void usage(FILE *f)
{
	fprintf(f,
		"btconsole " VERSION ": a login console over Bluetooth RFCOMM\n"
		"\n"
		"usage: btconsole serve [options] [-- command ...]\n"
		"       btconsole pairing [options]     (see btconsole pairing --help)\n"
		"       btconsole <address> [channel]\n"
		"\n"
		"serve options:\n"
		"  -i, --adapter hciN    adapter to keep connectable (default hci0)\n"
		"  -c, --channel N       RFCOMM channel (default %d)\n"
		"  -n, --max-sessions N  concurrent sessions (default %d)\n"
		"      --insecure        accept any device, paired or not, and unencrypted links\n"
		"      --storage DIR     bluetoothd's state directory, to check bonds (default\n"
		"                        /var/lib/bluetooth)\n"
		"      --no-connectable  don't manage the adapter's connectable setting\n"
		"      --no-sdp          don't publish a Serial Port SDP record\n"
		"  command               run for each session on a pty (its stdin, stdout and\n"
		"                        controlling tty); {pty} becomes the pty name, e.g. pts/3\n"
		"                        (default: /sbin/agetty --noissue {pty} 115200 xterm-256color)\n",
		DEFAULT_CHANNEL, DEFAULT_MAX_SESSIONS);
}

static int serve(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "adapter", required_argument, NULL, 'i' },
		{ "channel", required_argument, NULL, 'c' },
		{ "max-sessions", required_argument, NULL, 'n' },
		{ "insecure", no_argument, NULL, 'I' },
		{ "storage", required_argument, NULL, 's' },
		{ "no-connectable", no_argument, NULL, 'C' },
		{ "no-sdp", no_argument, NULL, 'S' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	int channel = DEFAULT_CHANNEL, max_sessions = DEFAULT_MAX_SESSIONS, sessions = 0;
	int insecure = 0, connectable = 1, sdp = 1, opt, sk, mfd = -1, sfd;
	uint16_t index = 0;
	char **command = (char **)default_command;
	const char *storage = "/var/lib/bluetooth";
	struct sockaddr_rc addr;
	struct bt_security sec;
	sdp_session_t *sdp_sess = NULL;
	sigset_t sigs;

	while ((opt = getopt_long(argc, argv, "+i:c:n:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'i':
			index = atoi(optarg + (strncmp(optarg, "hci", 3) ? 0 : 3));
			break;
		case 'c':
			channel = atoi(optarg);
			break;
		case 'n':
			max_sessions = atoi(optarg);
			break;
		case 'I':
			insecure = 1;
			break;
		case 's':
			storage = optarg;
			break;
		case 'C':
			connectable = 0;
			break;
		case 'S':
			sdp = 0;
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}
	if (optind < argc)
		command = argv + optind;
	if (channel < 1 || channel > 30 || max_sessions < 1) {
		usage(stderr);
		return 2;
	}

	/* Block the signals we handle; they're read from a signalfd. */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGCHLD);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);

	sk = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
	if (sk < 0) {
		logmsg("RFCOMM socket: %s (is CONFIG_BT_RFCOMM enabled?)", strerror(errno));
		return 1;
	}
	/* Medium = encrypted link. Encryption alone doesn't mean paired: see peer_bonded(). */
	memset(&sec, 0, sizeof(sec));
	sec.level = insecure ? BT_SECURITY_LOW : BT_SECURITY_MEDIUM;
	if (setsockopt(sk, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0)
		logmsg("BT_SECURITY: %s", strerror(errno));

	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	bacpy(&addr.rc_bdaddr, BDADDR_ANY);
	addr.rc_channel = channel;
	if (bind(sk, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sk, 4) < 0) {
		logmsg("RFCOMM channel %d: %s", channel, strerror(errno));
		return 1;
	}

	if (connectable) {
		mfd = mgmt_open();
		if (mfd < 0)
			logmsg("mgmt socket: %s (needs CAP_NET_ADMIN); not managing connectable",
			       strerror(errno));
		else
			mgmt_set_connectable(mfd, index);
	}
	if (sdp)
		sdp_sess = sdp_publish(channel);

	logmsg("btconsole " VERSION ": listening on RFCOMM channel %d%s", channel,
	       insecure ? " (insecure)" : "");

	for (;;) {
		struct pollfd p[3] = {
			{ .fd = sk, .events = POLLIN },
			{ .fd = sfd, .events = POLLIN },
			{ .fd = mfd, .events = POLLIN },
		};

		if (poll(p, mfd >= 0 ? 3 : 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			break;
		}

		if (p[1].revents) {
			struct signalfd_siginfo si;

			if (read(sfd, &si, sizeof(si)) != sizeof(si))
				continue;
			if (si.ssi_signo == SIGCHLD) {
				while (waitpid(-1, NULL, WNOHANG) > 0)
					sessions--;
				continue;
			}
			logmsg("signal %d: stopping", si.ssi_signo);
			break;
		}

		if (mfd >= 0 && p[2].revents)
			mgmt_event(mfd, index);

		if (p[0].revents) {
			struct sockaddr_rc raddr;
			socklen_t alen = sizeof(raddr);
			char peer[18];
			int nsk;
			pid_t pid;

			nsk = accept4(sk, (struct sockaddr *)&raddr, &alen, SOCK_CLOEXEC);
			if (nsk < 0) {
				if (errno != EINTR && errno != ECONNABORTED)
					logmsg("accept: %s", strerror(errno));
				continue;
			}
			ba2str(&raddr.rc_bdaddr, peer);
			if (!insecure && !peer_bonded(nsk, &raddr.rc_bdaddr, storage)) {
				logmsg("%s: refused: not paired with this adapter (no stored link key)", peer);
				close(nsk);
				continue;
			}
			if (sessions >= max_sessions) {
				static const char msg[] = "\r\nbtconsole: too many sessions\r\n";

				logmsg("%s: refused, %d sessions open", peer, sessions);
				write_all(nsk, msg, sizeof(msg) - 1);
				close(nsk);
				continue;
			}
			pid = fork();
			if (pid == 0) {
				close(sk);
				close(sfd);
				if (mfd >= 0)
					close(mfd);
				session(nsk, peer, command);
			}
			if (pid > 0)
				sessions++;
			else
				logmsg("fork: %s", strerror(errno));
			close(nsk);
		}
	}

	/* Hang up the sessions; their pty and getty go with them. */
	signal(SIGTERM, SIG_IGN);
	kill(0, SIGTERM);
	if (sdp_sess)
		sdp_close(sdp_sess);
	return 0;
}

/* ---- client ---- */

static struct termios saved_tio;
static int tio_saved;

static void restore_tty(void)
{
	if (tio_saved)
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
}

static int client(const char *address, int channel)
{
	struct sockaddr_rc addr;
	struct bt_security sec;
	int sk, at_line_start = 1, tilde = 0, received = 0;
	char buf[4096];

	memset(&addr, 0, sizeof(addr));
	addr.rc_family = AF_BLUETOOTH;
	addr.rc_channel = channel;
	if (str2ba(address, &addr.rc_bdaddr) < 0 || channel < 1 || channel > 30) {
		usage(stderr);
		return 2;
	}

	sk = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BTPROTO_RFCOMM);
	if (sk < 0) {
		fprintf(stderr, "btconsole: RFCOMM socket: %s\n", strerror(errno));
		return 1;
	}
	memset(&sec, 0, sizeof(sec));
	sec.level = BT_SECURITY_MEDIUM;
	setsockopt(sk, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
	if (connect(sk, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int e = errno;

		fprintf(stderr, "btconsole: connect to %s channel %d: %s\n", address, channel, strerror(e));
		if (e == EHOSTDOWN)
			fprintf(stderr, "  (out of range, or the device isn't connectable)\n");
		else if (e == ECONNREFUSED)
			fprintf(stderr, "  (nothing listens on that channel)\n");
		else if (e == EACCES || e == ECONNRESET)
			fprintf(stderr, "  (pair the devices first)\n");
		return 1;
	}
	fprintf(stderr, "[btconsole] connected to %s channel %d; ~. to quit\r\n", address, channel);

	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
		struct termios raw = saved_tio;

		cfmakeraw(&raw);
		tio_saved = 1;
		atexit(restore_tty);
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
	}
	signal(SIGPIPE, SIG_IGN);
	write_all(sk, "\r", 1);

	for (;;) {
		struct pollfd p[2] = {
			{ .fd = STDIN_FILENO, .events = POLLIN },
			{ .fd = sk, .events = POLLIN },
		};
		ssize_t n;

		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents) {
			n = read(sk, buf, sizeof(buf));
			if (n <= 0) {
				restore_tty();
				fprintf(stderr, "\r\n[btconsole] connection closed\r\n");
				if (!received)
					fprintf(stderr, "  (before any output: is this device paired with the server?"
						" Its log says why)\n");
				return received ? 0 : 1;
			}
			received = 1;
			write_all(STDOUT_FILENO, buf, n);
		}
		if (p[0].revents) {
			char out[2 * sizeof(buf)];
			size_t o = 0;
			ssize_t i;

			n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				break;
			for (i = 0; i < n; i++) {
				char c = buf[i];

				if (tilde) {
					tilde = 0;
					if (c == '.') {
						write_all(sk, out, o);
						restore_tty();
						fprintf(stderr, "\r\n[btconsole] closed\r\n");
						return 0;
					}
					if (c != '~')
						out[o++] = '~';
				} else if (at_line_start && c == '~') {
					tilde = 1;
					continue;
				}
				out[o++] = c;
				at_line_start = (c == '\r' || c == '\n');
			}
			if (write_all(sk, out, o) < 0)
				break;
		}
	}
	restore_tty();
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}
	if (!strcmp(argv[1], "--version")) {
		puts("btconsole " VERSION);
		return 0;
	}
	if (!strcmp(argv[1], "serve"))
		return serve(argc - 1, argv + 1);
	if (!strcmp(argv[1], "pairing")) {
#ifdef HAVE_PAIRING
		return pairing_main(argc - 1, argv + 1);
#else
		fputs("btconsole: built without pairing support (PAIRING=0)\n", stderr);
		return 2;
#endif
	}
	return client(argv[1], argc > 2 ? atoi(argv[2]) : DEFAULT_CHANNEL);
}
