// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * minigatt without a radio: src/minigatt.c built into this program, its functions called
 * directly, the kernel's management socket played by a process that answers every command with
 * success. tests/minigatt.sh builds and runs it. What it can't show: anything about a real link.
 *
 * The expected values come from bluetoothd: the hash its "attributes" file holds for the test
 * box's table, and the sizes of its SDP answers in the capture of a Mac connecting to it.
 */
#define main minigatt_main
#define HANDLE_FILE handle_file
static char handle_file[600];
#include "../src/minigatt.c"
#include "../src/access.h"
#undef main

static int fails;
static char dir[512];

#define CHECK(name, cond) do { if (cond) printf("ok    %s\n", name); else { printf("FAIL  %s\n", name); fails++; } } while (0)

static int file_has(const char *path, const char *text)
{
	char buf[8192] = "";
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = 0;
	fclose(f);
	return strstr(buf, text) != NULL;
}

/* The kernel: Command Complete, success, for every command; what was asked goes to a log. */
static int fake_mgmt(void)
{
	int sv[2];

	socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
	if (fork() == 0) {
		uint8_t req[1024], rsp[64];
		char path[600];
		FILE *log;
		ssize_t n;

		close(sv[0]);
		snprintf(path, sizeof(path), "%s/mgmt.log", dir);
		while ((n = read(sv[1], req, sizeof(req))) >= 6) {
			log = fopen(path, "a");
			fprintf(log, "0x%04x", req[0] | req[1] << 8);
			if ((req[0] | req[1] << 8) == 0x003e)	/* the advertisement: its parameters too */
				for (int i = 6; i < n; i++)
					fprintf(log, "%s%02x", i == 6 ? " " : "", req[i]);
			fprintf(log, "\n");
			fclose(log);
			memset(rsp, 0, sizeof(rsp));
			rsp[0] = 0x01;			/* Command Complete */
			rsp[2] = req[2]; rsp[3] = req[3];
			rsp[4] = 3 + 32;
			rsp[6] = req[0]; rsp[7] = req[1];
			if (write(sv[1], rsp, 6 + 3 + 32) < 0)
				break;
		}
		_exit(0);
	}
	close(sv[1]);
	return sv[0];
}

static size_t event(uint8_t *buf, unsigned ev, const void *p, size_t len)
{
	buf[0] = ev; buf[1] = ev >> 8; buf[2] = 0; buf[3] = 0; buf[4] = len; buf[5] = len >> 8;
	memcpy(buf + 6, p, len);
	return 6 + len;
}

static const uint8_t mac[6] = { 0xfb, 0xd2, 0xe0, 0xdf, 0x91, 0x20 };	/* 20:91:DF:E0:D2:FB */
#define MAC "20:91:DF:E0:D2:FB"

static void test_keys(void)
{
	uint8_t ev[128], p[64];
	char info[700], v[64];
	struct ltk k;

	snprintf(info, sizeof(info), "%s/%s/%s/info", storage, adapter_str, MAC);
	/* a file as bluetoothd left it: what minigatt doesn't know must stay */
	info_set(MAC, "General", "Name", "Remco's MacBook Pro");
	info_set(MAC, "General", "Services", "00001101-0000-1000-8000-00805f9b34fb;");
	info_set(MAC, "DeviceID", "Vendor", "76");

	/* New Link Key: store hint, address, type, key, PIN length */
	memset(p, 0, sizeof(p));
	p[0] = 1;
	memcpy(p + 1, mac, 6);
	p[7] = BDADDR_BREDR;
	p[8] = 7;
	memset(p + 9, 0xab, 16);
	mgmt_event(ev, event(ev, 0x0009, p, 26));
	/* New Long Term Key: we are the peripheral */
	memset(&k, 0, sizeof(k));
	memcpy(k.addr, mac, 6);
	k.addr[6] = BDADDR_LE_PUBLIC;
	k.type = 2;
	k.enc_size = 16;
	k.rand = htole64(12345678901234ULL);
	memset(k.val, 0xcd, 16);
	p[0] = 1;
	memcpy(p + 1, &k, sizeof(k));
	mgmt_event(ev, event(ev, 0x000a, p, 1 + sizeof(k)));
	/* New IRK: store hint, the private address, then the identity and the key */
	memset(p, 0, sizeof(p));
	p[0] = 1;
	memcpy(p + 7, mac, 6);
	p[13] = BDADDR_LE_PUBLIC;
	memset(p + 14, 0xef, 16);
	mgmt_event(ev, event(ev, 0x0018, p, 30));
	/* a key for a resolvable private address: of no use later, so not stored */
	memset(&k, 0, sizeof(k));
	memcpy(k.addr, "\x11\x22\x33\x44\x55\x66", 6);	/* top bits 01: resolvable */
	k.addr[6] = BDADDR_LE_RANDOM;
	p[0] = 1;
	memcpy(p + 1, &k, sizeof(k));
	mgmt_event(ev, event(ev, 0x000a, p, 1 + sizeof(k)));

	CHECK("keys: link key as bluetoothd stores it", file_has(info, "[LinkKey]\nKey=ABABABABABABABABABABABABABABABAB\nType=7\nPINLength=0\n"));
	CHECK("keys: long-term key, peripheral", file_has(info, "[PeripheralLongTermKey]\nKey=CDCDCDCDCDCDCDCDCDCDCDCDCDCDCDCD\nAuthenticated=2\nEncSize=16\nEDiv=0\nRand=12345678901234\n"));
	CHECK("keys: ... and its old name too", file_has(info, "[SlaveLongTermKey]\nKey=CDCD"));
	CHECK("keys: identity key", file_has(info, "[IdentityResolvingKey]\nKey=EFEFEFEFEFEFEFEFEFEFEFEFEFEFEFEF"));
	CHECK("keys: address type", file_has(info, "AddressType=public"));
	CHECK("keys: the rest of the file kept", file_has(info, "Services=00001101-0000-1000-8000-00805f9b34fb;") &&
	      file_has(info, "[DeviceID]\nVendor=76"));
	snprintf(v, sizeof(v), "%s/%s/66:55:44:33:22:11", storage, adapter_str);
	CHECK("keys: none kept for a private address", access(v, F_OK) < 0);

	n_lk = n_ltk = n_irk = 0;
	load_keys();
	CHECK("keys: read back", n_lk == 1 && n_ltk == 1 && n_irk == 1);
	CHECK("keys: read back as the kernel takes them", lks[0].type == 7 && lks[0].val[0] == 0xab && !ltks[0].central &&
	      ltks[0].type == 2 && le64toh(ltks[0].rand) == 12345678901234ULL && ltks[0].addr[6] == BDADDR_LE_PUBLIC);
	CHECK("keys: bonded", bonded(MAC) && has_keys(MAC, 0) && has_keys(MAC, BDADDR_LE_PUBLIC));

	/* Device Connected: address, type, flags (4), EIR length (2), EIR with the complete name */
	memset(p, 0, sizeof(p));
	memcpy(p, mac, 6);
	p[11] = 10;
	memcpy(p + 13, "\x09\x09New name", 10);
	mgmt_event(ev, event(ev, 0x000b, p, 23));
	CHECK("keys: a bonded device's new name, as bluetoothd stores it", file_has(info, "Name=New name\n"));
	memcpy(p, "\x01\x02\x03\x04\x05\x06", 6);
	mgmt_event(ev, event(ev, 0x000b, p, 23));
	snprintf(v, sizeof(v), "%s/%s/06:05:04:03:02:01", storage, adapter_str);
	CHECK("keys: ... and no file for a device that isn't bonded", access(v, F_OK) < 0);
}

/* What minigatt answered the kernel's question with: the opcode of the last command it sent. */
static char last[128];

static unsigned last_command(void)
{
	char path[600], line[128] = "";
	FILE *f;

	usleep(100000);
	snprintf(path, sizeof(path), "%s/mgmt.log", dir);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f))
		strcpy(last, line);
	if (f)
		fclose(f);
	return strtoul(last, NULL, 0);
}

static void test_pairing(void)
{
	uint8_t ev[64], p[16] = { 0 };

	memcpy(p, "\x01\x02\x03\x04\x05\x06", 6);	/* a device with no keys */
	p[7] = 1;					/* "just works" */
	mgmt_event(ev, event(ev, 0x000f, p, 12));
	CHECK("pairing: refused outside pairing mode", last_command() == 0x001d);
	pair_until = now_ms() + 60000;
	mgmt_event(ev, event(ev, 0x000f, p, 12));
	CHECK("pairing: accepted in pairing mode", last_command() == 0x001c);
	memcpy(p, mac, 6);
	mgmt_event(ev, event(ev, 0x000f, p, 12));
	CHECK("pairing: a device with keys doesn't pair again", last_command() == 0x001d);
	mgmt_event(ev, event(ev, 0x000e, p, 7));
	CHECK("pairing: no PIN", last_command() == 0x0017);
	pairing_done("01:02:03:04:05:06");
	CHECK("pairing: closes at the first pairing, and nothing to advertise without bleconsole serve",
	      !pair_until && last_command() == 0x0006);
	nus_at = 1;
	advertise(0);
	last_command();
	/* bluetoothd's of bleconsole serve's: flags connectable and local name, the UUID alone, no scan response */
	CHECK("pairing: the advertisement bluetoothd makes", !strcmp(last, "0x003e 0141000000000000001200"
	      "1107" "9ecadc240ee5a9e093f3a3b50100406e\n"));
	adv_name = "i1340P console";	/* --name: bluetoothd puts it in the scan response, no local-name flag */
	advertise(0);
	last_command();
	CHECK("pairing: ... with --name", !strcmp(last, "0x003e 0101000000000000001210" "1107"
	      "9ecadc240ee5a9e093f3a3b50100406e" "0f0969313334305020636f6e736f6c65\n"));
	adv_name = NULL;
	nus_at = 0;
}

static const char *hex(const uint8_t *p, size_t n)
{
	static char s[600];
	size_t i;

	for (i = 0; i < n && i < 290; i++)
		sprintf(s + 2 * i, "%02x", p[i]);
	return s;
}

static void test_gatt(void)
{
	FILE *f;

	snprintf(handle_file, sizeof(handle_file), "%s/ble-handle", dir);
	f = fopen(handle_file, "w");
	fprintf(f, "81\n");
	fclose(f);
	ll_privacy = 1;
	dev_name = "i1340P";
	n_attr = 0; last_end = 0;
	build_table();
	CHECK("gatt: without bleconsole serve, GAP, GATT and Device Information", last_end == 0x14 && !nus_at);
	nus_table();
	CHECK("gatt: GAP 0x0001-0x0007, GATT 0x0008-0x0011, DIS 0x0012-0x0014",
	      tab[0].h == 1 && tab[0].end == 7 && tab[7].h == 8 && tab[7].end == 0x11 && h_sc == 0x0a &&
	      tab[find(0x12)].kind == A_SVC && tab[find(0x12)].end == 0x14);
	CHECK("gatt: the UART service where bluetoothd put it", tab[find(0x51)].kind == A_SVC && last_end == 0x58 && h_tx == 0x55);
	CHECK("gatt: bluetoothd's database hash for this table", !strcmp(hex(db_hash, 16), "fe38ef04f146e6f5b0244a61aa2d29fb"));

	ll_privacy = 0;
	unlink(handle_file);
	n_attr = 0; last_end = 0;
	build_table();
	nus_table();
	CHECK("gatt: without LL Privacy GAP has 5 handles, and the rest follow", tab[0].end == 5 && tab[find(6)].kind == A_SVC &&
	      tab[find(0x10)].kind == A_SVC && tab[find(0x13)].kind == A_SVC);
	ll_privacy = 1;
	f = fopen(handle_file, "w");
	fprintf(f, "81\n");
	fclose(f);
	n_attr = 0; last_end = 0;
	build_table();
	nus_table();
}

/* One ATT request on a connection whose other end is ours; the response. */
static size_t att(struct conn *c, int peer, const uint8_t *req, size_t n, uint8_t *rsp)
{
	ssize_t got;

	att_pdu(c, req, n);
	got = recv(peer, rsp, 600, MSG_DONTWAIT);
	return got < 0 ? 0 : got;
}

static void test_att(void)
{
	struct conn c = { .sess = -1, .mtu = 23 };
	char info_path[700];
	uint8_t rsp[600];
	int sv[2];
	size_t n;

	snprintf(info_path, sizeof(info_path), "%s/%s/%s/info", storage, adapter_str, MAC);
	socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
	c.fd = sv[0];
	strcpy(c.peer, MAC);
	n = att(&c, sv[1], (uint8_t[]){ 0x02, 0x05, 0x02 }, 3, rsp);
	CHECK("att: MTU 517, as bluetoothd", n == 3 && rsp[1] == 0x05 && rsp[2] == 0x02 && c.mtu == 517);
	n = att(&c, sv[1], (uint8_t[]){ 0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28 }, 7, rsp);
	CHECK("att: the primary services", n == 2 + 3 * 6 && !strcmp(hex(rsp, n), "1106010007000018080011000118120014000a18"));
	n = att(&c, sv[1], (uint8_t[]){ 0x08, 0x01, 0x00, 0x05, 0x00, 0x00, 0x2a }, 7, rsp);
	CHECK("att: the name by its type", n == 2 + 2 + 6 && !memcmp(rsp + 4, "i1340P", 6));
	n = att(&c, sv[1], (uint8_t[]){ 0x0a, 0x0f, 0x00 }, 3, rsp);
	CHECK("att: the database hash", n == 17 && !strcmp(hex(rsp + 1, 16), "fe38ef04f146e6f5b0244a61aa2d29fb"));
	n = att(&c, sv[1], (uint8_t[]){ 0x0a, 0x53, 0x00 }, 3, rsp);
	CHECK("att: the PSM needs encryption", n == 5 && rsp[0] == 0x01 && rsp[4] == 0x0f);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x56, 0x00, 0x01, 0x00 }, 5, rsp);
	CHECK("att: subscribing needs encryption", n == 5 && rsp[4] == 0x0f && c.sess < 0);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x03, 0x00, 'x' }, 4, rsp);
	CHECK("att: the name can't be written", n == 5 && rsp[4] == 0x03);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x0b, 0x00, 0x02, 0x00 }, 5, rsp);
	CHECK("att: Service Changed indications on", n == 1 && rsp[0] == 0x13 && c.sc_ccc == 2);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x0d, 0x00, 0x01 }, 4, rsp);
	CHECK("att: client features", n == 1 && c.cli_feat == 1);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x0d, 0x00, 0x00 }, 4, rsp);
	CHECK("att: ... which a client can't take back", n == 5 && rsp[4] == 0x13);
	n = att(&c, sv[1], (uint8_t[]){ 0x0a, 0x99, 0x00 }, 3, rsp);
	CHECK("att: no such handle", n == 5 && rsp[4] == 0x01);
	drop(&c, "test over");
	CHECK("att: a bonded device's subscription is kept", info_get(MAC, "ServiceChanged", "CCC_LE", (char[8]){ 0 }, 8) == 0);
	close(sv[1]);

	socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
	c = (struct conn){ .fd = sv[0], .sess = -1, .mtu = 517, .bredr = 1 };
	strcpy(c.peer, MAC);
	n = att(&c, sv[1], (uint8_t[]){ 0x12, 0x0b, 0x00, 0x02, 0x00 }, 5, rsp);
	drop(&c, "test over");
	CHECK("att: over classic, kept apart, as bluetoothd", n == 1 && file_has(info_path, "CCC_BR/EDR=2"));
	close(sv[1]);
}

/* An SDP request; the response's attribute byte count (or record count for a search), or -code. */
static long sdp(const uint8_t *req, size_t n, uint8_t *rsp, size_t *len)
{
	memset(rsp, 0, 16);
	*len = sdp_request(7, 672, req, n, rsp);
	if (rsp[0] == 0x01)
		return -(rsp[5] << 8 | rsp[6]);
	return rsp[5] << 8 | rsp[6];
}

#define ATTRS(h)	0x04, 0, 1, 0, 14, 0, (h) >> 16, (h) >> 8 & 0xff, (h) & 0xff, 1, 0, 0x35, 5, 0x0a, 0, 0, 0xff, 0xff, 0

static void test_sdp(void)
{
	static const uint8_t spp[] = { 0x75, 0, 1, 0, 0x4f, 0,
		0x35, 0x4c,
		0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,
		0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 22,
		0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,
		0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x00,
		0x09, 0x01, 0x00, 0x25, 0x0b, 'S', 'e', 'r', 'i', 'a', 'l', ' ', 'P', 'o', 'r', 't',
		0x09, 0x01, 0x01, 0x25, 0x09, 'b', 't', 'c', 'o', 'n', 's', 'o', 'l', 'e' };
	uint8_t rsp[1100], whole[1024], req[64];
	size_t len, got = 0;
	long r;

	n_recs = 0;
	next_rec = 0x10000;
	sdp_records();
	gatt_record(tab[nus_at].h, tab[nus_at].end, tab[nus_at].uuid, 16, NULL, -2);	/* bleconsole serve's */
	r = sdp(spp, sizeof(spp), rsp, &len);	/* as btconsole serve registers it on /run/sdp */
	CHECK("sdp: btconsole's record registered", rsp[0] == 0x76 && len == 4 && rsp[8] == 0x05);
	/* the sizes of bluetoothd's answers to a Mac, in the capture */
	CHECK("sdp: the server's own record (0x0000-0x0201)",
	      sdp((uint8_t[]){ 0x04, 0, 1, 0, 14, 0, 0, 0, 0, 1, 0, 0x35, 5, 0x0a, 0, 0, 2, 1, 0 }, 19, rsp, &len) == 34);
	CHECK("sdp: GAP's record, as bluetoothd's", sdp((uint8_t[]){ ATTRS(0x10001) }, 19, rsp, &len) == 165);
	CHECK("sdp: GATT's record", sdp((uint8_t[]){ ATTRS(0x10002) }, 19, rsp, &len) == 90);
	CHECK("sdp: Device Information's record", sdp((uint8_t[]){ ATTRS(0x10003) }, 19, rsp, &len) == 83);
	CHECK("sdp: btconsole's Serial Port record", sdp((uint8_t[]){ ATTRS(0x10005) }, 19, rsp, &len) == 86);
	CHECK("sdp: the Device ID record", sdp((uint8_t[]){ ATTRS(0x10000) }, 19, rsp, &len) == 74);
	r = sdp((uint8_t[]){ 0x02, 0, 2, 0, 8, 0x35, 3, 0x19, 0x12, 0x00, 0, 48, 0 }, 13, rsp, &len);
	CHECK("sdp: search for PnP finds Device ID", r == 1 && rsp[9] == 0 && rsp[10] == 1 && rsp[11] == 0 && rsp[12] == 0);
	r = sdp((uint8_t[]){ 0x02, 0, 2, 0, 8, 0x35, 3, 0x19, 0x01, 0x00, 0, 48, 0 }, 13, rsp, &len);
	CHECK("sdp: search for L2CAP: the four GATT services and the Serial Port", r == 5);
	r = sdp((uint8_t[]){ 0x06, 0, 3, 0, 16, 0x35, 6, 0x19, 0x11, 0x1f, 0x19, 0x01, 0x00, 0, 0xff, 0x35, 3, 0x09, 0, 4, 0 },
		21, rsp, &len);
	CHECK("sdp: a Mac's search for hands-free: nothing", r == 2 && rsp[7] == 0x35 && rsp[8] == 0);
	r = sdp((uint8_t[]){ 0x06, 0, 4, 0, 16, 0x35, 6, 0x19, 0x11, 0x01, 0x19, 0x01, 0x00, 0, 0xff, 0x35, 3, 0x09, 0, 4, 0 },
		21, rsp, &len);
	CHECK("sdp: a Mac's search for the Serial Port: channel 22", r == 21 && rsp[7 + 20] == 22);
	CHECK("sdp: a record that isn't there", sdp((uint8_t[]){ ATTRS(0x20000) }, 19, rsp, &len) == -2);
	CHECK("sdp: nonsense", sdp((uint8_t[]){ 0x04, 0, 1, 0, 1, 0 }, 6, rsp, &len) == -3);

	/* an answer too big for one response, put together again from the pieces */
	memcpy(req, (uint8_t[]){ 0x06, 0, 5, 0, 15, 0x35, 3, 0x19, 0x01, 0x00, 0, 60, 0x35, 5, 0x0a, 0, 0, 0xff, 0xff, 0 }, 20);
	for (;;) {
		r = sdp(req, 20 + req[19], rsp, &len);
		if (r <= 0 || got + r > sizeof(whole))
			break;
		memcpy(whole + got, rsp + 7, r);
		got += r;
		if (!rsp[7 + r])
			break;
		memcpy(req + 19, rsp + 7 + r, 9);	/* the continuation state, as it came */
		req[4] = 15 + 8;
	}
	CHECK("sdp: continuation", r > 0 && got > 400 && whole[0] == 0x36 && (size_t)(3 + (whole[1] << 8 | whole[2])) == got);
	req[19] = 8; memset(req + 20, 0x77, 8);
	req[4] = 23;
	CHECK("sdp: a continuation state we didn't give", sdp(req, 28, rsp, &len) == -5);

	r = sdp((uint8_t[]){ 0x79, 0, 6, 0, 4, 0, 1, 0, 5 }, 9, rsp, &len);
	CHECK("sdp: btconsole's record removed", rsp[0] == 0x80 && rsp[6] == 0 && sdp((uint8_t[]){ ATTRS(0x10005) }, 19, rsp, &len) == -2);
}

/* bleconsole serve, under minigatt: the service while it asks */
static void test_serve(void)
{
	char req[] = "--name\ni1340P console\n--psm\n0\n--\n/bin/cat\n\n", bad[] = "--insecure\n\n", reply[128];
	uint8_t base_hash[16], rsp[64];
	int sv[2], cs[2], i;
	size_t len;
	ssize_t n;

	for (i = 0; i < MAX_CONNS; i++)
		conns[i].fd = conns[i].sess = -1;
	n_attr = 0; last_end = 0; nus_at = 0;
	build_table();
	memcpy(base_hash, db_hash, 16);
	n_recs = 0; next_rec = 0x10000;
	sdp_records();
	socketpair(AF_UNIX, SOCK_SEQPACKET, 0, cs);
	conns[0] = (struct conn){ .fd = cs[0], .sess = -1, .mtu = 23, .sc_ccc = 2 };
	strcpy(conns[0].peer, MAC);

	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	serve_start(sv[0], bad);
	memset(reply, 0, sizeof(reply));
	n = read(sv[1], reply, sizeof(reply) - 1);
	CHECK("serve: --insecure isn't for minigatt", n > 0 && !strncmp(reply, "error --insecure", 16) && !nus_at);
	close(sv[1]);

	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	serve_start(sv[0], req);
	memset(reply, 0, sizeof(reply));
	n = read(sv[1], reply, sizeof(reply) - 1);
	CHECK("serve: on, with its options", n > 0 && !strcmp(reply, "serving i1340P console\n") && serve_client == sv[0] &&
	      !psm && command && !strcmp(command[0], "/bin/cat") && !command[1]);
	CHECK("serve: the service where bluetoothd put it, no PSM", tab[nus_at].h == 0x51 && tab[nus_at].end == 0x56 && h_tx == 0x53);
	n = recv(cs[1], rsp, sizeof(rsp), MSG_DONTWAIT);
	CHECK("serve: Service Changed for its handles", n == 7 && !strcmp(hex(rsp, 7), "1d0a0051005600"));
	last_command();
	CHECK("serve: advertising under its name", !strcmp(last, "0x003e 0101000000000000001210" "1107"
	      "9ecadc240ee5a9e093f3a3b50100406e" "0f0969313334305020636f6e736f6c65\n"));
	CHECK("serve: its SDP record", sdp((uint8_t[]){ 0x02, 0, 2, 0, 8, 0x35, 3, 0x19, 0x01, 0x00, 0, 48, 0 }, 13, rsp, &len) == 4);

	serve_start(sv[1], (char[]){ "\n" });
	CHECK("serve: once at a time", serve_client == sv[0]);	/* and that closed sv[1] */
	serve_stop("test");
	n = recv(cs[1], rsp, sizeof(rsp), MSG_DONTWAIT);
	CHECK("serve: off: Service Changed again", n == 7 && !strcmp(hex(rsp, 7), "1d0a0051005600"));
	CHECK("serve: off: the table and its hash as before", !nus_at && last_end == 0x14 && !memcmp(db_hash, base_hash, 16) &&
	      serve_client < 0);
	CHECK("serve: off: no advertisement, no SDP record", last_command() == 0x003f &&
	      sdp((uint8_t[]){ 0x02, 0, 2, 0, 8, 0x35, 3, 0x19, 0x01, 0x00, 0, 48, 0 }, 13, rsp, &len) == 3);
	conns[0].fd = -1;
	close(cs[0]);
	close(cs[1]);
}

static void test_remove(void)
{
	char path[700], cache[700];
	FILE *f;
	int sv[2];
	char reply[128] = "";

	snprintf(cache, sizeof(cache), "%s/%s/cache", storage, adapter_str);
	mkdir(cache, 0700);
	strcat(cache, "/" MAC);
	f = fopen(cache, "w");
	fprintf(f, "[General]\nName=Remco's MacBook Pro\n\n[ServiceRecords]\n0x10000=3500\n\n[Attributes]\n0001=2800\n");
	fclose(f);
	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	remove_device(sv[0], MAC);
	if (read(sv[1], reply, sizeof(reply) - 1) < 0) { }
	snprintf(path, sizeof(path), "%s/%s/%s", storage, adapter_str, MAC);
	CHECK("remove: the device's directory is gone", access(path, F_OK) < 0);
	CHECK("remove: the cache keeps its name but not its records", file_has(cache, "Name=Remco's MacBook Pro") &&
	      !file_has(cache, "ServiceRecords") && !file_has(cache, "Attributes"));
	CHECK("remove: said so", !strncmp(reply, "removed " MAC, 25));
	CHECK("remove: no longer bonded", !bonded(MAC));
	remove_device(sv[0], MAC);
	memset(reply, 0, sizeof(reply));
	if (read(sv[1], reply, sizeof(reply) - 1) < 0) { }
	CHECK("remove: a device that isn't there", !strncmp(reply, "unknown", 7));
}

/* Run the adapter's setup; the opcodes it sent, in order, into seen. How many. */
static int setup_ops(char seen[64][8])
{
	char path[600], line[128];
	int n = 0;
	long from;
	FILE *f;

	snprintf(path, sizeof(path), "%s/mgmt.log", dir);
	last_command();
	f = fopen(path, "r");
	fseek(f, 0, SEEK_END);
	from = ftell(f);
	fclose(f);
	adapter_setup();
	last_command();
	f = fopen(path, "r");
	fseek(f, from, SEEK_SET);
	while (n < 64 && fgets(line, sizeof(line), f))
		snprintf(seen[n++], 8, "%.6s", line);
	fclose(f);
	return n;
}

static int op_at(char seen[64][8], int n, const char *op)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(seen[i], op))
			return i;
	return -1;
}

/* The adapter's setup: bluetoothd's order, Secure Connections where it can, power on last. */
static void test_setup(void)
{
	char seen[64][8];
	uint8_t buf[64];
	int n;

	sc_supported = 1;
	n = setup_ops(seen);
	CHECK("setup: keys first", n > 3 && !strcmp(seen[0], "0x0012") && !strcmp(seen[2], "0x0030"));
	CHECK("setup: secure connections on", op_at(seen, n, "0x002d") > 2);
	CHECK("setup: power on last", n > 0 && !strcmp(seen[n - 1], "0x0005"));
	sc_supported = 0;
	n = setup_ops(seen);
	CHECK("setup: no secure connections where the adapter has none", op_at(seen, n, "0x002d") < 0 &&
	      n > 0 && !strcmp(seen[n - 1], "0x0005"));

	/* Index Added for this adapter: set it up again; for another one: not */
	adapter_added = 0;
	hci_index = 1;
	mgmt_event(buf, event(buf, 0x0004, NULL, 0));
	CHECK("setup: another adapter added: nothing to do", !adapter_added);
	hci_index = 0;
	mgmt_event(buf, event(buf, 0x0004, NULL, 0));
	CHECK("setup: this adapter added again: set it up", adapter_added);
	adapter_added = 0;
}

/* A link logged up once, however often the kernel says so; again after it went down. */
static void test_links(void)
{
	uint8_t buf[64], ev[13] = { 0xfb, 0xd2, 0xe0, 0xdf, 0x91, 0x20, 0 };

	memset(links, 0, sizeof(links));	/* what the tests before left up */
	CHECK("links: first Device Connected is news", link_change(ev, 1));
	CHECK("links: the same again is not", !link_change(ev, 1) && !link_change(ev, 1));
	ev[6] = 1;
	CHECK("links: the same address over LE is a link of its own", link_change(ev, 1));
	ev[6] = 0;
	mgmt_event(buf, event(buf, 0x000c, ev, 8));
	CHECK("links: up again after Device Disconnected", link_change(ev, 1));
	link_change(ev, 0);
	ev[6] = 1;
	link_change(ev, 0);
}

/* link.c: what the stored keys say, the report, the verdicts, the report in the output. */
static void test_link(void)
{
	struct link_info li, back;
	char path[700], out[300], what[128], why[512];
	struct link_scan ls = { 0 };
	bdaddr_t here, peer;
	size_t n;
	int found = 0;
	FILE *f;

	str2ba("28:A4:4A:34:1A:AB", &here);
	str2ba("20:91:DF:E0:D2:FC", &peer);
	snprintf(path, sizeof(path), "%s/bluetooth/28:A4:4A:34:1A:AB/20:91:DF:E0:D2:FC", dir);
	mkdir(path, 0700);
	strcat(path, "/info");

	f = fopen(path, "w");
	fprintf(f, "[LinkKey]\nKey=00\nType=4\nPINLength=0\n");
	fclose(f);
	li = (struct link_info)LINK_UNKNOWN;
	li.le = 0;
	link_keys(storage, &here, &peer, &li);
	CHECK("link: classic P-192 key: legacy", li.sc == 0 && li.mitm == 0);

	f = fopen(path, "w");
	fprintf(f, "[LinkKey]\nKey=00\nType=7\nPINLength=0\n\n[PeripheralLongTermKey]\nKey=00\nAuthenticated=0\nEncSize=7\n");
	fclose(f);
	li = (struct link_info)LINK_UNKNOWN;
	li.le = 0;
	link_keys(storage, &here, &peer, &li);
	CHECK("link: classic P-256 key: Secure Connections, Just Works", li.sc == 1 && li.mitm == 0 && li.keysize == 0);
	li = (struct link_info)LINK_UNKNOWN;
	li.le = 1;
	link_keys(storage, &here, &peer, &li);
	CHECK("link: the LE key of the same device: legacy, 7 bytes", li.sc == 0 && li.keysize == 7);

	f = fopen(path, "w");
	fprintf(f, "[SlaveLongTermKey]\nKey=00\nAuthenticated=3\nEncSize=16\n");
	fclose(f);
	li = (struct link_info)LINK_UNKNOWN;
	link_keys(storage, &here, &peer, &li);
	CHECK("link: an authenticated P-256 LTK, link type found from it", li.le == 1 && li.sc == 1 && li.mitm == 1 && li.keysize == 16);
	unlink(path);

	link_format(&li, out, sizeof(out));
	CHECK("link: report", !strcmp(out, "link=le encryption=sc keysize=16 mitm=yes"));
	link_parse(out, &back);
	CHECK("link: report read back", back.le == 1 && back.encrypted == 1 && back.sc == 1 && back.mitm == 1 && back.keysize == 16);

	li.encrypted = 1;
	CHECK("link: Secure Connections, 16 bytes: good", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_GOOD &&
	      strstr(what, "Secure Connections"));
	li.keysize = 7;
	CHECK("link: a 7-byte key: weak", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_WEAK && strstr(why, "7 bytes"));
	li.keysize = 16;
	li.sc = 0;
	CHECK("link: legacy LE pairing: weak", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_WEAK && strstr(why, "LE legacy"));
	link_parse("btconsole-pong host=x link=le encryption=none keysize=0 mitm=?", &back);
	link_merge(&li, &back);
	CHECK("link: the far end says not encrypted: that wins", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_NONE);
	li = (struct link_info)LINK_UNKNOWN;
	CHECK("link: nothing known: unsure", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_UNSURE);
	li.encrypted = 1;
	link_parse("btconsole-pong host=x version=v0.2.2 uptime=1 sessions=0", &back);
	link_merge(&li, &back);
	CHECK("link: encrypted, an older server: good, how not known", link_verdict(&li, what, sizeof(what), why, sizeof(why)) == LINK_GOOD &&
	      strstr(what, "not known"));

	/* the report in the output, cut anywhere; other escape sequences pass */
	{
		static const char stream[] = "\033[1m" LINK_OSC "link=le encryption=sc keysize=16 mitm=no\a\033]0;title\a\033[18tlogin: ";
		char got[300] = "";
		size_t i, o = 0, step;

		for (step = 1; step <= 7; step += 3) {
			memset(&ls, 0, sizeof(ls));
			found = 0;
			o = 0;
			for (i = 0; i < sizeof(stream) - 1; i += step) {
				size_t len = sizeof(stream) - 1 - i < step ? sizeof(stream) - 1 - i : step;

				o += link_scan_feed(&ls, stream + i, len, got + o, &found);
			}
			o += link_scan_flush(&ls, got + o);
			got[o] = 0;
			CHECK("link: report found in pieces", found && !strcmp(ls.report, "link=le encryption=sc keysize=16 mitm=no"));
			CHECK("link: the rest passed on as it was", !strcmp(got, "\033[1m\033]0;title\a\033[18tlogin: "));
		}
		memset(&ls, 0, sizeof(ls));
		found = 0;
		n = link_scan_feed(&ls, "\033]btcon", 7, got, &found);
		CHECK("link: a start held back", n == 0 && ls.have == 7);
		n = link_scan_flush(&ls, got);
		CHECK("link: and passed on when nothing follows", n == 7 && !memcmp(got, "\033]btcon", 7));
	}
}

/* The access list (src/access.c): parsing, the first match, users, link needs, and editing. */
static void test_access(void)
{
	char file[600], buf[64];
	struct access_rule r;
	struct link_info sc = { 0, 1, 1, 0, 16 }, legacy = { 0, 1, 0, 0, 16 };
	FILE *f;

	snprintf(file, sizeof(file), "%s/access-test", dir);
	unlink(file);
	CHECK("access: no file lets everyone in", access_lookup(file, "AA:BB:CC:DD:EE:FF", &r) == 1 &&
	      !r.prompt && !r.deny && !r.command[0] && access_user_ok(&r, "root"));
	CHECK("access: no file, nothing in the list", access_describe(file, "AA:BB:CC:DD:EE:FF", buf, sizeof(buf)) == NULL);

	f = fopen(file, "w");
	fputs("# device            users        options\n"
	      "\n"
	      "ab:cd:ef:01:23:45   remco,ops\n"
	      "11:22:33:44:55:66   remco        sc   # only Secure Connections\n"
	      "22:33:44:55:66:77   *            command=/usr/bin/picocom -b 115200 /dev/ttyUSB0  \n"
	      "33:44:55:66:77:88   -\n"
	      "AB:CD:EF:01:23:45   -            # never reached: the first line counts\n"
	      "*                   *,!root\n", f);
	fclose(f);
	CHECK("access: a listed device", access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 && r.prompt &&
	      !r.forced[0] && r.line == 3);
	CHECK("access: its users, and not others", access_user_ok(&r, "remco") && access_user_ok(&r, "ops") &&
	      !access_user_ok(&r, "root") && !access_user_ok(&r, "remc"));
	CHECK("access: one name is forced", access_lookup(file, "11:22:33:44:55:66", &r) == 1 &&
	      !strcmp(r.forced, "remco") && r.sc && !r.mitm);
	CHECK("access: sc wants a Secure Connections link", access_link_ok(&r, &sc, buf, sizeof(buf)) &&
	      !access_link_ok(&r, &legacy, buf, sizeof(buf)));
	{
		struct link_info unknown = LINK_UNKNOWN;
		char why[160];

		CHECK("access: and an unknown link isn't one", !access_link_ok(&r, &unknown, why, sizeof(why)) &&
		      strstr(why, "doesn't say"));
	}
	CHECK("access: command= takes the rest of the line", access_lookup(file, "22:33:44:55:66:77", &r) == 1 &&
	      !r.prompt && !strcmp(r.command, "/usr/bin/picocom -b 115200 /dev/ttyUSB0"));
	CHECK("access: - refuses", access_lookup(file, "33:44:55:66:77:88", &r) == 0 && r.deny && strstr(r.why, "line 6"));
	CHECK("access: * for the rest", access_lookup(file, "99:99:99:99:99:99", &r) == 1 && r.prompt &&
	      access_user_ok(&r, "remco") && !access_user_ok(&r, "root"));
	CHECK("access: names a login wouldn't take aren't users", !access_user_ok(&r, "-froot") &&
	      !access_user_ok(&r, "a b") && !access_user_ok(&r, "") && access_user_ok(&r, "host$"));
	CHECK("access: the list says so", !strcmp(access_describe(file, "33:44:55:66:77:88", buf, sizeof(buf)), "no (refused)") &&
	      !strcmp(access_describe(file, "11:22:33:44:55:66", buf, sizeof(buf)), "remco sc"));

	f = fopen(file, "w");
	fputs("ab:cd:ef:01:23:45   remco\n", f);
	fclose(f);
	CHECK("access: a file without a line for it refuses", access_lookup(file, "99:99:99:99:99:99", &r) == 0 &&
	      strstr(r.why, "not on the access list"));

	f = fopen(file, "w");
	fputs("ab:cd:ef:01:23:45   remco\n"
	      "*                   *\n"
	      "11:22:33:44:55:66   remco  sudo\n", f);
	fclose(f);
	CHECK("access: a bad line anywhere refuses everyone", access_lookup(file, "AB:CD:EF:01:23:45", &r) == 0 &&
	      strstr(r.why, "line 3") && strstr(r.why, "sudo"));
	{
		static const char *bad[] = {
			"ab:cd:ef:01:23:45\n", "ab:cd:ef:01:23   *\n", "ab:cd:ef:01:23:45  !root\n",
			"ab:cd:ef:01:23:45  remco,\n", "ab:cd:ef:01:23:45  -root\n", "ab:cd:ef:01:23:45  remco  command=x\n",
			"ab:cd:ef:01:23:45  *  command=\n", "ab:cd:ef:01:23:45  a;b\n",
			"ab:cd:ef:01:23:45  *  nopasswd\n", "ab:cd:ef:01:23:45  remco,ops  nopasswd\n",
			"ab:cd:ef:01:23:45  *,!root  nopasswd\n", "ab:cd:ef:01:23:45  -  nopasswd\n",
		};
		size_t i;
		int all = 1;

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			f = fopen(file, "w");
			fputs(bad[i], f);
			fclose(f);
			if (access_lookup(file, "AB:CD:EF:01:23:45", &r) != 0 || r.line != 0) {
				printf("      accepted: %s", bad[i]);
				all = 0;
			}
		}
		CHECK("access: lines that don't parse", all);
	}

	/* btconsole devices allow / deny / unlist */
	unlink(file);
	CHECK("access: allow makes the file", access_set(file, "*", "*,!root", NULL) == 0 &&
	      access_set(file, "AB:CD:EF:01:23:45", "remco", "sc") == 0 &&
	      file_has(file, "AB:CD:EF:01:23:45   remco        sc\n*                   *,!root\n"));
	CHECK("access: a device's line goes before *", access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 &&
	      !strcmp(r.forced, "remco") && r.line < 5);
	CHECK("access: allow again replaces it", access_set(file, "ab:cd:ef:01:23:45", "*", "command=/bin/sh") == 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 && !strcmp(r.command, "/bin/sh") && !file_has(file, "remco"));
	CHECK("access: deny", access_set(file, "AB:CD:EF:01:23:45", "-", NULL) == 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 0 && r.deny);
	CHECK("access: unlist", access_unset(file, "AB:CD:EF:01:23:45") == 1 && access_unset(file, "AB:CD:EF:01:23:45") == 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 && access_user_ok(&r, "remco") && !access_user_ok(&r, "root"));
	CHECK("access: nopasswd with one user", access_set(file, "AB:CD:EF:01:23:45", "remco", "sc nopasswd") == 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 && r.nopasswd && r.sc && !strcmp(r.forced, "remco") &&
	      !strcmp(access_describe(file, "AB:CD:EF:01:23:45", buf, sizeof(buf)), "remco sc nopasswd"));
	CHECK("access: and not without one", access_set(file, "AB:CD:EF:01:23:45", "remco,ops", "nopasswd") < 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1 && r.nopasswd);
	CHECK("access: a bad line isn't written", access_set(file, "AB:CD:EF:01:23:45", "a;b", NULL) < 0 &&
	      access_lookup(file, "AB:CD:EF:01:23:45", &r) == 1);
	unlink(file);
}

int main(void)
{
	snprintf(dir, sizeof(dir), "%s", getenv("T") ? getenv("T") : "/tmp/minigatt-test");
	mkdir(dir, 0700);
	snprintf(handle_file, sizeof(handle_file), "%s/ble-handle", dir);
	static char st[600];
	snprintf(st, sizeof(st), "%s/bluetooth", dir);
	storage = st;
	strcpy(adapter_str, "28:A4:4A:34:1A:AB");
	dev_name = "i1340P";
	mgmt = fake_mgmt();

	test_keys();
	test_pairing();
	test_gatt();
	test_att();
	test_sdp();
	test_serve();
	test_remove();
	test_setup();
	test_links();
	test_link();
	test_access();
	printf(fails ? "%d failed\n" : "all passed\n", fails);
	return fails != 0;
}
