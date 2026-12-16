/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Small things the server and the client both use. */
#ifndef BTCONSOLE_UTIL_H
#define BTCONSOLE_UTIL_H

#include <stddef.h>
#include <sys/types.h>

#ifndef VERSION
#define VERSION "0.1"
#endif

#define FLUSH_MS	30	/* an unfinished escape sequence waits this long for its end */

/* The program's name in what it prints: "btconsole" unless main() sets it. */
extern const char *prog;

void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int write_all(int fd, const void *buf, size_t len);
long long now_ms(void);
/* Text from the other end, before it is printed or logged: control characters become '?'. */
void text_clean(char *s);

/*
 * On a shared adapter (the share backend) any program that may use Bluetooth can pair a device,
 * and its key is then among the keys. The daemon lets in only the devices it paired itself: for
 * each it keeps a mark, the sum of the device's key file as it was when its pairing mode let the
 * device in. A key file that is another one now is another program's pairing.
 *
 * pairing_ours(): 1 if PEER's key on the adapter at ADAPTER is one the daemon let in, or one from
 * bluetoothd's directory (made under bluetoothd, or by the own backend); 0 if it is in btshare's
 * directory without a mark that fits.
 */
int pairing_ours(const char *adapter, const char *peer);
void pairing_mark(const char *adapter, const char *peer);
void pairing_unmark(const char *adapter, const char *peer);
long long parse_duration_ms(const char *s);

/*
 * /etc/passwd and /etc/group, read directly rather than through NSS: the binaries are static, and
 * glibc's NSS would load shared libraries for it. 0 if found, -1 if not.
 * etc_user: the user with this uid; its name, primary group and home (any may be NULL).
 * etc_group: the group with this name (or, with name NULL, this gid); its gid, and whether user
 * is a listed member (members may be NULL).
 */
int etc_user(uid_t uid, char *name, size_t name_len, gid_t *gid, char *home, size_t home_len);
int etc_group(const char *name, gid_t gid, gid_t *gid_out, const char *user, int *member);

#endif
