/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Keys for a Bluetooth link that are given to both sides, instead of agreed on in a pairing
 * (docs/LINK-KEYS.md): the line a key is written as, and the link keys made from it. Nothing here
 * touches a file or an adapter.
 *
 *	btconsole-key-v1 NAME SECRET [box=ADDRESS] [client=ADDRESS]
 *	btconsole-link-key-v1 NAME LINKKEY box=ADDRESS client=ADDRESS
 *	btconsole-master-key-v1 SECRET
 *
 * An address left out: any. The second is the link key made already, for someone who isn't to have the
 * secret. The third is what the secrets of many boxes are made from. Each line is a secret, whole; so is a
 * struct lk_key.
 */
#ifndef BTCONSOLE_LINKKEY_H
#define BTCONSOLE_LINKKEY_H

#include <stddef.h>
#include <stdint.h>

#define LK_NAME_MAX	32
#define LK_SECRET	32
#define LK_LINK_KEY	16
#define LK_LINE_MAX	200	/* room for any line, its NUL included */

/* An adapter's address, in the order it is written in: AA:BB:... has 0xAA first. */
struct lk_addr {
	uint8_t is_static;	/* a static random address (written with "/static" after it); 0: a public one */
	uint8_t addr[6];
};

struct lk_key {
	char name[LK_NAME_MAX + 1];
	uint8_t secret[LK_SECRET];
	int is_link_key;	/* SECRET's first LK_LINK_KEY bytes are the LE link key itself, and the rest is zero */
	int has_box, has_client;	/* 0: any */
	struct lk_addr box, client;
};

/* Letters, digits, '.', '_' and '-', the first a letter or digit: it is a file's name and the access list's. */
int lk_name_ok(const char *name);

/* "AA:BB:CC:DD:EE:FF", or that and "/static": 0, or -1 with WHY. OUT for writing: 25 bytes. */
int lk_addr_parse(const char *s, struct lk_addr *a, const char **why);
void lk_addr_str(const struct lk_addr *a, char out[25]);

/* K as a line, without a newline: its length, or 0 with WHY when K isn't a key that lk_parse() takes. */
size_t lk_line(const struct lk_key *k, char out[LK_LINE_MAX], const char **why);

/*
 * A line of N bytes (one newline at its end may be there). 0, or -1 with WHY, and K wiped. A field
 * it doesn't know is refused: it may say what the key is not for.
 */
int lk_parse(const char *line, size_t n, struct lk_key *k, const char **why);

/*
 * The link keys for BOX and CLIENT, in the order bluetoothd's files have them. 0, or -1 with WHY:
 * the key is for another box or another client. A line with the link key itself has none for classic: zeros.
 */
int lk_link_keys(const struct lk_key *k, const struct lk_addr *box, const struct lk_addr *client,
		 uint8_t le[16], uint8_t classic[16], const char **why);

/* K, for one box and one client, made into the link key's line for them. 0, or -1 with WHY. */
int lk_to_link_key(struct lk_key *k, const char **why);

/* A master key's line: as lk_line() and lk_parse(). */
size_t lk_master_line(const uint8_t master[LK_SECRET], char out[LK_LINE_MAX], const char **why);
int lk_master_parse(const char *line, size_t n, uint8_t master[LK_SECRET], const char **why);
/* The secret of the box BOX, from the master key. */
void lk_box_secret(const uint8_t master[LK_SECRET], const struct lk_addr *box, uint8_t secret[LK_SECRET]);

#endif
