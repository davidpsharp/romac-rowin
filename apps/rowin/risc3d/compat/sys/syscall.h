/*
 * syscall.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* stand-in: rol-3d.c asks Linux only for its thread's number, to name a recording */
#include "win_compat.h"
#include <processthreadsapi.h>
#define SYS_gettid 0
#define syscall(n) ((long) GetCurrentThreadId ())
