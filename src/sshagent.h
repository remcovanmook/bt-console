/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The clients' keys (sshagent.c): what ssh would offer. ssh-agent (SSH_AUTH_SOCK; on Windows
 * OpenSSH's agent pipe), and unencrypted key files: OpenSSH's own format, and PEM "EC PRIVATE KEY"
 * (ssh-keygen -m PEM). Ed25519 and ECDSA P-256 only; FIDO keys (-sk) only through the agent.
 */
#ifndef BTCONSOLE_SSHAGENT_H
#define BTCONSOLE_SSHAGENT_H

#include <stddef.h>
#include <stdint.h>

#include "sshkey.h"

struct ckey {
	struct sshkey pub;
	int agent;		/* the agent signs */
	uint8_t secret[64];	/* else: Ed25519: seed and public key; P-256: the private scalar (32) */
	char from[300];		/* where it came from, for messages: "ssh-agent" or the file */
};

/* The agent's keys, up to MAX, into K: how many; 0 for no agent (or none in it). */
int agent_keys(struct ckey *k, int max);

/*
 * A key file's key into K: 1; 0: not a key we can use (WHY: encrypted, another type, ...); -1: no
 * such file. Given "FILE.pub" or a FILE whose private half is encrypted, K holds the public key
 * only (K->from says so), for the agent to sign with.
 */
int keyfile_load(const char *path, struct ckey *k, int *public_only, char *why, size_t len);

/* K's ssh signature blob over DATA, into SIG (*SIGLEN): 0, or -1 (WHY). The agent's may block a while. */
int ckey_sign(const struct ckey *k, const uint8_t *data, size_t n, uint8_t *sig, size_t *siglen, char *why, size_t len);

void ckey_wipe(struct ckey *k);

#endif
