// SPDX-License-Identifier: GPL-2.0-or-later
/* How well a Bluetooth link is protected, and the warning when it isn't (link.h). */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "link.h"

/* the kernel's (include/net/bluetooth/hci.h, hci_sock.h) */
#define HCI_CHANNEL_RAW		0
#define HCIGETCONNINFO		_IOR('H', 213, int)
#define ACL_LINK		0x01
#define LE_LINK			0x80
#define HCI_LM_AUTH		0x0002
#define HCI_LM_ENCRYPT		0x0004
#define HCI_LM_FIPS		0x0040
#define BT_SECURITY_HIGH	3
#define BT_SECURITY_FIPS	4
#ifndef SO_PROTOCOL
#define SO_PROTOCOL		38
#endif
#ifndef SO_DOMAIN
#define SO_DOMAIN		39
#endif

struct hci_conn_info {
	uint16_t handle;
	bdaddr_t bdaddr;
	uint8_t type, out;
	uint16_t state;
	uint32_t link_mode;
};

/* the kernel's hci_conn_info_req with its one hci_conn_info after it (at offset 8) */
struct conn_info_req {
	bdaddr_t bdaddr;
	uint8_t type;
	struct hci_conn_info ci;
};
_Static_assert(offsetof(struct conn_info_req, ci) == 8, "hci_conn_info_req's layout");

int keyfile_get(const char *path, const char *group, const char *key, char *out, size_t len)
{
	char line[1024], sect[64] = "";
	size_t kl = strlen(key);
	int found = -1;
	FILE *f = fopen(path, "re");

	if (!f)
		return -1;
	while (found < 0 && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0] == '[')
			sscanf(line, "[%63[^]]", sect);
		else if (!strcmp(sect, group) && !strncmp(line, key, kl) && line[kl] == '=') {
			snprintf(out, len, "%s", line + kl + 1);
			found = 0;
		}
	}
	fclose(f);
	return found;
}

/* ---- what the kernel, the socket and the stored keys say ---- */

int link_kernel(int dev, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li)
{
	struct conn_info_req r;
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_channel = HCI_CHANNEL_RAW };
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI), i, found = -1;

	if (fd < 0)
		return -1;
	for (i = 0; dev < 0 && local && i < 32; i++) {
		struct hci_dev_info di = { .dev_id = i };

		if (ioctl(fd, HCIGETDEVINFO, &di) == 0 && !bacmp(&di.bdaddr, local))
			dev = i;
	}
	a.hci_dev = dev;
	if (dev < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		return -1;
	}
	for (i = 0; i < 2 && found < 0; i++) {
		int le = li->le >= 0 ? li->le : !i;

		if (i && li->le >= 0)
			break;
		memset(&r, 0, sizeof(r));
		r.bdaddr = *peer;
		r.type = le ? LE_LINK : ACL_LINK;
		if (ioctl(fd, HCIGETCONNINFO, &r) == 0) {
			found = 0;
			li->le = le;
			li->encrypted = !!(r.ci.link_mode & HCI_LM_ENCRYPT);
			if (r.ci.link_mode & HCI_LM_FIPS)	/* an authenticated P-256 key */
				li->sc = li->mitm = 1;
		}
	}
	close(fd);
	return found;
}

void link_socket(int fd, struct link_info *li)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(int);
	int domain = 0, proto = -1;

	if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) < 0 || domain != AF_BLUETOOTH ||
	    (len = sizeof(int), getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &proto, &len)) < 0 || proto != BTPROTO_L2CAP)
		return;
	if (li->le < 0) {
		struct sockaddr_l2 a;

		len = sizeof(a);
		if (getsockname(fd, (struct sockaddr *)&a, &len) == 0)
			li->le = a.l2_bdaddr_type != 0;	/* BDADDR_BREDR */
	}
	len = sizeof(sec);
	if (getsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) < 0)
		return;
	/* connected: the link's level and key size, not just what the socket asked for */
	if (sec.key_size && li->keysize == 0)
		li->keysize = sec.key_size;
	if (sec.level >= BT_SECURITY_MEDIUM && li->encrypted < 0)
		li->encrypted = 1;
	if (sec.level >= BT_SECURITY_HIGH)
		li->mitm = 1;
	if (sec.level >= BT_SECURITY_FIPS)
		li->sc = 1;
}

void link_keys(const char *storage, const bdaddr_t *local, const bdaddr_t *peer, struct link_info *li)
{
	static const char *const ltks[] = { "PeripheralLongTermKey", "SlaveLongTermKey", "LongTermKey" };
	char path[512], l[18], p[18], v[32];
	size_t i;
	int t;

	ba2str(local, l);
	ba2str(peer, p);
	snprintf(path, sizeof(path), "%s/%s/%s/info", storage, l, p);
	if (li->le != 1 && keyfile_get(path, "LinkKey", "Type", v, sizeof(v)) == 0) {
		/* 0-2 PIN or unit keys, 3 debug, 4/5 P-192 unauthenticated/authenticated, 6 changed, 7/8 P-256 */
		t = atoi(v);
		li->sc = t == 7 || t == 8;
		li->mitm = t == 5 || t == 8;
		if (li->le < 0)
			li->le = 0;
		return;
	}
	for (i = 0; li->le != 0 && i < 3; i++)
		if (keyfile_get(path, ltks[i], "Authenticated", v, sizeof(v)) == 0) {
			/* the LTK's type: 0/1 legacy unauthenticated/authenticated, 2/3 P-256, 4 P-256 debug */
			t = atoi(v);
			li->sc = t == 2 || t == 3;
			li->mitm = t == 1 || t == 3;
			if (li->keysize == 0 && keyfile_get(path, ltks[i], "EncSize", v, sizeof(v)) == 0)
				li->keysize = atoi(v);
			if (li->le < 0)
				li->le = 1;
			return;
		}
}

void link_local(int fd, struct link_info *li)
{
	socklen_t len = sizeof(int);
	int domain = 0, proto = -1;

	if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) < 0 || domain != AF_BLUETOOTH ||
	    (len = sizeof(int), getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &proto, &len)) < 0)
		return;
	if (proto == BTPROTO_RFCOMM) {
		struct sockaddr_rc l, p;
		socklen_t ll = sizeof(l), pl = sizeof(p);

		li->le = 0;
		if (getsockname(fd, (struct sockaddr *)&l, &ll) == 0 && getpeername(fd, (struct sockaddr *)&p, &pl) == 0)
			link_kernel(-1, &l.rc_bdaddr, &p.rc_bdaddr, li);
	} else if (proto == BTPROTO_L2CAP) {
		struct sockaddr_l2 l, p;
		socklen_t ll = sizeof(l), pl = sizeof(p);

		link_socket(fd, li);
		if (getsockname(fd, (struct sockaddr *)&l, &ll) == 0 && getpeername(fd, (struct sockaddr *)&p, &pl) == 0)
			link_kernel(-1, &l.l2_bdaddr, &p.l2_bdaddr, li);
	}
}

void link_describe(char *out, size_t len, const char *storage, int dev, const bdaddr_t *local,
		   const bdaddr_t *peer, int le, int fd)
{
	struct link_info li = LINK_UNKNOWN;

	li.le = le;
	link_kernel(dev, local, peer, &li);
	link_socket(fd, &li);
	if (storage && local)
		link_keys(storage, local, peer, &li);
	link_format(&li, out, len);
	link_add_addr(out, len, local);
}

/* The box's own address, after a report: what a client pins the box to, and what a key login signs. */
void link_add_addr(char *out, size_t len, const bdaddr_t *local)
{
	static const bdaddr_t any;
	char a[18];
	size_t n = strlen(out);

	if (!local || !memcmp(local, &any, sizeof(any)) || n + 24 > len)
		return;
	ba2str(local, a);
	snprintf(out + n, len - n, "%saddr=%s", n ? " " : "", a);
}
