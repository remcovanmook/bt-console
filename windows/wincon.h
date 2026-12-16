/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Windows client's side of the terminal, for both of btconsole.c's transports: the console in
 * its VT modes, the keyboard thread with "~.", terminal size (src/term.h).
 */
#ifndef BTCONSOLE_WINCON_H
#define BTCONSOLE_WINCON_H

#include <windows.h>
#include <stddef.h>

extern int wincon_debug;		/* trace key events and what is typed (passwords too): BTCONSOLE_DEBUG_KEYS, never -vv */
/* A device's name as it may be printed and saved: its control characters are '?' (they'd write to the
 * terminal, or add a line to the hosts file) */
void plain_name(char *s);
extern int wincon_verbose;		/* -v: "[btconsole] closed" on ~. */
/* First thing: the console shows UTF-8 (names, Windows' messages) until the process ends, and ARGV is
 * UTF-8 too (it comes in the ANSI code page) */
void wincon_utf8(int argc, char ***argv);
extern volatile LONG wincon_quit;	/* the keyboard thread is ending the process */

/*
 * PROG is the name in messages. SEND takes what goes to the far end (called from two threads: it
 * locks); HANGUP closes the link when "~." was typed or the input ended, after which the process exits.
 */
void wincon_setup(const char *prog, int (*send)(const void *buf, size_t n), void (*hangup)(void));
void wincon_restore(void);
/* 0, or -1 if the keyboard thread didn't start. */
int wincon_start_input(void);
/* What the far end sent: to the console, less the sequences we answer ourselves. */
void wincon_receive(const void *buf, size_t n);
/* An escape sequence is held back unfinished: call wincon_flush if nothing follows in WINCON_FLUSH_MS. */
int wincon_held(void);
/* From wincon_receive: the box's key-login messages (without AUTH_OSC and BEL), and its link report */
extern void (*wincon_auth)(const char *msg);
extern void (*wincon_report)(void);
void wincon_flush(void);
#define WINCON_FLUSH_MS 30

const char *win_error(int e);
/* Case-insensitive substring, ASCII only. */
int win_contains(const char *hay, const char *needle);
/* A server's answer to a ping, in words. */
void describe_pong(const char *line, char *out, size_t len);

#endif
