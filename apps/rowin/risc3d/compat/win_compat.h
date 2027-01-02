/*
 * win_compat.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* win_compat.h: what Andy's rol-3d.c takes from Linux, on Windows (RoWin's
   player, rowin-3d.exe; included before rol-3d.c by the build, and by the
   stand-in headers beside it). Free of <windows.h>, whose macros (near,
   far, ...) would meet rol-3d.c's names: win_compat.c does the work.

   - Sockets are Windows's AF_UNIX stream sockets (Windows 10 1803 on),
     numbered from R3DW_FD0 so read, write and close can tell them from the
     C library's files.
   - memfd_create makes a paging-file section, reserved large and
     committed as ftruncate grows it, as Runway's own memfds are; mmap maps
     it.
   - SCM_RIGHTS: Windows's AF_UNIX sockets don't pass descriptors. The
     player's first message on a connection goes with a header (struct
     r3dw_head) carrying the section, duplicated into Runway's process,
     which Runway turns into a memfd for RISC OS (engine/win/net.c).
   - fork, the DRM ioctls, users and groups are stand-ins that fail: on
     Windows the player starts a process per context itself (main's
     _WIN32 part), and there's no display card to open. */
#ifndef ROWIN_WIN_COMPAT_H
#define ROWIN_WIN_COMPAT_H
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define R3DW_FD0 4096		/* sockets and memfds: R3DW_FD0 up */

/* ---- dlfcn: not used (EGL is egl_wgl.c's) ---- */
#define RTLD_NOW 2
#define RTLD_GLOBAL 0x100
static inline void *dlopen(const char *n, int f) { (void)n; (void)f; return 0; }
static inline void *dlsym(void *h, const char *n) { (void)h; (void)n; return 0; }
static inline char *dlerror(void) { return (char *)"no dlopen on Windows"; }

/* ---- users and groups: one user ---- */
#ifndef _UID_T_DEFINED
typedef unsigned r3dw_uid_t;
#define uid_t r3dw_uid_t
#define gid_t r3dw_uid_t
#endif
struct passwd { char *pw_dir; };
struct group { gid_t gr_gid; };
static inline uid_t getuid(void) { return 1; }
static inline struct passwd *getpwuid(uid_t u) { (void)u; return 0; }
static inline struct group *getgrnam(const char *n) { (void)n; return 0; }
static inline int setgroups(size_t n, const gid_t *g) { (void)n; (void)g; return -1; }
static inline int setgid(gid_t g) { (void)g; return -1; }
static inline int setuid(uid_t u) { (void)u; return -1; }
static inline int chown(const char *p, uid_t u, gid_t g) { (void)p; (void)u; (void)g; return -1; }
#ifndef S_ISCHR
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SIGCHLD
#define SIGCHLD 17
#endif
#define mkdir(p, m) _mkdir(p)
#define chmod(p, m) 0
static inline int fork(void) { errno = ENOSYS; return -1; }
static inline int pipe(int *p) { return _pipe(p, 65536, _O_BINARY); }
int r3dw_setenv(const char *n, const char *v, int over);
#define setenv(n, v, o) r3dw_setenv(n, v, o)
static inline void *memmem(const void *h, size_t hl, const void *n, size_t nl)
{
	const char *a = (const char *)h;
	if (!nl)
		return (void *)a;
	for (size_t i = 0; i + nl <= hl; i++)
		if (a[i] == *(const char *)n && !memcmp(a + i, n, nl))
			return (void *)(a + i);
	return 0;
}

/* ---- ioctl: no display card ---- */
static inline int ioctl(int fd, unsigned long r, ...) { (void)fd; (void)r; errno = ENOTTY; return -1; }

/* ---- memfds and mappings ---- */
#define MFD_CLOEXEC 1u
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FAILED ((void *)-1)
int memfd_create(const char *name, unsigned flags);
int r3dw_ftruncate(int fd, int64_t size);
#define ftruncate(f, s) r3dw_ftruncate(f, s)
void *mmap(void *at, size_t len, int prot, int flags, int fd, int64_t off);
int munmap(void *p, size_t len);

/* ---- sockets ---- */
typedef int socklen_t;
typedef unsigned short sa_family_t;
#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_SEQPACKET 5
#define SOCK_CLOEXEC 0
#define SOL_SOCKET 1
#define SCM_RIGHTS 1
#define MSG_NOSIGNAL 0
struct sockaddr { sa_family_t sa_family; char sa_data[14]; };
struct sockaddr_un { sa_family_t sun_family; char sun_path[108]; };
struct iovec { void *iov_base; size_t iov_len; };
struct msghdr {
	void *msg_name;
	socklen_t msg_namelen;
	struct iovec *msg_iov;
	size_t msg_iovlen;
	void *msg_control;
	size_t msg_controllen;
	int msg_flags;
};
struct cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; };
#define CMSG_ALIGN(n) (((n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define CMSG_SPACE(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + CMSG_ALIGN(n))
#define CMSG_LEN(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (n))
#define CMSG_DATA(c) ((unsigned char *)(c) + CMSG_ALIGN(sizeof(struct cmsghdr)))
#define CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(m)->msg_control : (struct cmsghdr *)0)
int r3dw_socket(int af, int type, int proto);
int r3dw_bind(int s, const struct sockaddr *a, socklen_t l);
int r3dw_listen(int s, int n);
int r3dw_connect(int s, const struct sockaddr *a, socklen_t l);
int accept4(int s, struct sockaddr *a, socklen_t *l, int flags);
ssize_t r3dw_send(int s, const void *b, size_t n, int flags);
ssize_t r3dw_recv(int s, void *b, size_t n, int flags);
ssize_t sendmsg(int s, const struct msghdr *m, int flags);
#define socket(a, t, p) r3dw_socket(a, t, p)
#define bind(s, a, l) r3dw_bind(s, a, l)
#define listen(s, n) r3dw_listen(s, n)
#define connect(s, a, l) r3dw_connect(s, a, l)
#define send(s, b, n, f) r3dw_send(s, b, n, f)
#define recv(s, b, n, f) r3dw_recv(s, b, n, f)

/* poll: sockets only */
#define POLLIN 1
#define POLLOUT 4
struct pollfd { int fd; short events, revents; };
int poll(struct pollfd *p, unsigned n, int ms);

/* read, write and close: the C library's, or ours from R3DW_FD0 */
ssize_t r3dw_read(int fd, void *b, size_t n);
ssize_t r3dw_write(int fd, const void *b, size_t n);
int r3dw_close(int fd);
#define read(f, b, n) r3dw_read(f, b, n)
#define write(f, b, n) r3dw_write(f, b, n)
#define close(f) r3dw_close(f)

/* What Runway reads ahead of the player's first message on a context's
   connection (engine/win/net.c keeps the same layout). */
struct r3dw_head {
	uint32_t magic;		/* R3DW_MAGIC */
	uint32_t size;		/* the section's length in use (ftruncate's) */
	uint64_t section;	/* its handle in Runway's process, or 0 */
};
#define R3DW_MAGIC 0x57443352u	/* "R3DW" */

/* RoWin's own: main's _WIN32 part (rol-3d-win.diff) */
int rowin_accept_one(const char *path, const char *event, const char *runway_pid);
int rowin_share_listen(void);
void rowin_share_end(void);
void rowin_info_loop(const char *path, const char *event, const char *kind);
void rowin_egl_table(void **fns);
const char *rowin_es_shader(const char *src, int len, int *outlen);
#endif
