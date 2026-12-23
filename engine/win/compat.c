/*
 * compat.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway on Windows (RoWin): bodies for compat_win.h.
 */
#include <windows.h>
#include <bcrypt.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include "compat_win.h"

/* read at an offset without moving the file's position (pread(2)) */
ssize_t pread(int fd, void *buf, size_t n, off_t off)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	if (h == INVALID_HANDLE_VALUE) {
		errno = EBADF;
		return -1;
	}
	OVERLAPPED o = { 0 };
	o.Offset = (DWORD)((uint64_t)off & 0xffffffffu);
	o.OffsetHigh = (DWORD)((uint64_t)off >> 32);
	DWORD got = 0;
	if (!ReadFile(h, buf, n > 0x7fffffffu ? 0x7fffffffu : (DWORD)n, &got, &o)) {
		if (GetLastError() == ERROR_HANDLE_EOF)
			return 0;
		errno = EIO;
		return -1;
	}
	return (ssize_t)got;
}

int getentropy(void *buf, size_t n)
{
	if (n > 256) {
		errno = EIO;
		return -1;
	}
	if (BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		errno = EIO;
		return -1;
	}
	return 0;
}

char *realpath(const char *path, char *resolved)
{
	char *r = _fullpath(resolved, path, PATH_MAX);
	if (!r) {
		errno = ENOENT;
		return NULL;
	}
	if (GetFileAttributesA(r) == INVALID_FILE_ATTRIBUTES) {
		if (!resolved)
			free(r);
		errno = ENOENT;
		return NULL;
	}
	return r;
}

int pause(void)
{
	for (;;)
		Sleep(INFINITE);
}

/* only RISC OS's own process exists for it */
int kill(pid_t pid, int sig)
{
	(void)pid, (void)sig;
	errno = ESRCH;
	return -1;
}
