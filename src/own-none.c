// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * In place of the own backend (own.c, gattd.c, sdp.c) in a build without it, which is the default:
 * make OWN=1 builds it in. serve.c refuses --backend own here, so the daemon never runs on it and
 * none of these functions is reached; they are here for the linker. The adapter's variables are
 * here too, because the share backend (share.c) fills them in and the rest of the daemon reads
 * them.
 */
#include <stdio.h>

#include "own.h"

unsigned own_index;
bdaddr_t own_addr;
char own_addr_str[18];
const char *own_name;

int own_start(void)
{
	return -1;
}

void own_stop(void)
{
}

void own_reload(void)
{
}

void own_status(say_fn say, void *ud)
{
	(void)say;
	(void)ud;
}

void own_advertise(void)
{
}

int own_pair_open(unsigned secs, int ble, char *why, size_t len)
{
	(void)secs;
	(void)ble;
	snprintf(why, len, "this build has no own backend");
	return -1;
}

void own_pair_stop(void)
{
}

long long own_pair_left(void)
{
	return 0;
}

int own_remove(const char *peer)
{
	(void)peer;
	return 0;
}

void gatt_service_on(unsigned psm)
{
	(void)psm;
}

void gatt_service_off(const char *why)
{
	(void)why;
}

int gatt_service_is_on(void)
{
	return 0;
}

uint32_t sdp_add(const uint8_t *seq, size_t len)
{
	(void)seq;
	(void)len;
	return 0;
}

void sdp_remove(uint32_t handle)
{
	(void)handle;
}

int own_set_key(const char *peer, int is_static, const uint8_t *le, int store, char *why, size_t len)
{
	(void)peer;
	(void)is_static;
	(void)le;
	(void)store;
	snprintf(why, len, "this build has no own backend");
	return -1;
}
