/*
 * sharefs.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* What a RoMac or RoWin without ShareFS's ports tells RISC OS (sharefs.h) */
#include "sharefs.h"
#include "runway.h"

#include <errno.h>
#include <string.h>

#ifdef _WIN32
#define APP "RoWin"
#define RESTART_MENU "File"
#else
#define APP "RoMac"
#define RESTART_MENU "RoMac"
#endif

_Atomic bool sharefs_unplugged;

int32_t sharefs_call(uint32_t what, uint32_t a, uint32_t size)
{
	/* an error of no one's number (0), as an application's own */
	static const char error[] = "\0\0\0\0"
		"Another " APP " on this computer has already claimed the network ports ShareFS uses. To use shared discs "
		"in this one, quit the other, then choose Restart RISC OS from this one's " RESTART_MENU " menu.";
	switch (what) {
	case 0:
		return sharefs_unplugged;
	case 1:
	case 2: {
		const char *s = what == 1 ? error : APP;
		uint32_t n = what == 1 ? sizeof error : sizeof APP;
		if (size < n)
			return -EINVAL;
		if (!mem_ok(a, n, true))
			return -EFAULT;
		mem_copy_out(a, s, n);
		return (int32_t)n;
	}
	}
	return -EINVAL;
}
