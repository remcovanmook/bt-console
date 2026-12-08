// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The bridge between a session's byte stream and the server's two characteristics.
 *
 * Towards the central, bluetoothd reads a datagram socket and sends each datagram as one
 * notification, cut off at the MTU: so output goes in packets of at most CHUNK bytes. It reads as
 * fast as we write and queues what the radio hasn't sent yet, with no way for us to see that
 * queue: so packets are spaced GAP_MS apart, about what a link carries, or a long listing would
 * sit in bluetoothd's memory and keep coming long after a ^C.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ble.h"
#include "util.h"

#define LINGER_MS	400	/* after the last packet, before the link is dropped: let it be sent */

void ble_bridge(int stream, int from_ble, int to_ble, size_t chunk, int gap_ms)
{
	char buf[512];
	long next = 0;

	signal(SIGPIPE, SIG_IGN);
	if (chunk > sizeof(buf) - 3)
		chunk = sizeof(buf) - 3;	/* bluetoothd reads 512 bytes at most */
	for (;;) {
		struct pollfd p[3] = {
			{ .fd = stream, .events = POLLIN },
			{ .fd = from_ble, .events = POLLIN },
			{ .fd = to_ble },	/* only for its hangup: the central is gone, or unsubscribed */
		};
		long now = now_ms();
		ssize_t n;

		if (next > now)
			p[0].events = 0;	/* too soon for the next packet */
		if (poll(p, 3, next > now ? (int)(next - now) : -1) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (p[2].revents & (POLLHUP | POLLERR))
			return;
		if (p[1].revents) {
			n = recv(from_ble, buf, sizeof(buf), MSG_DONTWAIT);
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
				return;
			if (n > 0 && write_all(stream, buf, n) < 0)
				return;
		}
		if (p[0].revents) {
			n = read(stream, buf, chunk);
			if (n <= 0) {
				/* the session is over: what it printed last is on its way */
				usleep(LINGER_MS * 1000);
				return;
			}
			if (send(to_ble, buf, n, MSG_NOSIGNAL) < 0)
				return;
			next = now_ms() + gap_ms;
		}
	}
}
