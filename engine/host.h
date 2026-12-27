/*
 * host.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The few host services the shared code needs, one implementation per host
 * (linux/host.c, mac/host.c).
 */
#ifndef HOST_H
#define HOST_H

#include "runway.h"

/* The guest's thread ID for the calling host thread: the process ID for the
   first, as on Linux. */
pid_t host_gettid(void);
void host_exit_group(int status) __attribute__((noreturn));
/* Set by an app that can start RISC OS again: called (from the guest's
   thread) when RISC OS ends with status 100, HAL_Reset's restart (its
   shutdown window's Restart); it must arrange the restart and return. */
extern void (*host_restart_hook)(void);
/* End the process with signal `sig`, so its parent sees it. */
void host_die_by_signal(int sig) __attribute__((noreturn));
/* Wake a thread blocked in a host call that a guest signal should end. */
void host_wake_thread(struct gthread *t);
/* An anonymous file, like memfd_create: a host descriptor or -1. */
int host_anon_file(const char *name, bool cloexec);
/* Wake one thread waiting on the futex word at guest address a. */
void host_futex_wake(gaddr a, int n);
/* Called on each new guest thread's host thread before it runs. */
void host_thread_start(struct gthread *t);
/* And as it ends, off the thread list, so nothing will wake it again. */
void host_thread_end(struct gthread *t);
/* Restart RISC OS: run this program again from the start, with the same
   arguments and environment and only standard input, output and error kept
   open; in the same process where the host can (the Mac), so whatever started
   it keeps waiting on it. Returns only if that failed. */
void host_restart_self(void);

#endif
