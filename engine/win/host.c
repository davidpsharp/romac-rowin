/*
 * host.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Host services on Windows (RoWin).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "host.h"
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void host_futex_kick(struct gthread *t);	/* win/syscall.c */

/* The first guest thread's ID is the process's, as on Linux; others count
   up from it. */
pid_t host_gettid(void)
{
	static int next;
	int n = __atomic_fetch_add(&next, 1, __ATOMIC_SEQ_CST);
	return (pid_t)GetCurrentProcessId() + n;
}

void (*host_restart_hook)(void);

void host_exit_group(int status)
{
	if ((status & 255) == 100 && host_restart_hook) {
		rw_log("RISC OS reset itself (status 100): RoWin restarts it");
		fflush(NULL);
		host_restart_hook();
		for (;;)
			Sleep(INFINITE);
	}
	rw_log("RISC OS exited, status %d", status & 255);
	fflush(NULL);
	if (status & 255)
		win_app_failed(status & 255);	/* (the app says so: win/app.c) */
	_exit(status & 255);
}

void host_die_by_signal(int sig)
{
	rw_log("RISC OS ended by its own signal %d", sig);
	fflush(NULL);
	win_app_failed(128 + sig);
	_exit(128 + sig);
}

/* ---- each guest thread's wake-up event ---- */

#define NWAKE 512
static struct {
	struct gthread *t;
	HANDLE ev;
} wake[NWAKE];
static SRWLOCK wake_lock = SRWLOCK_INIT;

void *win_thread_event(struct gthread *t)
{
	AcquireSRWLockShared(&wake_lock);
	HANDLE h = NULL;
	for (int i = 0; i < NWAKE && !h; i++)
		if (wake[i].t == t)
			h = wake[i].ev;
	ReleaseSRWLockShared(&wake_lock);
	return h;
}

void host_thread_start(struct gthread *t)
{
	HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
	AcquireSRWLockExclusive(&wake_lock);
	int i;
	for (i = 0; i < NWAKE && wake[i].t && wake[i].t != t; i++)
		;
	if (i < NWAKE) {
		if (wake[i].t == t && wake[i].ev)
			CloseHandle(wake[i].ev);
		wake[i].t = t;
		wake[i].ev = ev;
	} else
		CloseHandle(ev);
	ReleaseSRWLockExclusive(&wake_lock);
}

/* (its place in wake[], and its event: without this the 513th thread made had
   none, and a signal couldn't end its waits) */
void host_thread_end(struct gthread *t)
{
	AcquireSRWLockExclusive(&wake_lock);
	for (int i = 0; i < NWAKE; i++)
		if (wake[i].t == t) {
			if (wake[i].ev)
				CloseHandle(wake[i].ev);
			wake[i].ev = NULL;
			wake[i].t = NULL;
		}
	ReleaseSRWLockExclusive(&wake_lock);
}

void host_wake_thread(struct gthread *t)
{
	AcquireSRWLockShared(&wake_lock);
	for (int i = 0; i < NWAKE; i++)
		if (wake[i].t == t && wake[i].ev) {
			SetEvent(wake[i].ev);
			break;
		}
	ReleaseSRWLockShared(&wake_lock);
	host_futex_kick(t);
}

bool win_wait(struct gthread *t, int64_t timeout_ms)
{
	HANDLE h = win_thread_event(t);
	if (!h) {
		if (timeout_ms >= 0)
			Sleep((DWORD)timeout_ms);
		return true;
	}
	DWORD r = WaitForSingleObject(h, timeout_ms < 0 ? INFINITE : (DWORD)(timeout_ms > 0x7ffffffe ? 0x7ffffffe : timeout_ms));
	return r != WAIT_OBJECT_0;
}

/* ---- clocks ---- */

uint64_t win_clock_ns(int clock)
{
	if (clock == 0) {	/* CLOCK_REALTIME: since 1970 */
		FILETIME ft;
		GetSystemTimePreciseAsFileTime(&ft);
		uint64_t t = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
		return (t - 116444736000000000ull) * 100;
	}
	static LARGE_INTEGER freq;
	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	uint64_t f = (uint64_t)freq.QuadPart;
	return (uint64_t)c.QuadPart / f * 1000000000ull + (uint64_t)c.QuadPart % f * 1000000000ull / f;
}

int host_anon_file(const char *name, bool cloexec)
{
	(void)name, (void)cloexec;
	return -1;	/* memfds are win/syscall.c's own */
}

/* Run RoWin again from the start with the same command line. */
void host_restart_self(void)
{
	risc3d_stop();	/* (this process waits on: its 3D players would stay) */
	fflush(NULL);
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi;
	wchar_t exe[MAX_PATH];
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	if (!CreateProcessW(exe, GetCommandLineW(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		rw_log("restart: CreateProcess failed (%lu)", GetLastError());
		return;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	_exit((int)code);
}
