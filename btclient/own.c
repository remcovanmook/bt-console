// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * btclient on a machine where no bluetoothd and no btconsole serve looks after the Bluetooth
 * adapter. Then btclient does what is needed, through btshare, the library for programs that
 * share an adapter with no daemon in charge: it joins the adapter (which switches it on and loads
 * the keys of earlier pairings into the kernel), and with -S scans and with -P pairs.
 *
 * btshare keeps to rules that let other programs use the adapter at the same time, and its
 * helper lets the members of a group do all this without being root (its docs/DESIGN.md).
 *
 * The keys are in btshare's directory, /var/lib/btshare, for every program that uses it;
 * bluetoothd's directory is read too. The kernel keeps the keys after btclient has gone.
 *
 * Where bluetoothd or btconsole serve has the adapter, the join is refused and nothing is
 * touched: the keys are in the kernel already, and pairing is that program's business.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <btshare.h>

#include "btclient.h"

#define SCAN_MS		5000
#define PAIR_MS		45000	/* btshare gives a pairing three tries of five seconds, then the channel 30 */
#define MAX_FOUND	16

static struct bts *joined;
static int channel = -1;	/* the channel that came with the pairing */

int own_setup(int index, const char *store)
{
	char name[32] = "btclient-", adapter[16] = "hci";
	struct bts_config c = { .name = name, .adapter = adapter, .key_dir = store };

	name[9 + put_num(name + 9, (unsigned)getpid())] = 0;
	adapter[3 + put_num(adapter + 3, (unsigned)index)] = 0;
	joined = bts_join(&c);
	if (joined)
		return OWN_OURS;
	if (errno == EADDRINUSE)
		return OWN_THEIRS;
	if (errno == EPERM && !store)
		return OWN_NOT_ROOT;
	say("btclient: ", bts_why(), "\n", NULL);
	return OWN_FAILED;
}

void own_leave(void)
{
	if (joined)
		bts_leave(joined);
	joined = NULL;
}

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* Let btshare work until MS have passed or *DONE is set. */
static void run(long ms, const int *done)
{
	struct pollfd p = { .fd = bts_fd(joined), .events = POLLIN };
	long end = now_ms() + ms, left;

	while (!(done && *done) && (left = end - now_ms()) > 0)
		if (poll(&p, 1, (int)left) > 0)
			bts_dispatch(joined);
}

/* ---- scanning ---- */

/* The boxes a scan found: btconsole serve advertises the Nordic UART Service. */
static struct {
	int n, stop;
	const char *want;	/* stop at a box of exactly this name */
	struct {
		char address[18];
		int random, rssi;
		char name[40];
	} dev[MAX_FOUND];
} scan;

/* 6e400001-b5a3-f393-e0a9-e50e24dcca9e, as it is in an advertisement: the last byte first */
static const uint8_t nus_uuid[16] = { 0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
				      0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e };

static void found(struct bts_item *item, const struct bts_found *d, void *user)
{
	const unsigned char *name = NULL;
	size_t i, k, nl = 0;
	int box = 0, at;

	for (i = 0; i + 1 < d->data_len && d->data[i]; i += d->data[i] + 1u) {
		const unsigned char *v = d->data + i + 2;
		size_t vl = d->data[i] - 1u;

		if (i + 1 + d->data[i] > d->data_len)
			break;
		if (d->data[i + 1] == 0x06 || d->data[i + 1] == 0x07)	/* 128-bit service UUIDs */
			for (k = 0; k + 16 <= vl; k += 16)
				box |= !memcmp(v + k, nus_uuid, 16);
		if (d->data[i + 1] == 0x08 || d->data[i + 1] == 0x09) {	/* its name, shortened or whole */
			name = v;
			nl = vl;
		}
	}
	for (at = 0; at < scan.n && strcmp(scan.dev[at].address, d->address); at++)
		;
	if (at == scan.n) {	/* new: only a box; one known already may send its name apart */
		if (!box || scan.n == MAX_FOUND)
			return;
		memset(&scan.dev[at], 0, sizeof(scan.dev[at]));
		strcpy(scan.dev[at].address, d->address);
		scan.dev[at].random = d->random;
		scan.n++;
	}
	scan.dev[at].rssi = d->rssi;
	if (name) {
		if (nl > sizeof(scan.dev[at].name) - 1)
			nl = sizeof(scan.dev[at].name) - 1;
		for (k = 0; k < nl; k++)	/* the device's words, on our terminal */
			scan.dev[at].name[k] = name[k] < 0x20 || name[k] == 0x7f ? '?' : (char)name[k];
		scan.dev[at].name[nl] = 0;
		if (scan.want && !strcmp(scan.dev[at].name, scan.want))
			scan.stop = 1;
	}
}

int own_scan(const char *name, bdaddr_t *addr, int *type)
{
	struct bts_spec spec = { .kind = BTS_SCAN, .scan = { .active = 1, .found = found } };
	struct bts_item *it;
	int i, hit = -1, hits = 0;

	memset(&scan, 0, sizeof(scan));
	scan.want = name;
	it = bts_add(joined, &spec);
	if (!it) {
		say("btclient: the scan: ", bts_why(), "\n", NULL);
		return -1;
	}
	run(SCAN_MS, &scan.stop);
	bts_remove(it);

	if (!name) {
		for (i = 0; i < scan.n; i++) {
			char line[96], num[12], *p = line;
			size_t n;

			memcpy(p, scan.dev[i].address, 17);
			p += 17;
			memcpy(p, "  ", 2);
			p += 2;
			if (scan.dev[i].rssi < 0) {
				*p++ = '-';
				n = put_num(num, (unsigned)-scan.dev[i].rssi);
			} else
				n = put_num(num, (unsigned)scan.dev[i].rssi);
			memcpy(p, num, n);
			p += n;
			memcpy(p, " dBm  ", 6);
			p += 6;
			n = strlen(scan.dev[i].name);
			memcpy(p, scan.dev[i].name, n);
			p += n;
			if (scan.dev[i].random) {
				memcpy(p, "  (random address: -r)", 22);
				p += 22;
			}
			*p++ = '\n';
			write_full(STDOUT_FILENO, line, (size_t)(p - line));
		}
		if (!scan.n)
			say("btclient: no btconsole box in range\n", NULL);
		return 0;
	}
	/* the name itself, else a part of it that only one box has */
	for (i = 0; i < scan.n; i++)
		if (!strcmp(scan.dev[i].name, name)) {
			hit = i;
			hits = 1;
			break;
		}
	if (hit < 0 && strlen(name) >= 3)
		for (i = 0; i < scan.n; i++)
			if (strstr(scan.dev[i].name, name)) {
				hit = i;
				hits++;
			}
	if (hits != 1) {
		say("btclient: ", name, hits ? ": more than one box in range has that in its name (btclient -S lists them)\n" :
		    ": no box of that name in range (btclient -S lists them)\n", NULL);
		return -1;
	}
	parse_addr(scan.dev[hit].address, addr);
	*type = scan.dev[hit].random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;
	return 0;
}

/* ---- pairing ---- */

static int pair_done, pair_errno;

static void connected(struct bts *b, int fd, void *user)
{
	channel = fd;
	pair_errno = fd < 0 ? errno : 0;
	pair_done = 1;
}

/*
 * Pair with PEER (TYPE: BDADDR_*), and open its console channel while at it: an L2CAP PSM over
 * LE, an RFCOMM channel over classic Bluetooth. 0 when the devices are paired; the channel, if
 * it opened too, is own_channel()'s. -1: said why.
 */
int own_pair(const bdaddr_t *peer, int type, int number)
{
	char address[18];
	struct bts_target t = { .address = address, .random = type == BDADDR_LE_RANDOM,
				.transport = type == BDADDR_BREDR ? BTS_RFCOMM : BTS_L2CAP, .number = (unsigned)number,
				.security = BTS_SEC_ENCRYPTED, .pair = 1, .done = connected };

	*put_addr(address, peer->b) = 0;
	pair_done = 0;
	if (bts_connect(joined, &t) < 0) {
		say("btclient: ", bts_why(), "\n", NULL);
		return -1;
	}
	run(PAIR_MS, &pair_done);
	if (channel >= 0)
		return 0;
	/* refused, or no answer: the pairing; anything else: the channel, with the pairing made */
	if (!pair_done || pair_errno == EACCES || pair_errno == EHOSTUNREACH) {
		say("btclient: ", pair_done ? bts_why() : "the pairing did not end", "\n", NULL);
		return -1;
	}
	return 0;
}

/* The key groups in <DIR>/<adapter>/<PEER>/info: OWN_KEY_* bits, 0: no such file, -1: not ours to read. */
static int keys_in(const char *dir, const char *peer)
{
	char path[256], text[4096];
	const char *adapter = bts_adapter(joined);
	size_t dl = strlen(dir), al = adapter ? strlen(adapter) : 0;
	ssize_t n;
	int fd, have = 0;

	if (!al || dl + al + 17 + 8 > sizeof(path))
		return 0;
	memcpy(path, dir, dl);
	path[dl] = '/';
	memcpy(path + dl + 1, adapter, al);
	path[dl + 1 + al] = '/';
	memcpy(path + dl + 2 + al, peer, 17);
	memcpy(path + dl + 2 + al + 17, "/info", 6);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno == EACCES ? -1 : 0;
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	text[n] = 0;
	if (strstr(text, "[LinkKey]"))
		have |= OWN_KEY_CLASSIC;
	if (strstr(text, "LongTermKey]"))	/* also Peripheral- and, older, SlaveLongTermKey */
		have |= OWN_KEY_LE;
	return have;
}

int own_knows(const bdaddr_t *peer, const char *store)
{
	char address[18];
	int ours, theirs;

	if (!joined)
		return -1;
	*put_addr(address, peer->b) = 0;
	ours = keys_in(store ? store : DEFAULT_STORE, address);
	theirs = keys_in("/var/lib/bluetooth", address);	/* btshare loads bluetoothd's too */
	if (ours < 0 || theirs < 0)
		return ours > 0 ? ours : theirs > 0 ? theirs : -1;
	return ours ? ours : theirs;	/* as btshare loads them: a device's keys from the first directory that has it */
}

int own_channel(void)
{
	int fd = channel;

	channel = -1;
	return fd;
}
