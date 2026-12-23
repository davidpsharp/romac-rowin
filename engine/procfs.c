/*
 * procfs.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Files whose contents are the kernel's view of the process, which Runway,
 * as the guest's kernel, must give instead of the host's: /proc/self/maps
 * (the guest's 32-bit mappings, not Runway's), /proc/self/exe (the image,
 * not Runway), and the CPU's ID registers under /sys (a Cortex-A72's, as
 * AT_HWCAP describes, whatever the host's core).
 *
 * Each is made when it is opened, into a memfd the guest reads as a file.
 */
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <stdbool.h>
#include <stdint.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include "host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

const char *image_path_abs;

#define A_O_CLOEXEC 02000000u
#define A72_MIDR 0x410FD083u	/* Cortex-A72 r0p3, as on a Raspberry Pi 4 */

/* The rest of the path after /proc/self/, /proc/thread-self/, /proc/<pid>/
   or /proc/<pid>/task/<tid>/ of this process; NULL if it is none of those. */
static const char *proc_self(const char *path)
{
	if (strncmp(path, "/proc/", 6))
		return NULL;
	const char *p = path + 6;
	if (!strncmp(p, "self/", 5))
		return p + 5;
	if (!strncmp(p, "thread-self/", 12))
		return p + 12;
	char *end;
	long pid = strtol(p, &end, 10);
	if (end == p || *end != '/' || pid != getpid())
		return NULL;
	p = end + 1;
	if (!strncmp(p, "task/", 5)) {
		strtol(p + 5, &end, 10);
		if (*end != '/')
			return NULL;
		p = end + 1;
	}
	return p;
}

static int cpu_id_file(const char *path, uint64_t *value)
{
	static const char prefix[] = "/sys/devices/system/cpu/cpu";
	if (strncmp(path, prefix, sizeof prefix - 1))
		return 0;
	const char *p = path + sizeof prefix - 1;
	while (*p >= '0' && *p <= '9')
		p++;
	if (!strcmp(p, "/regs/identification/midr_el1")) {
		*value = A72_MIDR;
		return 1;
	}
	if (!strcmp(p, "/regs/identification/revidr_el1")) {
		*value = 0;
		return 1;
	}
	return 0;
}

/* /proc/self/maps: the read end of a pipe, written by a thread of its own
   as it is read, a few lines at a time (mem_maps_text). RISC OS on Linux's
   NativeSupport opens it at every task switch (OS_Memory 0, a hundred or
   more times a second while a program is busy) and reads the first 1 KB:
   making the whole map in a temporary file each time was half of Iris's
   page load. A reader that closes early stops the writer (EPIPE). Not
   seekable, unlike Linux's, which no reader seen needs. */
struct maps_job {
	int wfd;
	uint32_t cursor;
	size_t len, off;	/* lines made and not yet written */
	char buf[4096];
};

#ifndef __APPLE__
/* Write the job's lines, making more as they go, until the end or the
   reader closes (EPIPE); false if the pipe is full (EAGAIN, non-blocking) */
static bool maps_write(struct maps_job *j)
{
	for (;;) {
		if (j->off == j->len) {
			j->len = mem_maps_text(&j->cursor, j->buf, sizeof j->buf);
			j->off = 0;
			if (!j->len)
				return true;
		}
		ssize_t w = write(j->wfd, j->buf + j->off, j->len - j->off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && errno == EAGAIN)
			return false;
		if (w <= 0)
			return true;	/* closed */
		j->off += (size_t)w;
	}
}

static void *maps_writer(void *arg)
{
	struct maps_job *j = arg;
	sigset_t pipe_sig;	/* EPIPE, not SIGPIPE, when the reader closes */
	sigemptyset(&pipe_sig);
	sigaddset(&pipe_sig, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &pipe_sig, NULL);
	maps_write(j);
	close(j->wfd);
	free(j);
	return NULL;
}

#endif

#ifdef __APPLE__
/* macOS: no writer thread. The first lines go in at open; the rest only
   when the guest reads with nothing left unread (procfs_maps_read, from
   read(2), readv and pread), a chunk at a time. The guest's fds for it are
   tracked through dup and close (procfs_maps_dup, procfs_maps_closed), and
   the generator's end of the socket closes at the end of the map (the
   reader's end of file) or when the last of them closes. */
#define LAZY_FDS 4096
static pthread_mutex_t lazy_lock = PTHREAD_MUTEX_INITIALIZER;
static struct maps_job *lazy_of[LAZY_FDS];

/* write what the job has, making one more chunk of up to size bytes when
   it has nothing, until the socket is full or that chunk is written; at the
   map's end the writer's end closes. With lazy_lock held. */
static void lazy_fill(struct maps_job *j, size_t size)
{
	bool made = false;
	while (j->wfd >= 0) {
		if (j->off == j->len) {
			if (made)
				return;
			made = true;
			j->len = j->cursor == UINT32_MAX ? 0 : mem_maps_text(&j->cursor, j->buf, size);
			j->off = 0;
			if (!j->len) {
				close(j->wfd);
				j->wfd = -1;
				return;
			}
		}
		ssize_t w = write(j->wfd, j->buf + j->off, j->len - j->off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return;	/* full: more when this is read */
		j->off += (size_t)w;
	}
}

void procfs_maps_read(int fd)
{
	if (fd < 0 || fd >= LAZY_FDS || !lazy_of[fd])
		return;
	pthread_mutex_lock(&lazy_lock);
	struct maps_job *j = lazy_of[fd];
	int unread = 0;
	if (j && j->wfd >= 0 && ioctl(fd, FIONREAD, &unread) == 0 && unread == 0)
		lazy_fill(j, sizeof j->buf);
	pthread_mutex_unlock(&lazy_lock);
}

static int lazy_refs(struct maps_job *j)
{
	int n = 0;
	for (int i = 0; i < LAZY_FDS; i++)
		n += lazy_of[i] == j;
	return n;
}

void procfs_maps_closed(int fd)
{
	if (fd < 0 || fd >= LAZY_FDS || !lazy_of[fd])
		return;
	pthread_mutex_lock(&lazy_lock);
	struct maps_job *j = lazy_of[fd];
	lazy_of[fd] = NULL;
	if (j && !lazy_refs(j)) {
		if (j->wfd >= 0)
			close(j->wfd);
		free(j);
	}
	pthread_mutex_unlock(&lazy_lock);
}

void procfs_maps_dup(int from, int64_t to)
{
	if (from < 0 || from >= LAZY_FDS || to < 0 || to >= LAZY_FDS || to == from)
		return;
	pthread_mutex_lock(&lazy_lock);
	struct maps_job *old = lazy_of[to];
	lazy_of[to] = lazy_of[from];
	if (old && old != lazy_of[to] && !lazy_refs(old)) {
		if (old->wfd >= 0)
			close(old->wfd);
		free(old);
	}
	pthread_mutex_unlock(&lazy_lock);
}

static int maps_lazy(bool cloexec)
{
	int pfd[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pfd) < 0)
		return -1;
	if (pfd[0] >= LAZY_FDS) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	int one = 1;
	setsockopt(pfd[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	shutdown(pfd[0], SHUT_WR);
	fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
	fcntl(pfd[1], F_SETFL, fcntl(pfd[1], F_GETFL) | O_NONBLOCK);
	if (cloexec)
		fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
	struct maps_job *j = calloc(1, sizeof *j);
	if (!j) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	j->wfd = pfd[1];
	pthread_mutex_lock(&lazy_lock);
	/* only the first lines: NativeSupport's OS_Memory reads at every task
	   switch, and stops at the application slot's line, near the top */
	lazy_fill(j, 1224);
	if (j->wfd < 0)
		free(j);	/* all of it */
	else
		lazy_of[pfd[0]] = j;
	pthread_mutex_unlock(&lazy_lock);
	return pfd[0];
}
#endif

#ifndef __APPLE__
/* /proc/self/maps: one end of a socket pair with a small send buffer. The
   first lines (4 KB) are written here and now; a thread of its own writes
   the rest as it is read, if there is more, a few KB ahead of the reader. RISC OS on Linux's
   NativeSupport opens it at every task switch (OS_Memory 0, a hundred or
   more times a second while a program is busy) and reads the first 1 KB:
   making the whole map in a temporary file each time was half of Iris's
   page load. A reader that closes early stops the writer (EPIPE). Not
   seekable, unlike Linux's, which no reader seen needs. */
static int maps_pipe(bool cloexec)
{
	int pfd[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pfd) < 0)
		return -1;
	int small = 4096;
	setsockopt(pfd[1], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
	shutdown(pfd[0], SHUT_WR);	/* the guest only reads */
#ifdef SO_NOSIGPIPE
	int one = 1;
	setsockopt(pfd[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
	fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
	if (cloexec)
		fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
	struct maps_job *j = calloc(1, sizeof *j);
	if (!j) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	j->wfd = pfd[1];
	/* the first lines, now; done if they were all */
	j->len = mem_maps_text(&j->cursor, j->buf, sizeof j->buf);
	if (!j->len) {
		close(pfd[1]);
		free(j);
		return pfd[0];
	}
	/* without blocking: the reader is this thread, not reading yet; what
	   doesn't fit goes to the writer thread */
	int fl = fcntl(pfd[1], F_GETFL);
	fcntl(pfd[1], F_SETFL, fl | O_NONBLOCK);
	while (j->off < j->len) {
		ssize_t w = write(pfd[1], j->buf + j->off, j->len - j->off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		j->off += (size_t)w;
	}
	fcntl(pfd[1], F_SETFL, fl);
	if (j->off == j->len && j->cursor == UINT32_MAX) {	/* all of it */
		close(pfd[1]);
		free(j);
		return pfd[0];
	}
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, 64 << 10);
	int r = pthread_create(&th, &at, maps_writer, j);
	pthread_attr_destroy(&at);
	if (r) {
		close(pfd[0]);
		close(pfd[1]);
		free(j);
		return -1;
	}
	return pfd[0];
}

#endif

int procfs_open(const char *path, uint32_t flags)
{
	const char *rest = proc_self(path);
	uint64_t id;
	bool maps = rest && !strcmp(rest, "maps");
	bool idreg = !rest && cpu_id_file(path, &id);
	if (!maps && !idreg)
		return -1;
#ifdef __APPLE__
	if (maps)
		return maps_lazy((flags & A_O_CLOEXEC) != 0);
#else
	if (maps)
		return maps_pipe((flags & A_O_CLOEXEC) != 0);
#endif
	int fd = host_anon_file("runway-proc", (flags & A_O_CLOEXEC) != 0);
	if (fd < 0)
		return -1;
	FILE *f = fdopen(dup(fd), "w");
	fprintf(f, "0x%016llx\n", (unsigned long long)id);
	fclose(f);
	lseek(fd, 0, SEEK_SET);
	return fd;
}

int procfs_readlink(const char *path, char *buf, size_t size)
{
	const char *rest = proc_self(path);
	if (!rest || strcmp(rest, "exe") || !image_path_abs)
		return -1;
	size_t n = strlen(image_path_abs);
	if (n > size)
		n = size;
	memcpy(buf, image_path_abs, n);
	return (int)n;
}
