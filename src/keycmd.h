/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTCONSOLE_KEYCMD_H
#define BTCONSOLE_KEYCMD_H

/* btconsole devices key ...: ADAPTER is hciN or an address, or NULL */
int key_main(int argc, char **argv, const char *adapter);
/* ADDRESS is being removed (btconsole devices remove): the keys for it alone go too, or they would come back. */
void key_forget(const char *address);

#endif
