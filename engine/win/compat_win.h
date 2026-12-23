/*
 * compat_win.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway on Windows (RoWin): the few POSIX calls the shared core uses that
 * MinGW-w64's C library lacks. Included before everything else in the
 * Windows build (CMakeLists.txt). Kept free of <windows.h>, whose names
 * clash with ordinary C ones; win/compat.c has the bodies.
 */
#ifndef COMPAT_WIN_H
#define COMPAT_WIN_H

#include <fcntl.h>
#include <io.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC O_NOINHERIT		/* not inherited by programs started */
#endif

ssize_t pread(int fd, void *buf, size_t n, off_t off);
int getentropy(void *buf, size_t n);
char *realpath(const char *path, char *resolved);
int pause(void);
int kill(pid_t pid, int sig);
#include <time.h>
#define timegm _mkgmtime

/* RISC OS runs as one user, as on RISC OS on Linux (uid 1000) */
static inline int getuid(void) { return 1000; }
static inline int geteuid(void) { return 1000; }
static inline int getgid(void) { return 1000; }
static inline int getegid(void) { return 1000; }

#endif
