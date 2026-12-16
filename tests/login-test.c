// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The box's login checks: the /etc/shadow formats (crypt.c) and rules (passwd.c), authorized_keys
 * as sshd reads it (pubkey.c), and a signed login (auth.c). Run by make check, from the top of the
 * tree, on Linux.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "auth.h"
#include "crypt.h"
#include "enrol.h"
#include "passwd.h"
#include "pubkey.h"
#include "sshkey.h"
#include "util.h"
#include "vendor/monocypher/monocypher-ed25519.h"

#ifndef STATE_DIR
#define STATE_DIR "tests/tries-test.d"
#endif

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static char dir[] = "/tmp/login-test.XXXXXX";

static void put(const char *path, const char *text, mode_t mode)
{
	FILE *f = fopen(path, "w");

	fputs(text, f);
	fclose(f);
	chmod(path, mode);
}

static void test_crypt(void)
{
	/* openssl passwd -1/-5/-6, and Drepper's own vectors */
	static const struct { const char *key, *hash; } v[] = {
		{ "correct horse", "$1$saltsalt$NuzA7WTAelpl95xgBGWN60" },
		{ "", "$1$ab$rn6aQS/o7141mj179E/zA." },
		{ "correct horse", "$5$saltsalt$myjXcpMpE2Ofk7fj9hqyNYSn6lmWG4Mqnjx.KIRRr4/" },
		{ "x", "$5$rounds=1000$abcdefgh$u9otfMRaLa8naphuhy/dT1CAmGtji1ACymPmfnH5lv7" },
		{ "Hello world!", "$5$saltstring$5B8vYYiY.CVt1RlTTf8KbXBH3hsxY/GNooZaBBGWEc5" },
		{ "Hello world!", "$5$rounds=10000$saltstringsaltst$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA" },
		{ "correct horse", "$6$saltsalt$hRM5XZ86KXEw9UOmjigeVqFgULtFB2sgpC9lXQDfMib3Zgw7mEiUvBJI2EplzfAqxL5Vvwp2scFtv/uamSo5z0" },
	};
	char out[CRYPT_MAX];
	size_t i;

	for (i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		CHECK(crypt_any(v[i].key, v[i].hash, out, sizeof(out)) == 0 && !strcmp(out, v[i].hash), "%s: %s", v[i].hash, out);
		CHECK(crypt_check(v[i].key, v[i].hash) == 1, "check %s", v[i].hash);
		CHECK(crypt_check("wrong", v[i].hash) == 0, "wrong key for %s", v[i].hash);
	}
	CHECK(crypt_check("x", "$y$j9T$abc$def") == -1, "yescrypt isn't ours");
	CHECK(crypt_check("x", "abJnggxhB/yWI") == -1, "nor DES");
}

static void test_shadow(void)
{
	char path[64], why[300], hash[200], text[2048];
	long today = (long)(time(NULL) / 86400);

	snprintf(path, sizeof(path), "%s/shadow", dir);
	snprintf(text, sizeof(text),
		 "root:$1$saltsalt$NuzA7WTAelpl95xgBGWN60:19000:0:99999:7:::\n"
		 "locked:!$1$saltsalt$NuzA7WTAelpl95xgBGWN60:19000:0:99999:7:::\n"
		 "nopass:*:19000:0:99999:7:::\n"
		 "empty::19000:0:99999:7:::\n"
		 "expired:$1$saltsalt$NuzA7WTAelpl95xgBGWN60:19000:0:99999:7::%ld:\n"
		 "change:$1$saltsalt$NuzA7WTAelpl95xgBGWN60:0:0:99999:7:::\n"
		 "aged:$1$saltsalt$NuzA7WTAelpl95xgBGWN60:%ld:0:30:7:::\n"
		 "yes:$y$j9T$abc$def:19000:0:99999:7:::\n"
		 "last:$5$saltsalt$myjXcpMpE2Ofk7fj9hqyNYSn6lmWG4Mqnjx.KIRRr4/:19000::::::",
		 today - 1, today - 60);
	put(path, text, 0600);
	CHECK(passwd_shadow_check(path, "root", "correct horse", why, sizeof(why)) == 1, "root: %s", why);
	CHECK(passwd_shadow_check(path, "root", "wrong", why, sizeof(why)) == 0 && strstr(why, "wrong password"), "root wrong: %s", why);
	CHECK(passwd_shadow_check(path, "locked", "correct horse", why, sizeof(why)) == 0 && strstr(why, "locked"), "locked: %s", why);
	CHECK(passwd_account(path, "locked", 0, NULL, 0, why, sizeof(why)) == 0, "locked: no key either");
	CHECK(passwd_account(path, "nopass", 0, NULL, 0, why, sizeof(why)) == 1, "*: a key is fine");
	CHECK(passwd_account(path, "nopass", 1, hash, sizeof(hash), why, sizeof(why)) == 0, "*: no password");
	CHECK(passwd_shadow_check(path, "empty", "", why, sizeof(why)) == 0 && strstr(why, "no password"), "empty: %s", why);
	CHECK(passwd_account(path, "expired", 0, NULL, 0, why, sizeof(why)) == 0 && strstr(why, "expired"), "expired: %s", why);
	CHECK(passwd_shadow_check(path, "change", "correct horse", why, sizeof(why)) == 0 && strstr(why, "change"), "change: %s", why);
	CHECK(passwd_account(path, "change", 0, NULL, 0, why, sizeof(why)) == 1, "change: a key is fine");
	CHECK(passwd_shadow_check(path, "aged", "correct horse", why, sizeof(why)) == 0 && strstr(why, "expired"), "aged: %s", why);
	CHECK(passwd_shadow_check(path, "yes", "x", why, sizeof(why)) == -1 && strstr(why, "can't check"), "yescrypt: %s", why);
	CHECK(passwd_shadow_check(path, "last", "correct horse", why, sizeof(why)) == 1, "the last line, no newline: %s", why);
	CHECK(passwd_shadow_check(path, "nobody-here", "x", why, sizeof(why)) == 0, "no such user");
	CHECK(passwd_shadow_check(path, "roo", "correct horse", why, sizeof(why)) == 0, "a prefix of a name isn't it");
}

static void test_authorized_keys(void)
{
	char home[64], ssh[80], keys[96], text[1024], why[400], where[300], *pub;
	struct sshkey k, other;
	struct authkey_opts o;
	FILE *f;
	size_t n;

	f = fopen("tests/sshkey/ed25519.pub", "r");
	n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
	if (f)
		fclose(f);
	text[n] = 0;
	text[strcspn(text, "\n")] = 0;
	pub = strdup(text);
	CHECK(authkeys_line(pub, &k, &o) == 1, "the test key");
	f = fopen("tests/sshkey/ecdsa.pub", "r");
	n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
	if (f)
		fclose(f);
	text[n] = 0;
	CHECK(authkeys_line(text, &other, &o) == 1, "the other key");

	snprintf(home, sizeof(home), "%s/home", dir);
	snprintf(ssh, sizeof(ssh), "%s/.ssh", home);
	snprintf(keys, sizeof(keys), "%s/authorized_keys", ssh);
	mkdir(home, 0755);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == 0, "no .ssh: nothing");
	mkdir(ssh, 0700);
	snprintf(text, sizeof(text), "# mine\nrestrict %s\n", pub);
	put(keys, text, 0600);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == 1 &&
	      strstr(where, "authorized_keys:2"), "found (%s)", where);
	CHECK(pubkey_file(keys, getuid(), home, &other, &o, where, sizeof(where), why, sizeof(why)) == 0, "another key");
	CHECK(pubkey_file(keys, getuid() + 1, home, &k, &o, where, sizeof(where), why, sizeof(why)) == -1 ||
	      getuid() == 0, "someone else's file");
	chmod(keys, 0620);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == -1 && strstr(why, "modes"),
	      "group-writable file (%s)", why);
	chmod(keys, 0600);
	chmod(ssh, 0770);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == -1 && strstr(why, ".ssh"),
	      "group-writable .ssh (%s)", why);
	chmod(ssh, 0700);
	chmod(home, 0757);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == -1,
	      "world-writable home (%s)", why);
	chmod(home, 0755);
	snprintf(text, sizeof(text), "command=\"/bin/date\" %s\n", pub);
	put(keys, text, 0600);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == -1 && strstr(why, "command"),
	      "command= is skipped (%s)", why);
	snprintf(text, sizeof(text), "from=\"10.0.0.1\" %s\nno-touch-required %s\n", pub, pub);
	put(keys, text, 0600);
	CHECK(pubkey_file(keys, getuid(), home, &k, &o, where, sizeof(where), why, sizeof(why)) == 1 &&
	      strstr(where, ":2") && o.no_touch_required, "a skipped line, then a good one (%s)", where);
	free(pub);
}

/* A signed login, as a client makes it: the ssh signature blob, in base64. */
static void sign(const uint8_t secret[64], const char *purpose, const uint8_t *nonce, const char *box, const char *user,
		 char *out, size_t len)
{
	uint8_t data[512], sig[64], blob[128];
	size_t dl = auth_signed_data(purpose, nonce, box, user, data, sizeof(data)), bl;

	crypto_ed25519_sign(sig, secret, data, dl);
	bl = sshput_cstring(blob, 0, sizeof(blob), "ssh-ed25519");
	bl = sshput_string(blob, bl, sizeof(blob), sig, sizeof(sig));
	b64_encode(blob, bl, out, len);
}

static void test_auth(void)
{
	uint8_t seed[32] = { 1, 2, 3 }, secret[64], pub[32], blob[128];
	char offer[400], b64[300], reply[200], why[300], sig[200], nonce_hex[80];
	struct auth a;
	size_t bl;
	int i;

	crypto_ed25519_key_pair(secret, pub, seed);
	bl = sshput_cstring(blob, 0, sizeof(blob), "ssh-ed25519");
	bl = sshput_string(blob, bl, sizeof(blob), pub, 32);
	b64_encode(blob, bl, b64, sizeof(b64));

	memset(&a, 0, sizeof(a));
	snprintf(offer, sizeof(offer), "user=remco explicit=1 key=%s", b64);
	CHECK(auth_offer(&a, offer, why, sizeof(why)) == 1 && a.explicit && !strcmp(a.user, "remco"), "an offer: %s", why);
	CHECK(auth_offer(&a, "user=root key=AAAA", why, sizeof(why)) == -1, "another user, later");
	memset(&a, 0, sizeof(a));
	CHECK(auth_offer(&a, "user=remco explicit=0", why, sizeof(why)) == 0 && !a.explicit, "no key");
	CHECK(auth_offer(&a, "user=-rf key=x", why, sizeof(why)) == -1, "not a user name");
	CHECK(auth_offer(&a, "user=remco key=AAAAB3NzaC1yc2EAAAADAQABAAABAQ==", why, sizeof(why)) == -1, "RSA");

	memset(&a, 0, sizeof(a));
	auth_offer(&a, offer, why, sizeof(why));
	auth_challenge(&a, "AA:BB:CC:DD:EE:FF", reply, sizeof(reply));
	CHECK(auth_field(reply, "nonce", nonce_hex, sizeof(nonce_hex)) && strlen(nonce_hex) == 64 &&
	      strstr(reply, "addr=AA:BB:CC:DD:EE:FF"), "challenge: %s", reply);
	sign(secret, "console", a.nonce, "aa:bb:cc:dd:ee:ff", "remco", sig, sizeof(sig));
	CHECK(auth_check(&a, "console", "AA:BB:CC:DD:EE:FF", sig, why, sizeof(why)) == 1, "signed: %s", why);
	CHECK(auth_check(&a, "console", "AA:BB:CC:DD:EE:FF", sig, why, sizeof(why)) == 0, "once per challenge");

	static const struct { const char *purpose, *box, *user; } wrong[] = {
		{ "forward", "AA:BB:CC:DD:EE:FF", "remco" },
		{ "console", "AA:BB:CC:DD:EE:00", "remco" },
		{ "console", "AA:BB:CC:DD:EE:FF", "root" },
	};
	for (i = 0; i < 3; i++) {
		auth_challenge(&a, "AA:BB:CC:DD:EE:FF", reply, sizeof(reply));
		sign(secret, wrong[i].purpose, a.nonce, wrong[i].box, wrong[i].user, sig, sizeof(sig));
		CHECK(auth_check(&a, "console", "AA:BB:CC:DD:EE:FF", sig, why, sizeof(why)) == 0, "signed for %s %s %s",
		      wrong[i].purpose, wrong[i].box, wrong[i].user);
	}
	auth_challenge(&a, "AA:BB:CC:DD:EE:FF", reply, sizeof(reply));
	sign(secret, "console", a.nonce, "AA:BB:CC:DD:EE:FF", "remco", sig, sizeof(sig));
	auth_challenge(&a, "AA:BB:CC:DD:EE:FF", reply, sizeof(reply));
	CHECK(auth_check(&a, "console", "AA:BB:CC:DD:EE:FF", sig, why, sizeof(why)) == 0, "the last challenge's signature");
	auth_challenge(&a, "AA:BB:CC:DD:EE:FF", reply, sizeof(reply));
	sign(secret, "console", a.nonce, "AA:BB:CC:DD:EE:FF", "remco", sig, sizeof(sig));
	a.deadline = now_ms() - 1;
	CHECK(auth_check(&a, "console", "AA:BB:CC:DD:EE:FF", sig, why, sizeof(why)) == 0 && strstr(why, "after"), "too late");
}

/* Wrong secrets, counted by device over its sessions (enrol.h); the state directory is tests/tries-test.d. */
static void test_tries(void)
{
	static const char dev[] = "AA:BB:CC:DD:EE:01", other[] = "AA:BB:CC:DD:EE:02";

	if (system("rm -rf '" STATE_DIR "'")) { }
	CHECK(tries_wait("password", dev) == 0, "tries: nothing counted yet");
	tries_wrong("password", dev, "kim");
	tries_wrong("password", dev, "kim");
	CHECK(tries_wait("password", dev) == 0, "tries: two wrong ones, no wait");
	tries_wrong("password", dev, "kim");
	CHECK(tries_wait("password", dev) > 25 && tries_wait("password", dev) <= 30, "tries: the third, 30 s (%ld)",
	      tries_wait("password", dev));
	CHECK(tries_wait("passkey", dev) == 0 && tries_wait("password", other) == 0,
	      "tries: by kind and by device");
	tries_wrong("password", dev, "kim");
	CHECK(tries_wait("password", dev) > 55 && tries_wait("password", dev) <= 60, "tries: the fourth, twice as long (%ld)",
	      tries_wait("password", dev));
	{
		int i;

		for (i = 0; i < 20; i++)
			tries_wrong("password", dev, "kim");
	}
	CHECK(tries_wait("password", dev) > 590 && tries_wait("password", dev) <= 600, "tries: ten minutes at most (%ld)",
	      tries_wait("password", dev));
	tries_right("password", dev, "kim");
	CHECK(tries_wait("password", dev) == 0, "tries: a right one, and the count is gone");
	/* another user's right password doesn't forgive the wrong ones for this one */
	tries_wrong("password", dev, "root");
	tries_wrong("password", dev, "root");
	tries_right("password", dev, "kim");
	tries_wrong("password", dev, "root");
	CHECK(tries_wait("password", dev) > 0, "tries: kim's right password doesn't clear the count of root's wrong ones");
	tries_right("password", dev, "root");
	CHECK(tries_wait("password", dev) == 0, "tries: root's own does");
	tries_wrong("password", dev, "root");
	tries_wrong("password", dev, "kim");
	tries_wrong("password", dev, "root");
	tries_right("password", dev, "root");
	CHECK(tries_wait("password", dev) > 0, "tries: wrong ones for two users: neither's right password clears them");
	tries_right("password", dev, "root");
	if (system("rm -rf '" STATE_DIR "'")) { }
	/* a record from a clock that has since gone back doesn't count */
	{
		FILE *f;

		tries_wrong("password", dev, "kim");	/* makes the directory */
		f = fopen(STATE_DIR "/tries/password.AA-BB-CC-DD-EE-01", "w");
		if (f) {
			fprintf(f, "9 %lld %lld 0 kim\n", (long long)time(NULL) + 86400, (long long)time(NULL) + 86400 + 600);
			fclose(f);
		}
		CHECK(f && tries_wait("password", dev) == 0, "tries: a wait written by a clock a day ahead isn't kept");
	}
	/* what a device is called stays a file name inside the directory */
	CHECK(tries_wrong("passkey", "../../etc/x", "-") == 0 && access(STATE_DIR "/tries/passkey.------e-c--", F_OK) == 0 &&
	      access("tests/etc", F_OK) != 0, "tries: a device's name stays inside the directory");
	if (system("rm -rf '" STATE_DIR "'")) { }
}

int main(void)
{
	char cmd[128];

	if (!mkdtemp(dir))
		return 1;
	test_crypt();
	test_shadow();
	test_authorized_keys();
	test_auth();
	test_tries();
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd)) { }
	printf("login-test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
