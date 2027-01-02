// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A fuzzer for what reads bytes from the other end: valid requests, mutated, into the parser as it
 * is in the daemon. One source, four programs (make fuzz), each with the file it tests included
 * whole, statics and all, and the rest of the daemon as stubs:
 *
 *   FUZZ_SDP     sdp.c      a request to the SDP server (anyone in range may send one)
 *   FUZZ_ATT     gattd.c    a PDU to the ATT server (anyone, over LE)
 *   FUZZ_TELNET  telnet.c   what a BLE serial adapter sends the client
 *   FUZZ_KEY     linkkey.c  the line of a key, from a file or a pipe
 *   FUZZ_CTL     forward.c  lines on the forwarding control channel, before the login and after
 *
 * No fuzzing library: it is built with the compiler at hand, and says something only under the
 * sanitizers (CFLAGS, as CI's sanitizers job). Every input is a malloc() of its own size, so that
 * a read past its end is seen.
 *
 *   tests/fuzz-sdp [INPUTS [SEED]]     default 200000 inputs; the same seed gives the same inputs
 */
#define _GNU_SOURCE
#if defined(FUZZ_SDP)
#include "../src/sdp.c"
#define NAME "sdp"
#elif defined(FUZZ_ATT)
#include "../src/gattd.c"
#define NAME "att"
#elif defined(FUZZ_TELNET)
#include "../src/telnet.c"
#define NAME "telnet"
#elif defined(FUZZ_KEY)
#include "../src/linkkey.c"
#define NAME "key"
#elif defined(FUZZ_CTL)
#define logmsg util_logmsg	/* util.c's own writes the log; the one below says nothing, 200000 times */
#include "../src/util.c"
#undef logmsg
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include "../src/forward.c"
#define NAME "ctl"
#else
#error "one of FUZZ_SDP, FUZZ_ATT, FUZZ_TELNET, FUZZ_KEY, FUZZ_CTL"
#endif

#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint64_t rng = 88172645463325252ULL;

static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t)(rng >> 16);
}

struct seed { const char *bytes; size_t len; };
#define S(lit)	{ lit, sizeof(lit) - 1 }

#define IN_MAX	1024

/* One of the seeds, changed in a few places; now and then noise of any length. */
static size_t make_input(const struct seed *seeds, size_t n_seeds, uint8_t *b)
{
	static const uint8_t edge[] = { 0x00, 0x01, 0x7f, 0x80, 0xff, 0x35, 0x36, 0x25, 0x45 };
	size_t n, i, at, k;

	if (rnd() % 16 == 0) {
		n = rnd() % 64 ? rnd() % 48 : rnd() % (IN_MAX + 1);
		for (i = 0; i < n; i++)
			b[i] = rnd();
		return n;
	}
	i = rnd() % n_seeds;
	n = seeds[i].len;
	memcpy(b, seeds[i].bytes, n);
	for (k = 1 + rnd() % 4; k; k--) {
		at = n ? rnd() % n : 0;
		switch (rnd() % 7) {
		case 0:	/* a bit */
			if (n)
				b[at] ^= 1 << (rnd() % 8);
			break;
		case 1:	/* a byte, often an edge */
			if (n)
				b[at] = rnd() % 2 ? edge[rnd() % sizeof(edge)] : (uint8_t)rnd();
			break;
		case 2:	/* cut short */
			n = at;
			break;
		case 3:	/* bytes put in */
			i = 1 + rnd() % 8;
			if (n + i <= IN_MAX) {
				memmove(b + at + i, b + at, n - at);
				while (i--)
					b[at + i] = rnd(), n++;
			}
			break;
		case 4:	/* bytes taken out */
			i = n - at < 4 ? n - at : 1 + rnd() % 4;
			memmove(b + at, b + at + i, n - at - i);
			n -= i;
			break;
		case 5:	/* a 16-bit length or handle: an edge, big-endian or little */
			if (n >= 2 && at + 1 < n) {
				static const uint16_t v[] = { 0, 1, 2, 0x7f, 0xff, 0x100, 0x3ff, 0x400, 0x7fff, 0xfffe, 0xffff };
				uint16_t x = v[rnd() % (sizeof(v) / sizeof(v[0]))];

				b[at] = rnd() % 2 ? x >> 8 : x & 0xff;
				b[at + 1] = b[at] == x >> 8 ? x & 0xff : x >> 8;
			}
			break;
		default: /* another seed's tail */
			i = rnd() % n_seeds;
			if (seeds[i].len && at + seeds[i].len <= IN_MAX) {
				memcpy(b + at, seeds[i].bytes, seeds[i].len);
				n = at + seeds[i].len;
			}
		}
	}
	return n;
}

/* ---- what the file under test needs from the rest of the daemon ---- */

#if !defined(FUZZ_TELNET) && !defined(FUZZ_KEY)
void logmsg(const char *fmt, ...)
{
	(void)fmt;
}
#endif

#if defined(FUZZ_SDP) || defined(FUZZ_ATT)
bdaddr_t own_addr;

int ev_add(int fd, short events, ev_fd_cb cb, void *ud)
{
	(void)fd; (void)events; (void)cb; (void)ud;
	return 0;
}

void ev_del(int fd)
{
	(void)fd;
}

unsigned ev_after(long long ms, ev_timer_cb cb, void *ud)
{
	(void)ms; (void)cb; (void)ud;
	return 1;
}

void ev_cancel(unsigned id)
{
	(void)id;
}
#endif

#if defined(FUZZ_SDP)
/* ---- SDP: the Serial Port record the daemon publishes, and requests for it ---- */

static const struct seed seeds[] = {
	/* ServiceSearchAttribute: the Serial Port class, 0xffff bytes at most, attributes 0-0xffff */
	S("\x06\x00\x01\x00\x0f\x35\x03\x19\x11\x01\xff\xff\x35\x05\x0a\x00\x00\xff\xff\x00"),
	/* the same for the public browse group, 16 bytes at most (so: continued) */
	S("\x06\x00\x02\x00\x0f\x35\x03\x19\x10\x02\x00\x10\x35\x05\x0a\x00\x00\xff\xff\x00"),
	/* with a continuation state */
	S("\x06\x00\x03\x00\x11\x35\x03\x19\x11\x01\x00\x20\x35\x05\x0a\x00\x00\xff\xff\x02\x00\x20"),
	/* ServiceSearch: L2CAP, 16 records at most */
	S("\x02\x00\x04\x00\x08\x35\x03\x19\x01\x00\x00\x10\x00"),
	/* ServiceAttribute: record 0x10000, 64 bytes at most, attributes 1 and 4 */
	S("\x04\x00\x05\x00\x0f\x00\x01\x00\x00\x00\x40\x35\x06\x09\x00\x01\x09\x00\x04\x00"),
	/* a 128-bit UUID and a 32-bit one in the pattern */
	S("\x06\x00\x06\x00\x25\x35\x16\x1c\x00\x00\x11\x01\x00\x00\x10\x00\x80\x00\x00\x80\x5f\x9b\x34\xfb"
	  "\x1a\x00\x00\x01\x00\xff\xff\x35\x05\x0a\x00\x00\xff\xff\x00"),
};

static void setup(void)
{
	/* handle, classes (Serial Port), protocols (L2CAP, RFCOMM channel 22), browse group, name */
	static uint8_t rec[] = {
		0x35, 0x00,	/* its length: below */
		0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,
		0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x16,
		0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,
		0x09, 0x01, 0x00, 0x25, 0x0b, 'S', 'e', 'r', 'i', 'a', 'l', ' ', 'P', 'o', 'r', 't',
		0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x02,
	};

	rec[1] = sizeof(rec) - 2;
	if (!sdp_add(rec, sizeof(rec))) {
		fprintf(stderr, "fuzz-sdp: the record wasn't taken\n");
		exit(2);
	}
}

static void one(const uint8_t *in, size_t n)
{
	uint8_t rsp[1100];	/* as on_client() */

	if (n)
		sdp_request((uint16_t)(48 + rnd() % 977), in, n, rsp);
}

#elif defined(FUZZ_ATT)
/* ---- ATT: the table as on a box with the service on, and one connection ---- */

struct options opt;
unsigned own_index, own_class = 0x000100;
const char *own_name = "fuzz";
int own_ll_privacy = 1;

int own_has_keys(const char *peer, int type)
{
	(void)peer; (void)type;
	return rnd() % 4 != 0;
}

int own_info_get(const char *peer, const char *group, const char *key, char *out, size_t len)
{
	(void)peer; (void)group; (void)key; (void)out; (void)len;
	return -1;
}

void own_info_set_num(const char *peer, const char *group, const char *key, unsigned long long v)
{
	(void)peer; (void)group; (void)key; (void)v;
}

int peers_may_start(const char *addr, enum transport t, char *why, size_t len)
{
	(void)addr; (void)t;
	snprintf(why, len, "a reason as long as the longest one the peer table gives, and then some more of it");
	return rnd() % 2 ? 0 : -1;
}

pid_t session_start(int sk, const char *peer, const bdaddr_t *local, const char *link, enum transport t)
{
	(void)sk; (void)peer; (void)local; (void)link; (void)t;
	return -1;	/* no session: there is nothing to run one on */
}

void link_describe(char *out, size_t len, const char *storage, int dev, const bdaddr_t *local, const bdaddr_t *peer,
		   int rfcomm, int fd)
{
	(void)storage; (void)dev; (void)local; (void)peer; (void)rfcomm; (void)fd;
	snprintf(out, len, "link=fuzz");
}

void ev_set_events(int fd, short events)
{
	(void)fd; (void)events;
}

long long pairing_left(void)
{
	return 0;
}

static const struct seed seeds[] = {
	S("\x02\x05\x02"),						/* MTU 517 */
	S("\x04\x01\x00\xff\xff"),					/* Find Information */
	S("\x06\x01\x00\xff\xff\x00\x28\x00\x18"),			/* Find By Type Value: GAP */
	S("\x08\x01\x00\xff\xff\x03\x28"),				/* Read By Type: characteristics */
	S("\x08\x01\x00\xff\xff\x2a\x2b"),				/* Read By Type: the database hash */
	S("\x0a\x03\x00"),						/* Read */
	S("\x0c\x03\x00\x02\x00"),					/* Read Blob */
	S("\x0e\x03\x00\x05\x00\x16\x00"),				/* Read Multiple */
	S("\x10\x01\x00\xff\xff\x00\x28"),				/* Read By Group Type: services */
	S("\x12\x0b\x00\x02\x00"),					/* Write: a CCC */
	S("\x12\x16\x00\x01\x00"),					/* Write: a CCC further on; TX's is one of these */
	S("\x12\x17\x00\x01\x00"),
	S("\x12\x18\x00\x01\x00"),
	S("\x12\x19\x00\x01\x00"),
	S("\x12\x1a\x00\x01\x00"),
	S("\x12\x1b\x00\x01\x00"),
	S("\x52\x14\x00hello, console\r"),				/* Write Command: RX */
	S("\x12\x0d\x00\x07"),						/* Write: client features */
	S("\x16\x14\x00\x00\x00rather long"),				/* Prepare Write */
	S("\x18\x01"),							/* Execute Write */
	S("\x1d\x0a\x00\x01\x00\xff\xff"),				/* an indication of its own */
	S("\x1e"),							/* a confirmation */
	S("\xd2\x14\x00signed"),					/* Signed Write Command */
};

static struct conn conn = { .fd = -1 };

static void setup(void)
{
	gatt_build();
	gatt_service_on(0xc3);
}

static void one(const uint8_t *in, size_t n)
{
	if (conn.fd < 0) {	/* the last one was dropped: another, as on_att_accept() makes it */
		conn = (struct conn){ .fd = open("/dev/null", O_WRONLY | O_CLOEXEC), .sess = -1, .mtu = 23, .bredr = rnd() % 8 == 0 };
		snprintf(conn.peer, sizeof(conn.peer), "AA:BB:CC:DD:EE:FF");
		att_connected(&conn);
	}
	if (n)
		att_pdu(&conn, in, (ssize_t)n);
}

#elif defined(FUZZ_TELNET)
/* ---- Telnet: what an adapter sends, and what we would send it ---- */

static const struct seed seeds[] = {
	S("login: \xff\xfb\x01\xff\xfb\x03\xff\xfd\x2c"),		/* WILL ECHO, WILL SGA, DO COM-PORT */
	S("\xff\xfa\x2c\x65\x00\x01\xc2\x00\xff\xf0text"),		/* SB COM-PORT: the baud rate, SE */
	S("\xff\xff plain \r\n\r\x00 and \xff\xf1 more"),		/* an escaped IAC, CR LF, CR NUL, NOP */
	S("\xff\xfe\x18\xff\xfc\x1f\xff\xfa\x18\x01\xff\xf0"),		/* DONT, WONT, SB TERMINAL-TYPE SEND */
	S("\xff\xfa\x2c\x6c\x10\xff\xff\xff\xf0\xff"),			/* a subnegotiation with an IAC in it, then half one */
};

static struct telnet tn;

static void setup(void)
{
	uint8_t out[64];

	telnet_start(&tn, 115200, out);
}

static void one(const uint8_t *in, size_t n)
{
	uint8_t *buf = malloc(n ? n : 1), *reply = malloc(3 * n + 1), *out = malloc(2 * n + 1);
	size_t nreply = 0;

	if (rnd() % 64 == 0)
		setup();	/* a new connection now and then; else the state carries over, as a stream's does */
	memcpy(buf, in, n);
	telnet_decode(&tn, buf, n, reply, &nreply);
	telnet_encode(&tn, in, n, out);
	free(buf);
	free(reply);
	free(out);
}

#elif defined(FUZZ_KEY)
/* ---- a key's line: what is taken is written again as a line that says the same ---- */

#define SECRET	"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
static const struct seed seeds[] = {
	S("btconsole-key-v1 any " SECRET),
	S("btconsole-key-v1 nanopi-7 " SECRET " box=AA:BB:CC:00:11:67\n"),
	S("btconsole-key-v1 pair " SECRET " box=AA:BB:CC:00:11:67 client=C0:11:22:33:44:5F/static\r\n"),
	S("btconsole-link-key-v1 service AAECAwQFBgcICQoLDA0ODw== box=AA:BB:CC:00:11:67 client=AA:BB:CC:00:22:AB"),
	S("btconsole-master-key-v1 " SECRET),
	S(" client=aa:bb:cc:00:22:ab"),
	S("/static"),
	S(" "),
};

static void setup(void)
{
}

static void one(const uint8_t *in, size_t n)
{
	struct lk_key k, again;
	const char *why = NULL;
	char line[LK_LINE_MAX];
	uint8_t m[LK_SECRET], m2[LK_SECRET];
	size_t len;

	if (lk_master_parse((const char *)in, n, m, &why) == 0) {
		len = lk_master_line(m, line, &why);
		if (!len || len != strlen(line) || lk_master_parse(line, len, m2, &why) < 0 || memcmp(m, m2, sizeof(m)))
			abort();
	} else if (!why) {
		abort();
	}
	why = NULL;
	if (lk_parse((const char *)in, n, &k, &why) < 0) {
		if (!why)
			abort();
		return;
	}
	len = lk_line(&k, line, &why);
	if (!len || len != strlen(line) || lk_parse(line, len, &again, &why) < 0 || memcmp(&k, &again, sizeof(k)))
		abort();
}

#else
/* ---- the forwarding control channel: the box's side, a client's lines ---- */

struct options opt;
enum backend backend;
bdaddr_t own_addr;

int bonded_key(const bdaddr_t *local, const char *peer, int le)
{
	(void)local; (void)peer; (void)le;
	return 1;
}

#ifdef CTL_TEST
static int t_off_air;
#endif

int on_air(void)
{
#ifdef CTL_TEST
	return !t_off_air;
#else
	return 1;
#endif
}

int console_prefetch(const struct console_io *io)
{
	(void)io;
	return 0;
}

const char *control_path(const char *given)
{
	(void)given;
#ifdef CTL_TEST
	return SYSCONFDIR "/run/control";
#else
	return "/nonexistent/btconsole-fuzz/control";
#endif
}

#ifdef CTL_TEST
/* ctl-test (below) sets what the fuzzer leaves to chance: the passkey, the link, the password's answer */
static int t_enrol, t_enrolled, t_sc = 1, t_mitm, t_pw_right, t_pw_checks, t_pw_hold;
#endif

int enrol_required(void)
{
#ifdef CTL_TEST
	return t_enrol;
#else
	return rnd() % 8 == 0;
#endif
}

int enrol_check(const char *address)
{
	(void)address;
#ifdef CTL_TEST
	return t_enrolled;
#else
	return rnd() % 2;
#endif
}

int link_kernel(int dev, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li)
{
	(void)dev; (void)local; (void)peer; (void)li;
	return -1;
}

void link_socket(int fd, struct link_info *li)
{
	(void)fd; (void)li;
#ifdef CTL_TEST
	li->encrypted = 1;
	li->sc = t_sc;
	li->cipher = t_sc ? CIPHER_CCM : CIPHER_E0;
	li->mitm = t_mitm;
	li->keysize = 16;
#endif
}

void link_keys(const char *storage, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li)
{
	(void)storage; (void)local; (void)peer; (void)li;
}

void link_local(int fd, struct link_info *li)
{
	(void)fd; (void)li;
}

void cipher_watch_all(void)
{
}

void link_add_addr(char *out, size_t len, const bdaddr_t *local)
{
	size_t n = strlen(out);

	(void)local;
	snprintf(out + n, len - n, " addr=AA:BB:CC:DD:EE:00");
}

int pubkey_enabled;

int index_address(uint16_t index, bdaddr_t *ba)
{
	(void)index; (void)ba;
	return -1;
}

/* the account is fine, as far as a key goes: what a key login asks next is the user's authorized_keys */
int passwd_account(const char *shadow, const char *user, int for_password, char *hash, size_t hlen, char *why,
		   size_t wlen)
{
	(void)shadow; (void)user; (void)hash; (void)hlen;
#ifdef CTL_TEST
	(void)why; (void)wlen; (void)for_password;
	return 1;
#endif
	if (for_password)
		snprintf(why, wlen, "no passwords in a fuzzer");
	return !for_password;
}

pid_t passwd_check_async(const char *user, const char *pw, int *fd)
{
	(void)user; (void)pw; (void)fd;
#ifdef CTL_TEST
	{	/* the answer as passwd.c's child writes it, there to read at once */
		int p[2];

		if (pipe(p) < 0)
			return -1;
		t_pw_checks++;
		if (write(p[1], t_pw_right ? "1" : "0wrong password", t_pw_right ? 1 : 15) < 0) { }
		close(p[1]);
		*fd = p[0];
		{	/* a pid of our own for the checker: the channel may kill it when it closes */
			pid_t c = fork();

			if (c == 0)
				_exit(0);
			return c;
		}
	}
#endif
	errno = ENOSYS;
	return -1;	/* no password is checked here: nothing is forked */
}

int peers_forward_open(const char *addr, int le, char *why, size_t len)
{
	(void)addr; (void)le;
#ifdef CTL_TEST
	(void)why; (void)len;
	return 0;
#endif
	snprintf(why, len, "no forwards in a fuzzer");
	return -1;
}

void peers_forward_closed(const char *addr, int le)
{
	(void)addr; (void)le;
}

static const struct seed seeds[] = {
	S("auth want=L user=root key=AAAAC3NzaC1lZDI1NTE5AAAAIK0wmN/Cr3JXqmLW7u+g9pTh+wyqDHpSQEIQczXkVx9q"),
	S("auth want=LR user=nobody explicit=1 key=AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBEPoTq8RZ1IhK22VpApX3OK9OpXcy"
	  "/r+cdOtvxyp8USMX2Os8hkuidQNY7g+A2feiK3fWRIXdYHuTABoxfJ83ew="),
	S("auth want=R user=someone"),
	S("auth want=LR rev=2 user=root key=AAAAC3NzaC1lZDI1NTE5AAAAIK0wmN/Cr3JXqmLW7u+g9pTh+wyqDHpSQEIQczXkVx9q"),
	S("auth want=L rev=2 user=nobody"),
	S("auth via=00112233445566778899aabbccddeeff"),
	S("auth none"),
	S("auth key=AAAAC3NzaC1lZDI1NTE5AAAAIK0wmN/Cr3JXqmLW7u+g9pTh+wyqDHpSQEIQczXkVx9q"),
	S("auth sig=AAAAC3NzaC1lZDI1NTE5AAAAQGq8Gq0bqLq3Zb5Yt0m0bLq3Zb5Yt0m0bLq3Zb5Yt0m0bLq3Zb5Yt0m0bLq3Zb5Yt0m0bLq3Zb5Yt0m0bLq3Zb4="),
	S("auth password=aHVudGVyMg=="),
	S("open 1 tcp 80"),
	S("open 2 udp 53 4097"),
	S("open 4294967295 tcp 65535 0x1001"),
	S("listen 3 tcp 8080"),
	S("accepted 5"),
	S("refuse 5 nothing listens there"),
	S("end 5 123456789012"),
	S("reset 0x80"),
	S("pong"),
	S("ping"),
};

static struct ctl ctl;
static int far = -1;	/* the client's end of the channel: what the box says goes here, unread */

static void setup(void)
{
	is_server = 1;
	pubkey_enabled = 1;
}

/* An input is up to three lines, on a channel that has just opened or is logged in already. */
static void one(const uint8_t *in, size_t n)
{
	char line[LINE_MAX], drain[4096];
	size_t i, len, start = 0;
	int sp[2], lines;

	if (ctl.fd <= 0 || ctl.dead || rnd() % 8 == 0) {
		if (ctl.fd > 0) {
			close(ctl.fd);
			close(far);
		}
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) < 0)
			exit(2);
		memset(&ctl, 0, sizeof(ctl));	/* as on_accept() */
		ctl.used = 1;
		ctl.fd = sp[0];
		far = sp[1];
		ctl.rfcomm = rnd() % 2;
		ctl.le = !ctl.rfcomm && rnd() % 2;
		ctl.pw_fd = -1;
		snprintf(ctl.peer, sizeof(ctl.peer), "AA:BB:CC:DD:EE:FF");
		if (rnd() % 3 == 0) {	/* logged in: -L only, so that nothing listens; the access list refuses the rest */
			ctl.login = LG_IN;
			ctl.want_l = 1;
			snprintf(ctl.a.user, sizeof(ctl.a.user), "nobody");
		}
	}
	for (lines = 0; lines < 3 && start <= n && !ctl.dead; lines++) {
		len = n - start;
		if (lines < 2 && len > 1 && rnd() % 2)
			len = rnd() % len;
		if (len > sizeof(line) - 1)
			len = sizeof(line) - 1;
		for (i = 0; i < len; i++)	/* a line is what ctl_read() hands over: no newline, no NUL */
			line[i] = in[start + i] == '\n' || !in[start + i] ? ' ' : (char)in[start + i];
		line[len] = 0;
		ctl_request(&ctl, line);
		start += len + 1;
	}
	while (read(far, drain, sizeof(drain)) > 0)
		;
}
#endif

#ifdef CTL_TEST
/*
 * ctl-test (make check): the box's side of the forwarding control channel, with a client's lines
 * as a client sends them, and what the box must and must not answer. The same harness as the
 * fuzzer, with an access list of its own under SYSCONFDIR (the Makefile points that into tests/).
 */
#include <sys/stat.h>

static int fails, checks;
static char heard[8192];

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n  the box said: %s\n", heard); } } while (0)

static void access_file(const char *text)
{
	FILE *f;

	mkdir(SYSCONFDIR, 0700);
	mkdir(SYSCONFDIR "/btconsole", 0700);
	mkdir(SYSCONFDIR "/run", 0700);
	mkdir(SYSCONFDIR "/run/logins", 0700);
	f = fopen(ACCESS_FILE, "w");
	if (!f) {
		perror(ACCESS_FILE);
		exit(2);
	}
	fputs(text, f);
	fclose(f);
}

/* A new control channel from PEER, as on_accept() leaves it. */
static struct ctl *channel(const char *peer)
{
	struct ctl *k = &ctls[0];
	int sp[2];

	if (k->fd > 0) {
		if (k->pw_fd >= 0)
			close(k->pw_fd);
		close(k->fd);
		close(far);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) < 0)
		exit(2);
	memset(k, 0, sizeof(*k));
	k->used = 1;
	k->fd = sp[0];
	far = sp[1];
	k->pw_fd = -1;
	snprintf(k->peer, sizeof(k->peer), "%s", peer);
	return k;
}

/* The client's LINE to the box; what the box answers is in heard[] (every line of it). */
static const char *tell(struct ctl *k, const char *line)
{
	ssize_t n;
	size_t have = 0;

	ctl_request(k, line);
	if (k->login == LG_CHECKING && k->pw_fd >= 0 && !t_pw_hold)
		on_pw(k->pw_fd, POLLIN, k);	/* the password check's answer is there already */
	while (have < sizeof(heard) - 1 && (n = read(far, heard + have, sizeof(heard) - 1 - have)) > 0)
		have += (size_t)n;
	heard[have] = 0;
	return heard;
}

#define MAC	"AA:BB:CC:DD:EE:01"
#define OTHER	"AA:BB:CC:DD:EE:02"
#define THIRD	"AA:BB:CC:DD:EE:03"
#define PW	"auth password=aHVudGVyMg=="

int main(void)
{
	struct ctl *k;
	int i;

	is_server = 1;
	pubkey_enabled = 1;
	access_file(MAC "   remco   forward=22/tcp\n"
		    MAC "   ops\n"
		    MAC "   admin   sc mitm forward=22/tcp\n"
		    OTHER "   kim\n");

	/* nothing before a login */
	k = channel(MAC);
	tell(k, "open 1 tcp 22");
	CHECK(strstr(heard, "no 1 not logged in") && !strstr(heard, "ok 1"), "open before any login");
	tell(k, "listen 2 tcp 8080");
	CHECK(strstr(heard, "no 2 not logged in"), "listen before any login");
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	tell(k, "open 1 tcp 22");
	CHECK(strstr(heard, "no 1 not logged in") && k->login != LG_IN, "open while the login is under way");

	/* the link is said first, then the password is asked; a right one logs in, with a token before "auth ok" */
	t_pw_right = 1;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	CHECK(!strncmp(heard, "link ", 5) && strstr(heard, "addr="), "rev=2: the link report comes first");
	CHECK(!strstr(heard, "auth ok") && k->login != LG_IN, "no key, no password yet: not logged in");
	CHECK(strstr(heard, "auth password") && k->login == LG_PASSWORD && strstr(heard, "link ") < strstr(heard, "auth password"),
	      "no key offered: the password is asked, after the link report");
	tell(k, PW);
	CHECK(k->login == LG_IN && strstr(heard, "token ") && strstr(heard, "auth ok") &&
	      strstr(heard, "token ") < strstr(heard, "auth ok"), "a right password: the token, then auth ok");
	CHECK(strlen(k->token) == 32, "a token of 128 bits");
	{	/* the token is good once, for that user, from that device */
		char token[40];

		snprintf(token, sizeof(token), "%s", k->token);
		CHECK(!forward_token_use(OTHER, "remco", token), "the token: not from another device");
		CHECK(!forward_token_use(MAC, "ops", token), "the token: not for another user");
		CHECK(!forward_token_use(MAC, "remco", "00112233445566778899aabbccddeeff"), "the token: not a guess");
		CHECK(forward_token_use(MAC, "remco", token), "the token: its own console");
		CHECK(!forward_token_use(MAC, "remco", token), "the token: once");
	}
	/* logged in: only the ports on the user's own line */
	tell(k, "open 3 tcp 23");
	CHECK(strstr(heard, "no 3 ") && !strstr(heard, "ok 3"), "a port that isn't on the line");
	tell(k, "open 4 udp 22");
	CHECK(strstr(heard, "no 4 ") && !strstr(heard, "ok 4"), "the port over UDP, which the line doesn't give");
	/* a client from before the revision gets no link line and no token */
	k = channel(MAC);
	tell(k, "auth want=L user=remco");
	CHECK(!strstr(heard, "link "), "rev 1: no link line");
	tell(k, PW);
	CHECK(k->login == LG_IN && !strstr(heard, "token ") && strstr(heard, "auth ok"), "rev 1: logged in, no token");

	/* a user with no forward= gets -R's login, and no port of -L's */
	k = channel(MAC);
	tell(k, "auth want=R rev=2 user=ops");
	tell(k, PW);
	CHECK(k->login == LG_IN, "ops logs in for -R");
	tell(k, "open 5 tcp 22");
	CHECK(strstr(heard, "no 5 ") && !strstr(heard, "ok 5"), "ops has no forward=: no port");

	/* a user who isn't on the device's lines, a device with nothing to forward */
	k = channel(MAC);
	tell(k, "auth want=R rev=2 user=kim");
	CHECK(strstr(heard, "auth refused") && k->login == LG_REFUSED && t_pw_checks == 3, "kim isn't allowed from this device");
	tell(k, PW);
	CHECK(k->login == LG_REFUSED && t_pw_checks == 3, "and a password sent all the same isn't looked at");
	k = channel(OTHER);
	tell(k, "auth want=L rev=2 user=kim");
	CHECK(strstr(heard, "auth refused") && !strstr(heard, "link "), "-L from a device with no forward=: refused at once");

	/* sc and mitm on the user's line, before the password is asked */
	t_sc = 1, t_mitm = 0;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=admin");
	CHECK(strstr(heard, "auth refused") && strstr(heard, "better pairing") && !strstr(heard, "auth password"),
	      "admin's line has mitm: no password asked over Just Works");
	t_mitm = 1;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=admin");
	CHECK(strstr(heard, "auth password"), "admin over an authenticated pairing");
	t_mitm = 0;

	/* the enrolment passkey gates the forwards */
	t_enrol = 1, t_enrolled = 0;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	CHECK(strstr(heard, "auth refused") && strstr(heard, "enrolled") && !strstr(heard, "link "),
	      "not enrolled: refused before anything else");
	t_enrolled = 1;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	CHECK(!strstr(heard, "auth refused"), "enrolled: on to the login");
	t_enrol = 0;

	/* wrong passwords are counted by device, over its channels: after three, none is checked for a while */
	t_pw_right = 0;
	t_pw_checks = 0;
	for (i = 0; i < 3; i++) {
		k = channel(OTHER);
		tell(k, "auth want=R rev=2 user=kim");
		tell(k, PW);
		CHECK(strstr(heard, "auth no wrong password") && k->login == LG_PASSWORD, "wrong password %d: asked again", i + 1);
	}
	CHECK(t_pw_checks == 3, "three passwords were checked");
	t_pw_right = 1;
	k = channel(OTHER);
	tell(k, "auth want=R rev=2 user=kim");
	tell(k, PW);
	CHECK(strstr(heard, "auth refused too many wrong passwords") && t_pw_checks == 3 && k->login != LG_IN,
	      "after three wrong ones even the right password isn't looked at");
	k = channel(MAC);
	tell(k, "auth want=R rev=2 user=ops");
	tell(k, PW);
	CHECK(k->login == LG_IN, "another device isn't held up by it");

	/* another user's right password doesn't clear the count of the wrong ones for this user */
	t_pw_right = 0;
	for (i = 0; i < 2; i++) {
		k = channel(MAC);
		tell(k, "auth want=L rev=2 user=remco");
		tell(k, PW);
	}
	t_pw_right = 1;
	k = channel(MAC);
	tell(k, "auth want=R rev=2 user=ops");
	tell(k, PW);
	CHECK(k->login == LG_IN, "ops, with the right password, between remco's wrong ones");
	t_pw_right = 0;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	tell(k, PW);
	CHECK(strstr(heard, "auth no wrong password"), "remco's third wrong one");
	t_pw_right = 1;
	t_pw_checks = 0;
	k = channel(MAC);
	tell(k, "auth want=L rev=2 user=remco");
	tell(k, PW);
	CHECK(strstr(heard, "auth refused too many wrong passwords") && !t_pw_checks,
	      "ops' login in between didn't buy remco's guesser three more");

	/* a check the client doesn't wait for (it hangs up before the answer) is a wrong one */
	access_file(MAC "   remco   forward=22/tcp\n" THIRD "   kim\n");
	t_pw_hold = 1;
	for (i = 0; i < 3; i++) {
		k = channel(THIRD);
		tell(k, "auth want=R rev=2 user=kim");
		tell(k, PW);
		CHECK(k->login == LG_CHECKING, "a password being checked");
		if (i == 0) {	/* and meanwhile no second one from the device, on another channel */
			struct ctl *k2 = &ctls[1];
			int sp[2];

			if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) < 0)
				exit(2);
			memset(k2, 0, sizeof(*k2));
			k2->used = 1;
			k2->fd = sp[0];
			k2->pw_fd = -1;
			snprintf(k2->peer, sizeof(k2->peer), THIRD);
			ctl_request(k2, "auth want=R rev=2 user=kim");
			ctl_request(k2, PW);
			CHECK(k2->login == LG_REFUSED && t_pw_checks == 1, "one password of a device at a time");
			close(sp[0]);
			close(sp[1]);
			k2->used = 0;
		}
		ctl_close(k);
		k->fd = -1;
		close(far);
		far = -1;
	}
	t_pw_hold = 0;
	k = channel(THIRD);
	tell(k, "auth want=R rev=2 user=kim");
	tell(k, PW);
	CHECK(strstr(heard, "auth refused too many wrong passwords") && k->login != LG_IN,
	      "three checks abandoned count as three wrong passwords");

	if (system("rm -rf '" SYSCONFDIR "'") != 0) { }
	if (fails) {
		printf("ctl-test: %d of %d checks FAILED\n", fails, checks);
		return 1;
	}
	printf("ok    ctl (%d checks)\n", checks);
	return 0;
}
#else
int main(int argc, char **argv)
{
	unsigned long inputs = argc > 1 ? strtoul(argv[1], NULL, 0) : 200000, i;
	uint8_t work[IN_MAX];

	if (argc > 2) {
		rng ^= strtoull(argv[2], NULL, 0) * 0x9e3779b97f4a7c15ULL;
		if (!rng)
			rng = 1;
		/* first, and unbuffered: a fault further on has to be made again from this */
		fprintf(stderr, "fuzz-" NAME ": seed %s\n", argv[2]);
	}
	setup();
	for (i = 0; i < inputs; i++) {
		size_t n = make_input(seeds, sizeof(seeds) / sizeof(seeds[0]), work);
		uint8_t *in = malloc(n ? n : 1);

		memcpy(in, work, n);
		one(in, n);
		free(in);
	}
	printf("fuzz-" NAME ": %lu inputs, no fault\n", inputs);
	return 0;
}
#endif
