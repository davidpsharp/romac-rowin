/*
 * sharefs.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 *
 * ShareFS while another RoMac or RoWin runs. RISC OS's Access uses fixed
 * UDP ports: Freeway's 32770 and 32771, and ShareFS's 49171. The first
 * instance has them. Without them Freeway doesn't start, and ShareFS opens
 * an error window over the desktop that waits for a key. So a later
 * instance's bind is taken as done, on a loopback port nobody sends to, and
 * what it sends to those ports is dropped, as with the network unplugged:
 * other machines would take it for the first one's, having the same address,
 * and send the answers there. The Discs icon is there, and says why there
 * are no discs when clicked (sharefs_call).
 * Only ShareFS is affected, and until the instance is restarted.
 */
#ifndef RUNWAY_SHAREFS_H
#define RUNWAY_SHAREFS_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* another has the ports (set as this one's bind is refused) */
extern _Atomic bool sharefs_unplugged;
/* RISC OS's ShareNote module (apps/romac/sharenote), which tells the user so
   when they use the Discs icon or *Share: 0, is it so? 1, the error block to
   a (size bytes); 2, the app's name to a */
int32_t sharefs_call(uint32_t what, uint32_t a, uint32_t size);

/* one of Access's ports (host byte order) */
static inline bool sharefs_port(uint16_t port)
{
	return port == 32770 || port == 32771 || port == 49171;
}

#endif
