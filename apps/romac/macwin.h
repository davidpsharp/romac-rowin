/*
 * macwin.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway's macOS window (macwin.m).
 */
#ifndef MACWIN_H
#define MACWIN_H

#include <stdint.h>

/* Make the socket pair and set the guest's SocketKVM variables in the
   environment; call before building the guest's stack. */
int macwin_prepare(const char *engine);
/* Run the window on this (the main) thread; doesn't return. */
void macwin_run(void) __attribute__((noreturn));
/* Restart RISC OS without a window (RUNWAY_NO_WINDOW): as Restart does, the
   launcher again with what it was started with (or Runway itself), in this
   process; for host_restart_hook, when RISC OS resets (status 100) */
void macwin_restart_headless(void);

extern uint64_t guest_insns, guest_run_ns;	/* and nanoseconds spent running them */
void swi_stats(uint64_t *fast, uint64_t *slow);

#endif
