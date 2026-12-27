/*
 * host.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Host services on macOS.
 */
#include "host.h"

#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <spawn.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void host_futex_kick(struct gthread *t);	/* mac/syscall.c */

/* The first guest thread's ID is the process's, as on Linux; others count
   up from it. */
pid_t host_gettid(void)
{
	static int next;
	int n = __atomic_fetch_add(&next, 1, __ATOMIC_SEQ_CST);
	return getpid() + n;
}

void (*host_restart_hook)(void);

void host_exit_group(int status)
{
	/* 100: HAL_Reset asking to start again (Restart in the shutdown
	   window, OS_Reset), as RISC OS on Linux's own start-up does: the app
	   restarts RISC OS in the same process, and this thread waits for that.
	   (Logged as a reset, not an exit: tools watching the log, such as
	   Rorth's ro-run, took "exited, status 100" for RoMac stopping.) */
	if ((status & 255) == 100 && host_restart_hook) {
		rw_log("RISC OS reset itself (status 100): RoMac restarts it");
		fflush(NULL);
		host_restart_hook();
		for (;;)
			pause();
	}
	/* RISC OS ended itself (its shutdown, or *Quit of the last task) */
	rw_log("RISC OS exited, status %d", status & 255);
	fflush(NULL);
	_exit(status & 255);
}

/* a guest (Linux) signal number as the host's */
static int host_sig(int s)
{
	switch (s) {
	case 7: return SIGBUS;
	case 10: return SIGUSR1;
	case 12: return SIGUSR2;
	case 17: return SIGCHLD;
	case 31: return SIGSYS;
	default: return s <= 15 ? s : 0;
	}
}

void host_die_by_signal(int sig)
{
	rw_log("RISC OS ended by its own signal %d", sig);
	fflush(NULL);
	int h = host_sig(sig);
	/* faults end with the status alone (no crash report for the guest's
	   own fault); the rest with the signal, so the parent sees it */
	if (h && h != SIGSEGV && h != SIGBUS && h != SIGILL && h != SIGTRAP && h != SIGABRT && h != SIGSYS) {
		signal(h, SIG_DFL);
		sigset_t s;
		sigemptyset(&s);
		sigaddset(&s, h);
		pthread_sigmask(SIG_UNBLOCK, &s, NULL);
		raise(h);
	}
	_exit(128 + sig);
}

void host_wake_thread(struct gthread *t)
{
	if (t->wake_fd[1] > 0) {
		char c = 1;
		ssize_t r = write(t->wake_fd[1], &c, 1);	/* full: a wake is already waiting */
		(void)r;
	}
	host_futex_kick(t);
}

int host_anon_file(const char *name, bool cloexec)
{
	char dir[PATH_MAX];
	if (!confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof dir))
		strcpy(dir, "/tmp/");
	char path[PATH_MAX + 64];
	snprintf(path, sizeof path, "%s%s.XXXXXX", dir, name);
	int fd = mkstemp(path);
	if (fd < 0)
		return -1;
	unlink(path);
	if (cloexec)
		fcntl(fd, F_SETFD, FD_CLOEXEC);
	return fd;
}

void host_thread_start(struct gthread *t)
{
	if (t->wake_fd[1] > 0)
		return;		/* (thread_start's, before thread_run's) */
	if (pipe(t->wake_fd) == 0)
		for (int i = 0; i < 2; i++) {
			fcntl(t->wake_fd[i], F_SETFD, FD_CLOEXEC);
			fcntl(t->wake_fd[i], F_SETFL, O_NONBLOCK);
		}
	/* out of the guest's way: its descriptors are small numbers */
	for (int i = 0; i < 2; i++) {
		int hi = fcntl(t->wake_fd[i], F_DUPFD_CLOEXEC, 900);
		if (hi >= 0) {
			close(t->wake_fd[i]);
			t->wake_fd[i] = hi;
			fcntl(hi, F_SETFL, O_NONBLOCK);
		}
	}
}

void host_thread_end(struct gthread *t)
{
	for (int i = 0; i < 2; i++) {
		if (t->wake_fd[i] > 0)
			close(t->wake_fd[i]);
		t->wake_fd[i] = 0;
	}
}

void host_restart_self(void)
{
	char path[PATH_MAX];
	uint32_t len = sizeof path;
	fflush(NULL);
	if (_NSGetExecutablePath(path, &len))
		return;
	posix_spawnattr_t at;
	posix_spawn_file_actions_t fa;
	posix_spawnattr_init(&at);
	/* SETEXEC: this process becomes the new program, as execve would, but
	   with every descriptor closed but those inherited */
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETEXEC | POSIX_SPAWN_CLOEXEC_DEFAULT);
	posix_spawn_file_actions_init(&fa);
	for (int fd = 0; fd <= 2; fd++)
		posix_spawn_file_actions_addinherit_np(&fa, fd);
	posix_spawn(NULL, path, &fa, &at, *_NSGetArgv(), *_NSGetEnviron());
	perror("runway: restart");
}
