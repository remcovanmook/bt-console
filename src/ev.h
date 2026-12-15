/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The daemon's event loop: one poll() over every descriptor the parts of btconsole serve own
 * (the transports, the backend, the control socket, signals), and timers. Single-threaded; a
 * callback may add or remove sources, its own included.
 */
#ifndef BTCONSOLE_EV_H
#define BTCONSOLE_EV_H

typedef void (*ev_fd_cb)(int fd, short revents, void *ud);
/* Before each poll(): what to wait for (POLLIN, ...) and how long long at most, in ms (-1: no limit). */
typedef short (*ev_prepare_cb)(int fd, void *ud, int *timeout_ms);
typedef void (*ev_timer_cb)(void *ud);

/* Watch fd for events; 0, or -1 when the table is full. One source per fd. */
int ev_add(int fd, short events, ev_fd_cb cb, void *ud);
/* As ev_add, with events and a timeout from prepare before each poll() (an sd-bus connection). */
int ev_add_prepared(int fd, ev_prepare_cb prepare, ev_fd_cb cb, void *ud);
void ev_set_events(int fd, short events);
/* Stop watching fd; it isn't closed. */
void ev_del(int fd);

/* Call cb once, ms from now; an id for ev_cancel (never 0). */
unsigned ev_after(long long ms, ev_timer_cb cb, void *ud);
void ev_cancel(unsigned id);

/* In a forked child: close every watched descriptor and forget the timers. */
void ev_close_all(void);

/* Run until ev_stop(); 0, or -1 if poll() failed. */
int ev_run(void);
void ev_stop(void);

/*
 * For a loop of someone else's (the client's console, with forwards next to it): run the timers
 * that are due, then fill p (room for max) with what to poll; the count. *timeout is lowered to
 * the next timer or a prepared source's, if sooner. After poll(), ev_dispatch with the same p and
 * count calls the callbacks.
 */
struct pollfd;
int ev_fill(struct pollfd *p, int max, int *timeout);
void ev_dispatch(const struct pollfd *p, int n);

#endif
