/*
 * host.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Host services on Linux.
 */
#include "host.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include <linux/futex.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

pid_t host_gettid(void) { return (pid_t)syscall(SYS_gettid); }

void host_exit_group(int status)
{
	code_stats_end();
	rw_log("RISC OS exited, status %d", status & 255);
	fflush(NULL);
	syscall(SYS_exit_group, status);
	__builtin_unreachable();
}

void host_die_by_signal(int sig)
{
	fflush(NULL);
	signal(sig, SIG_DFL);
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, sig);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), sig);
	syscall(SYS_exit_group, 128 + sig);
	__builtin_unreachable();
}

void host_wake_thread(struct gthread *t) { pthread_kill(t->pthread, wake_signal); }

int host_anon_file(const char *name, bool cloexec) { return memfd_create(name, cloexec ? MFD_CLOEXEC : 0); }

void host_futex_wake(gaddr a, int n) { syscall(SYS_futex, G(a), FUTEX_WAKE, n, NULL, NULL, 0); }

void host_thread_end(struct gthread *t) { (void)t; }
void host_thread_start(struct gthread *t) { (void)t; }

void host_restart_self(void)
{
	/* the arguments as the process started, from /proc/self/cmdline */
	static char buf[65536];
	char *argv[256];
	int n = 0, fd = open("/proc/self/cmdline", O_RDONLY);
	ssize_t len = fd < 0 ? -1 : read(fd, buf, sizeof buf - 1);
	if (fd >= 0)
		close(fd);
	if (len <= 0)
		return;
	buf[len] = 0;
	for (char *p = buf; p < buf + len && n < 255; p += strlen(p) + 1)
		argv[n++] = p;
	argv[n] = NULL;
	fflush(NULL);
	/* only standard input, output and error carry over */
	DIR *d = opendir("/proc/self/fd");
	if (d) {
		int dfd = dirfd(d);
		for (struct dirent *e; (e = readdir(d));) {
			int f = atoi(e->d_name);
			if (f > 2 && f != dfd)
				fcntl(f, F_SETFD, FD_CLOEXEC);
		}
		closedir(d);
	}
	execv("/proc/self/exe", argv);
	perror("runway: restart");
}
