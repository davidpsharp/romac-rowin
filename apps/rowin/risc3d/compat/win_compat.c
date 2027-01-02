/*
 * win_compat.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* win_compat.c: win_compat.h's Linux calls for Andy's rol-3d.c, on Win32
 * (RoWin's player, rowin-3d.exe), and the player's two ways of starting
 * on Windows (rowin_accept_one, rowin_info_loop).
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <afunix.h>
#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R3DW_FD0 4096
#define NOBJ 64
#define MEMFD_RESERVE (1ull << 30)	/* as Runway's memfds (win/syscall.c) */

struct r3dw_head {
	uint32_t magic;
	uint32_t size;
	uint64_t section;
};
#define R3DW_MAGIC 0x57443352u

/* our descriptors: a socket, or a memfd's section */
static struct obj {
	int used;
	SOCKET s;
	int headed;		/* the first message has gone, with its header */
	HANDLE sec;
	uint8_t *view;
	uint64_t size, committed;
} objs[NOBJ];

static HANDLE runway;		/* Runway's process, for DuplicateHandle */

static struct obj *get(int fd)
{
	if (fd < R3DW_FD0 || fd >= R3DW_FD0 + NOBJ || !objs[fd - R3DW_FD0].used)
		return NULL;
	return &objs[fd - R3DW_FD0];
}

/* (contexts that share are threads of one player) */
static int add(struct obj *o)
{
	static SRWLOCK lock = SRWLOCK_INIT;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < NOBJ; i++)
		if (!objs[i].used) {
			objs[i] = *o;
			objs[i].used = 1;
			ReleaseSRWLockExclusive(&lock);
			return R3DW_FD0 + i;
		}
	ReleaseSRWLockExclusive(&lock);
	errno = EMFILE;
	return -1;
}

static int wsa_errno(void)
{
	switch (WSAGetLastError()) {
	case WSAEWOULDBLOCK: return EAGAIN;
	case WSAEINTR: return EINTR;
	case WSAECONNRESET: case WSAECONNABORTED: case WSAESHUTDOWN: return EPIPE;
	case WSAENOTSOCK: return EBADF;
	default: return EIO;
	}
}

static void wsa_up(void)
{
	static int done;
	if (!done) {
		WSADATA wd;
		WSAStartup(MAKEWORD(2, 2), &wd);
		done = 1;
	}
}

int r3dw_setenv(const char *n, const char *v, int over)
{
	if (!over && getenv(n))
		return 0;
	return _putenv_s(n, v) ? -1 : 0;
}

/* ---- memfds ---- */

int memfd_create(const char *name, unsigned flags)
{
	(void)name;
	(void)flags;
	struct obj o = { 0 };
	o.s = INVALID_SOCKET;
	o.sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE,
				   (DWORD)(MEMFD_RESERVE >> 32), (DWORD)MEMFD_RESERVE, NULL);
	if (o.sec)
		o.view = MapViewOfFile(o.sec, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)MEMFD_RESERVE);
	if (!o.view) {
		if (o.sec)
			CloseHandle(o.sec);
		errno = ENOMEM;
		return -1;
	}
	int fd = add(&o);
	if (fd < 0) {
		UnmapViewOfFile(o.view);
		CloseHandle(o.sec);
	}
	return fd;
}

int r3dw_ftruncate(int fd, int64_t size)
{
	struct obj *o = get(fd);
	if (!o || !o->sec) {
		/* a C library file */
		return _chsize_s(fd, size) ? -1 : 0;
	}
	if (size < 0 || (uint64_t)size > MEMFD_RESERVE) {
		errno = EFBIG;
		return -1;
	}
	uint64_t want = ((uint64_t)size + 0xFFFF) & ~0xFFFFull;
	if (want > o->committed) {
		if (!VirtualAlloc(o->view + o->committed, (SIZE_T)(want - o->committed), MEM_COMMIT, PAGE_READWRITE)) {
			errno = ENOMEM;
			return -1;
		}
		o->committed = want;
	}
	o->size = (uint64_t)size;
	return 0;
}

void *mmap(void *at, size_t len, int prot, int flags, int fd, int64_t off)
{
	(void)at;
	(void)prot;
	(void)flags;
	struct obj *o = get(fd);
	if (!o || !o->sec || off < 0 || (uint64_t)off + len > o->committed) {
		errno = EINVAL;
		return (void *)-1;
	}
	return o->view + off;	/* (the memfd's own view, which munmap takes away) */
}

int munmap(void *p, size_t len)
{
	(void)len;
	return UnmapViewOfFile(p) ? 0 : -1;
}

/* ---- sockets ---- */

int r3dw_socket(int af, int type, int proto)
{
	(void)af;
	(void)type;
	(void)proto;
	wsa_up();
	struct obj o = { 0 };
	o.s = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
	if (o.s == INVALID_SOCKET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	int fd = add(&o);
	if (fd < 0)
		closesocket(o.s);
	return fd;
}

/* rol-3d.c's own listeners use Linux's abstract names: not on Windows
   (main's _WIN32 part listens through rowin_accept_one instead) */
int r3dw_bind(int s, const struct sockaddr *a, int l)
{
	(void)s;
	(void)a;
	(void)l;
	errno = EADDRNOTAVAIL;
	return -1;
}

/* (the display overlay's: there's none on Windows) */
int r3dw_connect(int s, const struct sockaddr *a, int l)
{
	(void)s;
	(void)a;
	(void)l;
	errno = ECONNREFUSED;
	return -1;
}

int r3dw_listen(int s, int n)
{
	struct obj *o = get(s);
	if (!o || listen(o->s, n)) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

int accept4(int s, struct sockaddr *a, int *l, int flags)
{
	(void)a;
	(void)l;
	(void)flags;
	struct obj *o = get(s);
	if (!o) {
		errno = EBADF;
		return -1;
	}
	struct obj n = { 0 };
	n.s = accept(o->s, NULL, NULL);
	if (n.s == INVALID_SOCKET) {
		errno = wsa_errno();
		return -1;
	}
	int fd = add(&n);
	if (fd < 0)
		closesocket(n.s);
	return fd;
}

static int send_all(SOCKET s, const char *b, size_t n)
{
	while (n) {
		int r = send(s, b, (int)n, 0);
		if (r <= 0) {
			errno = wsa_errno();
			return -1;
		}
		b += r;
		n -= (size_t)r;
	}
	return 0;
}

/* data, with the header first on a connection's first message */
static ssize_t send_with(struct obj *o, const void *b, size_t n, HANDLE sec, uint64_t size)
{
	if (!o->headed) {
		struct r3dw_head h = { R3DW_MAGIC, (uint32_t)size, 0 };
		HANDLE dup = NULL;
		if (sec && runway && DuplicateHandle(GetCurrentProcess(), sec, runway, &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
			h.section = (uint64_t)(uintptr_t)dup;
		o->headed = 1;
		size_t all = sizeof h + n;
		char *m = malloc(all);
		memcpy(m, &h, sizeof h);
		memcpy(m + sizeof h, b, n);
		int r = send_all(o->s, m, all);
		free(m);
		return r ? -1 : (ssize_t)n;
	}
	return send_all(o->s, b, n) ? -1 : (ssize_t)n;
}

ssize_t r3dw_send(int s, const void *b, size_t n, int flags)
{
	(void)flags;
	struct obj *o = get(s);
	if (!o || o->s == INVALID_SOCKET) {
		errno = EBADF;
		return -1;
	}
	return send_with(o, b, n, NULL, 0);
}

ssize_t r3dw_recv(int s, void *b, size_t n, int flags)
{
	(void)flags;
	struct obj *o = get(s);
	if (!o || o->s == INVALID_SOCKET) {
		errno = EBADF;
		return -1;
	}
	int r = recv(o->s, b, (int)n, 0);
	if (r < 0) {
		errno = wsa_errno();
		return -1;
	}
	return r;
}

/* the rol-3d.c layout of struct msghdr and struct cmsghdr (win_compat.h) */
struct l_iovec { void *iov_base; size_t iov_len; };
struct l_msghdr {
	void *msg_name;
	int msg_namelen;
	struct l_iovec *msg_iov;
	size_t msg_iovlen;
	void *msg_control;
	size_t msg_controllen;
	int msg_flags;
};
struct l_cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; };

ssize_t sendmsg(int s, const struct l_msghdr *m, int flags)
{
	(void)flags;
	struct obj *o = get(s);
	if (!o || o->s == INVALID_SOCKET) {
		errno = EBADF;
		return -1;
	}
	size_t n = 0;
	for (size_t i = 0; i < m->msg_iovlen; i++)
		n += m->msg_iov[i].iov_len;
	char *d = malloc(n ? n : 1);
	size_t at = 0;
	for (size_t i = 0; i < m->msg_iovlen; i++) {
		memcpy(d + at, m->msg_iov[i].iov_base, m->msg_iov[i].iov_len);
		at += m->msg_iov[i].iov_len;
	}
	/* a memfd passed (SCM_RIGHTS): its section, in the header */
	HANDLE sec = NULL;
	uint64_t size = 0;
	if (m->msg_control && m->msg_controllen >= sizeof(struct l_cmsghdr)) {
		const struct l_cmsghdr *c = m->msg_control;
		if (c->cmsg_level == 1 && c->cmsg_type == 1) {
			int fd;
			memcpy(&fd, (const char *)c + ((sizeof *c + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1)), sizeof fd);
			struct obj *f = get(fd);
			if (f && f->sec) {
				sec = f->sec;
				size = f->size;
			}
		}
	}
	if (o->headed && sec) {
		free(d);
		errno = EINVAL;	/* (only the first message can carry one) */
		return -1;
	}
	ssize_t r = send_with(o, d, n, sec, size);
	free(d);
	return r;
}

struct l_pollfd { int fd; short events, revents; };

int poll(struct l_pollfd *p, unsigned n, int ms)
{
	WSAPOLLFD w[8];
	if (n > 8)
		n = 8;
	for (unsigned i = 0; i < n; i++) {
		struct obj *o = get(p[i].fd);
		w[i].fd = o ? o->s : INVALID_SOCKET;
		w[i].events = (p[i].events & 1 ? POLLRDNORM : 0) | (p[i].events & 4 ? POLLWRNORM : 0);
		w[i].revents = 0;
	}
	int r = WSAPoll(w, n, ms);
	for (unsigned i = 0; i < n; i++)
		p[i].revents = (short)((w[i].revents & (POLLRDNORM | POLLHUP) ? 1 : 0) | (w[i].revents & POLLWRNORM ? 4 : 0));
	return r;
}

ssize_t r3dw_read(int fd, void *b, size_t n)
{
	if (fd >= R3DW_FD0)
		return r3dw_recv(fd, b, n, 0);
	return _read(fd, b, (unsigned)n);
}

ssize_t r3dw_write(int fd, const void *b, size_t n)
{
	if (fd >= R3DW_FD0)
		return r3dw_send(fd, b, n, 0);
	return _write(fd, b, (unsigned)n);
}

int r3dw_close(int fd)
{
	if (fd < R3DW_FD0)
		return _close(fd);
	struct obj *o = get(fd);
	if (!o) {
		errno = EBADF;
		return -1;
	}
	if (o->s != INVALID_SOCKET)
		closesocket(o->s);
	/* a memfd's view stays: mmap's mapping is that view, until munmap
	   (the section lasts as long as a view of it) */
	if (o->sec)
		CloseHandle(o->sec);
	o->used = 0;
	return 0;
}

/* ---- how Runway starts the player (engine/win/risc3d.c) ---- */

/* a listener at path (a socket file of Runway's folder), then the event
   named set for Runway, which connects RISC OS's socket: our listening
   descriptor, or -1 */
static SOCKET listen_at(const char *path, const char *event)
{
	wsa_up();
	SOCKET l = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
	if (l == INVALID_SOCKET) {
		fprintf(stderr, "rowin-3d: no AF_UNIX sockets (%d)\n", WSAGetLastError());
		return INVALID_SOCKET;
	}
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	DeleteFileA(path);
	if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 8)) {
		fprintf(stderr, "rowin-3d: can't listen at %s (%d)\n", path, WSAGetLastError());
		closesocket(l);
		return INVALID_SOCKET;
	}
	HANDLE ev = event ? OpenEventA(EVENT_MODIFY_STATE, FALSE, event) : NULL;
	if (ev) {
		SetEvent(ev);
		CloseHandle(ev);
	}
	return l;
}

/* Where contexts sharing this player's objects connect (rol-3d 0.20):
   share-<this process> in the folder of the first one's socket, which
   Runway gives them for RISC OS's "rol-3d-<pid>". */
static char share_path[108];

int rowin_share_listen(void)
{
	struct obj o = { 0 };
	o.s = share_path[0] ? listen_at(share_path, NULL) : INVALID_SOCKET;
	if (o.s == INVALID_SOCKET)
		return -1;
	return add(&o);
}

void rowin_share_end(void)
{
	if (share_path[0])
		DeleteFileA(share_path);
}

/* one context: the connection Runway makes at path (within 30 s) */
int rowin_accept_one(const char *path, const char *event, const char *runway_pid)
{
	runway = OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)strtoul(runway_pid, NULL, 10));
	if (!runway)
		fprintf(stderr, "rowin-3d: can't reach RoWin's process (%lu)\n", GetLastError());
	const char *sep = strrchr(path, '\\');
	if (sep && (size_t)snprintf(share_path, sizeof share_path, "%.*s\\share-%lu", (int)(sep - path), path,
				    GetCurrentProcessId()) >= sizeof share_path)
		share_path[0] = 0;	/* (too long for a socket's name: none can share) */
	SOCKET l = listen_at(path, event);
	if (l == INVALID_SOCKET)
		return -1;
	WSAPOLLFD p = { .fd = l, .events = POLLRDNORM };
	SOCKET c = WSAPoll(&p, 1, 30000) > 0 ? accept(l, NULL, NULL) : INVALID_SOCKET;
	closesocket(l);
	DeleteFileA(path);
	if (c == INVALID_SOCKET)
		return -1;
	struct obj o = { 0 };
	o.s = c;
	return add(&o);
}

/* what draws, to each connection at path, until Runway ends (its job
   object ends this process with it) */
void rowin_info_loop(const char *path, const char *event, const char *kind)
{
	SOCKET l = listen_at(path, event);
	if (l == INVALID_SOCKET)
		return;
	for (;;) {
		SOCKET c = accept(l, NULL, NULL);
		if (c == INVALID_SOCKET) {
			Sleep(100);
			continue;
		}
		send_all(c, kind, strlen(kind) + 1);
		closesocket(c);
	}
}
