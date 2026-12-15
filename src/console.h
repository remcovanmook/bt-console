/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The client side: this terminal, relayed to a console at the far end. */
#ifndef BTCONSOLE_CONSOLE_H
#define BTCONSOLE_CONSOLE_H

#include <stddef.h>
#include <sys/types.h>

/* The far end: an RFCOMM socket (console_stream), or a pair of GATT characteristics (gatt.c). */
struct console_io {
	int fd;		/* readable when the far end has something for us */
	/* > 0: that many bytes for the terminal; 0: nothing this time; < 0: the far end is gone */
	ssize_t (*recv)(void *ud, void *buf, size_t len);
	/* 0, or -1: the far end is gone */
	int (*send)(void *ud, const void *buf, size_t len);
	/* optional: nonzero when recv has more to give without fd being readable */
	int (*pending)(void *ud);
	void *ud;
};

/* A connected stream socket as the far end; FD has to stay where it is. */
struct console_io console_stream(int *fd);

/*
 * Relay until "~." at the start of a line, the end of input or the far end closing. Puts the
 * terminal in raw mode and restores it. Returns the exit status: 1 if the far end closed before it
 * sent anything and NO_OUTPUT_HINT (printed then) isn't NULL, else 0.
 */
int console_loop(const struct console_io *io, const char *no_output_hint);

/*
 * Before console_loop, while something else has the terminal (the forwards' login): read what the
 * far end sent, answering its key-login messages, and keep the rest for console_loop. 0, or -1:
 * the far end is gone.
 */
int console_prefetch(const struct console_io *io);

/*
 * What the client saw of the link itself (link_local), for console_loop: it warns at once if that
 * says unencrypted, and again when the server's report (link.h) says it's weak.
 */
struct link_info;
extern struct link_info console_link;

/* The key login (clientauth.h) the box's auth messages go to; NULL: none was started. */
struct client_auth;
extern struct client_auth *console_auth;
/* The token of the forwards' login (forward_token()): this console presents it to the box, once. */
void console_via(const struct console_io *io, const char *token);
/* The box sent its link report: it's btconsole serve, not some other serial device. */
extern int console_saw_box;
void restore_tty(void);

/* "btconsole-pong k=v ..." -> a readable description. */
void describe_pong(const char *line, char *out, size_t len);

#endif
