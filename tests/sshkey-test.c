// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SSH keys and signatures (src/sshkey.c) against what OpenSSH's ssh-keygen made (tests/sshkey/),
 * and FIDO signatures made here the way an authenticator makes them. Run by make check, from the
 * top of the tree.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clientauth.h"
#include "sha256.h"
#include "sshagent.h"
#include "sshkey.h"
#include "vendor/monocypher/monocypher-ed25519.h"
#include "vendor/uecc/uECC.h"

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define DIR	"tests/sshkey/"

static char *slurp(const char *name)
{
	static char bufs[4][4096];
	static int which;
	char *buf = bufs[which++ % 4];
	FILE *f = fopen(name, "r");
	size_t n = f ? fread(buf, 1, 4095, f) : 0;

	if (f)
		fclose(f);
	buf[n] = 0;
	if (!f)
		printf("can't read %s\n", name);
	return buf;
}

/* A .pub file's key. */
static int pubkey(const char *name, struct sshkey *k)
{
	struct authkey_opts o;

	return authkeys_line(slurp(name), k, &o);
}

/* An armored SSHSIG (ssh-keygen -Y sign): its key, namespace and signature. */
static int unarmor(const char *name, struct sshkey *k, char *ns, size_t nslen, uint8_t *sig, size_t *siglen)
{
	static uint8_t raw[2048];
	char b[4096] = "", *p = slurp(name), *line;
	const uint8_t *s;
	size_t sn;
	uint32_t version;
	int n;
	struct sshbuf buf;

	for (line = strtok(p, "\n"); line; line = strtok(NULL, "\n"))
		if (strncmp(line, "-----", 5))
			strncat(b, line, sizeof(b) - strlen(b) - 1);
	n = b64_decode(b, strlen(b), raw, sizeof(raw));
	if (n < 6 || memcmp(raw, "SSHSIG", 6))
		return -1;
	buf.p = raw + 6;
	buf.n = (size_t)n - 6;
	if (sshbuf_u32(&buf, &version) < 0 || version != 1 || sshbuf_string(&buf, &s, &sn) < 0 ||
	    sshkey_from_blob(s, sn, k) < 0 || sshbuf_string(&buf, &s, &sn) < 0 || sn >= nslen)
		return -1;
	memcpy(ns, s, sn);
	ns[sn] = 0;
	if (sshbuf_string(&buf, &s, &sn) < 0 || sshbuf_cstring_is(&buf, "sha512") < 0 ||
	    sshbuf_string(&buf, &s, &sn) < 0 || buf.n)
		return -1;
	memcpy(sig, s, sn);
	*siglen = sn;
	return 0;
}

/* Does NAME.sig verify, by NAME.pub's key, over MSG in namespace btconsole? */
static int verifies(const char *name, const char *msg)
{
	struct sshkey k, sk;
	char path[128], ns[64];
	uint8_t sig[512], data[256];
	size_t siglen, dl;

	snprintf(path, sizeof(path), DIR "%s.pub", name);
	if (pubkey(path, &k) != 1)
		return -1;
	snprintf(path, sizeof(path), DIR "%s.sig", name);
	if (unarmor(path, &sk, ns, sizeof(ns), sig, &siglen) < 0 || !sshkey_equal(&k, &sk))
		return -1;
	dl = sshsig_data(SSHSIG_NAMESPACE, (const uint8_t *)msg, strlen(msg), data, sizeof(data));
	return dl && sshkey_verify(&k, sig, siglen, data, dl, NULL);
}

static void test_base64(void)
{
	static const struct { const char *in, *out; } v[] = {
		{ "", "" }, { "f", "Zg==" }, { "fo", "Zm8=" }, { "foo", "Zm9v" }, { "foob", "Zm9vYg==" },
		{ "fooba", "Zm9vYmE=" }, { "foobar", "Zm9vYmFy" },
	};
	char e[32];
	uint8_t d[32];
	size_t i;
	int n;

	for (i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		b64_encode((const uint8_t *)v[i].in, strlen(v[i].in), e, sizeof(e));
		CHECK(!strcmp(e, v[i].out), "encode %s: %s", v[i].in, e);
		n = b64_decode(v[i].out, strlen(v[i].out), d, sizeof(d));
		CHECK(n == (int)strlen(v[i].in) && !memcmp(d, v[i].in, n), "decode %s", v[i].out);
	}
	CHECK(b64_decode("Zm9v!", 5, d, sizeof(d)) < 0, "bad character");
	CHECK(b64_decode("Zm9vY", 5, d, sizeof(d)) < 0, "a dangling character");
	CHECK(b64_decode("Zm9=", 4, d, sizeof(d)) < 0, "bits left over");
	CHECK(b64_decode("Zm9vYmFy", 8, d, 5) < 0, "too long for OUT");
	CHECK(b64_encode((const uint8_t *)"foobar", 6, e, 8) == 0, "too long for OUT");
}

static void test_keys(void)
{
	static const char *const names[] = { "ed25519", "ecdsa", "ecdsa-pem" };
	struct sshkey k;
	char fp[80], path[64], *want;
	size_t i;

	for (i = 0; i < 3; i++) {
		snprintf(path, sizeof(path), DIR "%s.pub", names[i]);
		CHECK(pubkey(path, &k) == 1, "%s", path);
		sshkey_fingerprint(&k, fp, sizeof(fp));
		snprintf(path, sizeof(path), DIR "%s.fp", names[i]);
		want = slurp(path);
		want[strcspn(want, "\n")] = 0;
		CHECK(!strcmp(fp, want), "%s fingerprint %s, ssh-keygen says %s", names[i], fp, want);
	}
	pubkey(DIR "ed25519.pub", &k);
	CHECK(k.type == SSHKEY_ED25519 && !strcmp(sshkey_label(&k), "ED25519") && !strcmp(sshkey_name(&k), "ssh-ed25519"), "ed25519");
	pubkey(DIR "ecdsa.pub", &k);
	CHECK(k.type == SSHKEY_P256 && !strcmp(sshkey_label(&k), "ECDSA"), "ecdsa");
	CHECK(pubkey(DIR "ecdsa384.pub", &k) == 0, "P-384 isn't ours");
	CHECK(pubkey(DIR "rsa.pub", &k) == 0, "RSA isn't ours");
}

static void test_authorized_keys(void)
{
	struct sshkey k, plain;
	struct authkey_opts o;
	char line[1024], *key = slurp(DIR "ed25519.pub");

	key[strcspn(key, "\n")] = 0;
	authkeys_line(key, &plain, &o);

	CHECK(authkeys_line("", &k, &o) == 0, "blank");
	CHECK(authkeys_line("   # a comment", &k, &o) == 0, "comment");
	snprintf(line, sizeof(line), "restrict,no-touch-required %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && o.no_touch_required && !o.unsupported[0] && sshkey_equal(&k, &plain), "%s", line);
	snprintf(line, sizeof(line), "verify-required,no-agent-forwarding,environment=\"A=b c\" %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && o.verify_required && !o.unsupported[0], "%s", line);
	snprintf(line, sizeof(line), "command=\"echo hi, there\" %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && !strcmp(o.unsupported, "command"), "command=: %s", o.unsupported);
	snprintf(line, sizeof(line), "restrict,from=\"10.0.0.0/8\" %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && !strcmp(o.unsupported, "from"), "from=: %s", o.unsupported);
	snprintf(line, sizeof(line), "no-pty %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && !strcmp(o.unsupported, "no-pty"), "no-pty");
	snprintf(line, sizeof(line), "cert-authority %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && !strcmp(o.unsupported, "cert-authority"), "cert-authority");
	snprintf(line, sizeof(line), "frobnicate %s", key);
	CHECK(authkeys_line(line, &k, &o) == 1 && !strcmp(o.unsupported, "frobnicate"), "an unknown option");
	snprintf(line, sizeof(line), "command=\"unterminated %s", key);
	CHECK(authkeys_line(line, &k, &o) == -1, "an unterminated quote");
	CHECK(authkeys_line("ssh-ed25519 AAAA!!!! x", &k, &o) == -1, "bad base64");
	snprintf(line, sizeof(line), "ecdsa-sha2-nistp256 %s", strchr(key, ' ') + 1);
	CHECK(authkeys_line(line, &k, &o) == -1, "the name says ECDSA, the blob Ed25519");
	snprintf(line, sizeof(line), "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQ== x");
	CHECK(authkeys_line(line, &k, &o) == 0, "RSA");
}

static void test_signatures(void)
{
	static char msg[256];
	struct sshkey k, sk;
	char ns[64];
	uint8_t sig[512], data[256];
	size_t siglen, dl;

	snprintf(msg, sizeof(msg), "%s", slurp(DIR "msg"));	/* slurp's buffers get reused */
	CHECK(verifies("ed25519", msg) == 1, "ed25519.sig");
	CHECK(verifies("ecdsa", msg) == 1, "ecdsa.sig");
	CHECK(verifies("ecdsa-pem", msg) == 1, "ecdsa-pem.sig");
	CHECK(verifies("ed25519", "another message") == 0, "Ed25519, another message");
	CHECK(verifies("ecdsa", "another message") == 0, "ECDSA, another message");

	/* namespace "file": not ours */
	pubkey(DIR "ed25519.pub", &k);
	CHECK(unarmor(DIR "ed25519-wrongns.sig", &sk, ns, sizeof(ns), sig, &siglen) == 0 && !strcmp(ns, "file"), "-n file");
	dl = sshsig_data(SSHSIG_NAMESPACE, (const uint8_t *)msg, strlen(msg), data, sizeof(data));
	CHECK(!sshkey_verify(&k, sig, siglen, data, dl, NULL), "a signature for another namespace");

	/* the right signature, the wrong key */
	unarmor(DIR "ed25519.sig", &sk, ns, sizeof(ns), sig, &siglen);
	pubkey(DIR "ecdsa.pub", &k);
	CHECK(!sshkey_verify(&k, sig, siglen, data, dl, NULL), "an Ed25519 signature for an ECDSA key");
	unarmor(DIR "ecdsa.sig", &sk, ns, sizeof(ns), sig, &siglen);
	pubkey(DIR "ecdsa-pem.pub", &k);
	CHECK(!sshkey_verify(&k, sig, siglen, data, dl, NULL), "another ECDSA key's signature");

	/* tampered with */
	pubkey(DIR "ecdsa.pub", &k);
	sig[siglen - 1] ^= 1;
	CHECK(!sshkey_verify(&k, sig, siglen, data, dl, NULL), "a changed ECDSA signature");
	sig[siglen - 1] ^= 1;
	CHECK(sshkey_verify(&k, sig, siglen, data, dl, NULL), "and back");
	CHECK(!sshkey_verify(&k, sig, siglen - 1, data, dl, NULL), "cut short");
}

static int rng(uint8_t *dest, unsigned size)
{
	FILE *f = fopen("/dev/urandom", "rb");
	int ok = f && fread(dest, 1, size, f) == size;

	if (f)
		fclose(f);
	return ok;
}

/* A FIDO key's signature over DATA, made as an authenticator makes it. */
static size_t sk_sign(const struct sshkey *k, const uint8_t *secret, uint8_t flags, uint32_t counter,
		      const uint8_t *data, size_t dl, uint8_t *out, size_t max)
{
	uint8_t m[69], s[64], h[32], inner[80];
	size_t len, il;

	sha256(k->app, strlen(k->app), m);
	m[32] = flags;
	m[33] = (uint8_t)(counter >> 24), m[34] = (uint8_t)(counter >> 16), m[35] = (uint8_t)(counter >> 8), m[36] = (uint8_t)counter;
	sha256(data, dl, m + 37);
	len = sshput_cstring(out, 0, max, sshkey_name(k));
	if (k->type == SSHKEY_SK_ED25519) {
		crypto_ed25519_sign(s, secret, m, sizeof(m));
		len = sshput_string(out, len, max, s, 64);
	} else {
		sha256(m, sizeof(m), h);
		uECC_sign(secret, h, sizeof(h), s, uECC_secp256r1());
		il = sshput_mpint(inner, 0, sizeof(inner), s, 32);
		il = sshput_mpint(inner, il, sizeof(inner), s + 32, 32);
		len = sshput_string(out, len, max, inner, il);
	}
	len = sshput_u8(out, len, max, flags);
	return sshput_u32(out, len, max, counter);
}

static void test_fido(void)
{
	uint8_t seed[32], secret[64], pub[32], ecpriv[32], ecpub[64], blob[256], sig[256], data[256];
	const char *msg = "a FIDO login";
	struct sshkey k;
	struct authkey_opts o;
	char line[1024], b64[512];
	size_t bl, sl, dl;
	uint8_t flags;

	uECC_set_rng(rng);
	dl = sshsig_data(SSHSIG_NAMESPACE, (const uint8_t *)msg, strlen(msg), data, sizeof(data));

	/* sk-ssh-ed25519@openssh.com */
	rng(seed, sizeof(seed));
	crypto_ed25519_key_pair(secret, pub, seed);
	bl = sshput_cstring(blob, 0, sizeof(blob), "sk-ssh-ed25519@openssh.com");
	bl = sshput_string(blob, bl, sizeof(blob), pub, 32);
	bl = sshput_cstring(blob, bl, sizeof(blob), "ssh:");
	b64_encode(blob, bl, b64, sizeof(b64));
	snprintf(line, sizeof(line), "no-touch-required sk-ssh-ed25519@openssh.com %s yubikey", b64);
	CHECK(authkeys_line(line, &k, &o) == 1 && k.type == SSHKEY_SK_ED25519 && !strcmp(k.app, "ssh:") &&
	      o.no_touch_required && !strcmp(sshkey_label(&k), "ED25519-SK"), "sk-ed25519 line");
	sl = sk_sign(&k, secret, SK_USER_PRESENT, 7, data, dl, sig, sizeof(sig));
	CHECK(sshkey_verify(&k, sig, sl, data, dl, &flags) && flags == SK_USER_PRESENT, "sk-ed25519 signature, flags %u", flags);
	sig[sl - 1] ^= 1;	/* the counter */
	CHECK(!sshkey_verify(&k, sig, sl, data, dl, &flags), "sk-ed25519, counter changed");
	sl = sk_sign(&k, secret, 0, 8, data, dl, sig, sizeof(sig));
	CHECK(sshkey_verify(&k, sig, sl, data, dl, &flags) && flags == 0, "sk-ed25519 without a touch: valid, flags 0");

	/* sk-ecdsa-sha2-nistp256@openssh.com */
	uECC_make_key(ecpub, ecpriv, uECC_secp256r1());
	{
		uint8_t q[65] = { 4 };

		memcpy(q + 1, ecpub, 64);
		bl = sshput_cstring(blob, 0, sizeof(blob), "sk-ecdsa-sha2-nistp256@openssh.com");
		bl = sshput_cstring(blob, bl, sizeof(blob), "nistp256");
		bl = sshput_string(blob, bl, sizeof(blob), q, sizeof(q));
		bl = sshput_cstring(blob, bl, sizeof(blob), "ssh:");
	}
	CHECK(sshkey_from_blob(blob, bl, &k) == 0 && k.type == SSHKEY_SK_P256, "sk-ecdsa blob");
	sl = sk_sign(&k, ecpriv, SK_USER_PRESENT | SK_USER_VERIFIED, 1, data, dl, sig, sizeof(sig));
	CHECK(sshkey_verify(&k, sig, sl, data, dl, &flags) && flags == (SK_USER_PRESENT | SK_USER_VERIFIED), "sk-ecdsa signature");
	CHECK(!sshkey_verify(&k, sig, sl, (const uint8_t *)"other", 5, &flags), "sk-ecdsa, other data");

	/* a key blob with something after it */
	blob[bl++] = 0;
	CHECK(sshkey_from_blob(blob, bl, &k) < 0, "trailing bytes");
}

/* The clients' key files (sshagent.c): each signs, and its signature checks out. */
static void test_keyfiles(void)
{
	static const char *const files[] = { "ed25519", "ecdsa", "ecdsa-pem" };
	uint8_t sig[512], data[256];
	char path[64], why[200];
	struct ckey k;
	struct sshkey pub;
	size_t i, sl, dl;
	int po;

	dl = sshsig_data(SSHSIG_NAMESPACE, (const uint8_t *)"login", 5, data, sizeof(data));
	for (i = 0; i < 3; i++) {
		snprintf(path, sizeof(path), DIR "%s", files[i]);
		CHECK(keyfile_load(path, &k, &po, why, sizeof(why)) == 1 && !po, "%s: %s", path, why);
		snprintf(path, sizeof(path), DIR "%s.pub", files[i]);
		pubkey(path, &pub);
		CHECK(sshkey_equal(&k.pub, &pub), "%s: the public key", files[i]);
		sl = sizeof(sig);
		CHECK(ckey_sign(&k, data, dl, sig, &sl, why, sizeof(why)) == 0 && sshkey_verify(&pub, sig, sl, data, dl, NULL),
		      "%s signs: %s", files[i], why);
		ckey_wipe(&k);
	}
	CHECK(keyfile_load(DIR "ed25519-encrypted", &k, &po, why, sizeof(why)) == 1 && po && strstr(why, "ssh-add"),
	      "encrypted: the agent's to sign (%s)", why);
	CHECK(keyfile_load(DIR "ed25519.pub", &k, &po, why, sizeof(why)) == 1 && po, "a .pub file");
	CHECK(keyfile_load(DIR "rsa", &k, &po, why, sizeof(why)) == 0, "RSA: %s", why);
	CHECK(keyfile_load(DIR "ecdsa384", &k, &po, why, sizeof(why)) == 0, "P-384: %s", why);
	CHECK(keyfile_load(DIR "nonexistent", &k, &po, why, sizeof(why)) == -1, "no file");
}

/* The hosts file's identity=[USER:]FILE for a user (clientauth.c). */
static void test_identity(void)
{
	const char *ids[] = { "~/.ssh/any", "root:~/.ssh/root", "ops:/k/ops", "C:\\Users\\k\\id", "/a:b/c" };
	const char *only[] = { "root:~/.ssh/root", "c:/x" };
	const char *r;

	r = ca_identity(ids, 5, "root");
	CHECK(r && !strcmp(r, "~/.ssh/root"), "root: %s", r ? r : "NULL");
	r = ca_identity(ids, 5, "ops");
	CHECK(r && !strcmp(r, "/k/ops"), "ops: %s", r ? r : "NULL");
	r = ca_identity(ids, 5, "kim");
	CHECK(r && !strcmp(r, "~/.ssh/any"), "kim, the default: %s", r ? r : "NULL");
	r = ca_identity(ids + 1, 1, "kim");
	CHECK(!r, "kim, only root's: %s", r ? r : "NULL");
	r = ca_identity(ids + 3, 2, "C");
	CHECK(r && !strcmp(r, "C:\\Users\\k\\id"), "a drive letter is a file: %s", r ? r : "NULL");
	r = ca_identity(only, 2, "c");
	CHECK(r && !strcmp(r, "c:/x"), "c:/ is a drive: %s", r ? r : "NULL");
	r = ca_identity(ids + 4, 1, "x");
	CHECK(r && !strcmp(r, "/a:b/c"), "a ':' in a path: %s", r ? r : "NULL");
	r = ca_identity(NULL, 0, "root");
	CHECK(!r, "none");
}

int main(void)
{
	test_identity();
	test_base64();
	test_keys();
	test_authorized_keys();
	test_signatures();
	test_fido();
	test_keyfiles();
	printf("sshkey-test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
