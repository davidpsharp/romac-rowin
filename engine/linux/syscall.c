/*
 * syscall.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's Linux system calls: the 32-bit ARM EABI (man 2 syscall: SVC #0,
 * the number in R7, arguments in R0-R6, the result in R0), with the layouts of
 * the UAPI headers for arch/arm. Linux back end: most calls go straight to the
 * host's AArch64 kernel, with guest pointers made host pointers and the few
 * structures whose 32-bit layout differs converted.
 *
 * Calls that are Runway's own (memory, signals, threads, seccomp, the ARM
 * private calls) are handled here or in the files they belong to. Any other
 * call returns -ENOSYS and is logged with its number and PC.
 */
#include "runway.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define ARM_UNISTD_NAMES
#include "arm_unistd.h"

/* ---- calling the host ---- */

static int64_t H6(long nr, long a, long b, long c, long d, long e, long f)
{
	long r = syscall(nr, a, b, c, d, e, f);
	return r == -1 ? -errno : r;
}
#define H(nr, ...) H_(nr, __VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define H_(nr, a, b, c, d, e, f, ...) H6(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define H0(nr) H6(nr, 0, 0, 0, 0, 0, 0)

/* arguments: a signed int, an unsigned word, a guest pointer, a 64-bit pair */
#define I(n) ((long)(int32_t)a[n])
#define U(n) ((long)a[n])
#define P(n) ((long)(uintptr_t)GP(a[n]))
#define PAIR(lo, hi) ((long)(int64_t)((uint64_t)a[hi] << 32 | a[lo]))

/* ---- open flags ---- */

/* AArch64 Linux keeps 32-bit ARM's values for O_DIRECTORY, O_NOFOLLOW, O_DIRECT
   and O_LARGEFILE (arch/arm64/include/uapi/asm/fcntl.h), so on this back end
   the flags pass through unchanged. These are where another host's back end
   converts them. */
#define O_ASYNC_BIT 020000u
static long oflags_in(uint32_t f) { return f; }
static uint32_t oflags_out(uint32_t h) { return h; }

/* ---- 32-bit structures ---- */

struct timespec32 { int32_t sec, nsec; };
struct timeval32 { int32_t sec, usec; };
struct iovec32 { uint32_t base, len; };

static bool ts_in(gaddr g, struct timespec *t)
{
	if (!mem_ok(g, 8, false))
		return false;
	struct timespec32 s;
	memcpy(&s, G(g), 8);
	t->tv_sec = s.sec;
	t->tv_nsec = s.nsec;
	return true;
}

static bool ts_out(gaddr g, const struct timespec *t)
{
	if (!mem_ok(g, 8, true))
		return false;
	struct timespec32 s = { (int32_t)t->tv_sec, (int32_t)t->tv_nsec };
	memcpy(G(g), &s, 8);
	return true;
}

/* The ARM struct stat64 (asm/stat.h): 104 bytes. */
struct arm_stat64 {
	uint64_t st_dev;
	uint8_t pad0[4];
	uint32_t st_ino32;
	uint32_t st_mode, st_nlink, st_uid, st_gid;
	uint64_t st_rdev;
	uint8_t pad3[4];
	int64_t st_size;
	uint32_t st_blksize;
	uint64_t st_blocks;
	uint32_t atime, atime_nsec, mtime, mtime_nsec, ctime_, ctime_nsec;
	uint64_t st_ino;
};
_Static_assert(sizeof(struct arm_stat64) == 104, "ARM stat64 is 104 bytes");
_Static_assert(offsetof(struct arm_stat64, st_size) == 48, "stat64 st_size at 48");
_Static_assert(offsetof(struct arm_stat64, st_ino) == 96, "stat64 st_ino at 96");

static int64_t stat_out(int64_t r, const struct stat *st, gaddr g)
{
	if (r < 0)
		return r;
	if (!mem_ok(g, sizeof(struct arm_stat64), true))
		return -EFAULT;
	struct arm_stat64 s;
	memset(&s, 0, sizeof s);
	s.st_dev = st->st_dev;
	s.st_ino32 = (uint32_t)st->st_ino;
	s.st_mode = st->st_mode;
	s.st_nlink = (uint32_t)st->st_nlink;
	s.st_uid = st->st_uid;
	s.st_gid = st->st_gid;
	s.st_rdev = st->st_rdev;
	s.st_size = st->st_size;
	s.st_blksize = (uint32_t)st->st_blksize;
	s.st_blocks = (uint64_t)st->st_blocks;
	s.atime = (uint32_t)st->st_atim.tv_sec;
	s.atime_nsec = (uint32_t)st->st_atim.tv_nsec;
	s.mtime = (uint32_t)st->st_mtim.tv_sec;
	s.mtime_nsec = (uint32_t)st->st_mtim.tv_nsec;
	s.ctime_ = (uint32_t)st->st_ctim.tv_sec;
	s.ctime_nsec = (uint32_t)st->st_ctim.tv_nsec;
	s.st_ino = st->st_ino;
	memcpy(G(g), &s, sizeof s);
	return 0;
}

/* The ARM struct statfs64: packed, 4-byte aligned, 84 bytes. */
struct __attribute__((packed, aligned(4))) arm_statfs64 {
	uint32_t f_type, f_bsize;
	uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
	int32_t f_fsid[2];
	uint32_t f_namelen, f_frsize, f_flags, f_spare[4];
};
_Static_assert(sizeof(struct arm_statfs64) == 84, "ARM statfs64 is 84 bytes");

#include <sys/statfs.h>
static int64_t statfs_out(int64_t r, const struct statfs *h, gaddr g, uint32_t size)
{
	if (r < 0)
		return r;
	if (size != sizeof(struct arm_statfs64))
		return -EINVAL;
	if (!mem_ok(g, size, true))
		return -EFAULT;
	struct arm_statfs64 s;
	memset(&s, 0, sizeof s);
	s.f_type = (uint32_t)h->f_type;
	s.f_bsize = (uint32_t)h->f_bsize;
	s.f_blocks = h->f_blocks;
	s.f_bfree = h->f_bfree;
	s.f_bavail = h->f_bavail;
	s.f_files = h->f_files;
	s.f_ffree = h->f_ffree;
	memcpy(s.f_fsid, &h->f_fsid, 8);
	s.f_namelen = (uint32_t)h->f_namelen;
	s.f_frsize = (uint32_t)h->f_frsize;
	s.f_flags = (uint32_t)h->f_flags;
	memcpy(G(g), &s, sizeof s);
	return 0;
}

/* ---- guest buffers for the host ---- */

/* A buffer the host reads (out = false) or fills (out = true): the guest's
   memory itself where it is in place (every page, with 4 KB host pages),
   otherwise a copy, put back by buf_done. With bigger host pages a page of a
   shared file can be elsewhere ("indirect", mem_packed.c). */
struct gbuf {
	void *p;
	gaddr g;
	uint32_t len;
	bool copy, out;
};
static void *buf_get(struct gbuf *b, gaddr g, uint32_t len, bool out)
{
	*b = (struct gbuf){ GP(g), g, len, false, out };
	if (!g || mem_direct(g, len))
		return b->p;
	b->copy = true;
	b->p = malloc(len ? len : 1);
	if (!out)
		mem_copy_in(b->p, g, len);
	return b->p;
}
static int64_t buf_done(struct gbuf *b, int64_t n)
{
	if (b->copy) {
		if (b->out && n > 0)
			mem_copy_out(b->g, b->p, (uint32_t)(n < b->len ? n : b->len));
		free(b->p);
	}
	return n;
}

/* An ARM iovec array as the host's (out: the host fills the buffers); NULL
   and *err set if it can't be read. Copies, where a buffer isn't in place,
   are kept after the array; iov_done puts them back and frees it. */
static struct iovec *iov_in(gaddr g, uint32_t n, int64_t *err, bool out)
{
	if (n > 1024) {
		*err = -EINVAL;
		return NULL;
	}
	if (!mem_ok(g, n * 8u, false)) {
		*err = -EFAULT;
		return NULL;
	}
	struct iovec *v = calloc(n ? n : 1, sizeof *v + sizeof(struct gbuf));
	struct gbuf *b = (struct gbuf *)(v + (n ? n : 1));
	for (uint32_t i = 0; i < n; i++) {
		struct iovec32 x;
		memcpy(&x, G(g + i * 8), 8);
		v[i].iov_base = buf_get(&b[i], x.base, x.len, out);
		v[i].iov_len = x.len;
	}
	return v;
}
static int64_t iov_done(struct iovec *v, uint32_t n, int64_t r)
{
	struct gbuf *b = (struct gbuf *)(v + (n ? n : 1));
	int64_t left = r;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t part = left > 0 ? (uint32_t)(left < b[i].len ? left : b[i].len) : 0;
		buf_done(&b[i], b[i].out ? part : 0);
		left -= part;
	}
	free(v);
	return r;
}

/* ---- sockets: struct msghdr and its control messages ---- */

struct arm_msghdr {
	uint32_t name, namelen, iov, iovlen, control, controllen, flags;
};
#define A_CMSG_ALIGN(n) (((n) + 3u) & ~3u)
#define A_CMSG_HDR 12u

static int64_t do_sendmsg(int fd, gaddr gm, uint32_t flags)
{
	if (!mem_ok(gm, sizeof(struct arm_msghdr), false))
		return -EFAULT;
	struct arm_msghdr m;
	memcpy(&m, G(gm), sizeof m);
	int64_t r = 0;
	struct iovec *iov = iov_in(m.iov, m.iovlen, &r, false);
	if (!iov)
		return r;
	struct msghdr h = { GP(m.name), m.namelen, iov, m.iovlen, NULL, 0, 0 };
	uint8_t *ctl = NULL;
	if (m.control && m.controllen) {
		if (!mem_ok(m.control, m.controllen, false)) {
			iov_done(iov, m.iovlen, 0);
			return -EFAULT;
		}
		ctl = calloc(1, m.controllen * 2 + 64);
		size_t out = 0;
		for (uint32_t off = 0; off + A_CMSG_HDR <= m.controllen;) {
			uint32_t len, level, type;
			memcpy(&len, G(m.control + off), 4);
			memcpy(&level, G(m.control + off + 4), 4);
			memcpy(&type, G(m.control + off + 8), 4);
			if (len < A_CMSG_HDR || off + len > m.controllen)
				break;
			struct cmsghdr *c = (struct cmsghdr *)(ctl + out);
			c->cmsg_len = CMSG_LEN(len - A_CMSG_HDR);
			c->cmsg_level = (int)level;
			c->cmsg_type = (int)type;
			memcpy(CMSG_DATA(c), G(m.control + off + A_CMSG_HDR), len - A_CMSG_HDR);
			out += CMSG_SPACE(len - A_CMSG_HDR);
			off += A_CMSG_ALIGN(len);
		}
		h.msg_control = ctl;
		h.msg_controllen = out;
	}
	r = H(SYS_sendmsg, fd, &h, flags);
	free(ctl);
	iov_done(iov, m.iovlen, 0);
	return r;
}

static int64_t do_recvmsg(int fd, gaddr gm, uint32_t flags)
{
	if (!mem_ok(gm, sizeof(struct arm_msghdr), true))
		return -EFAULT;
	struct arm_msghdr m;
	memcpy(&m, G(gm), sizeof m);
	int64_t r = 0;
	struct iovec *iov = iov_in(m.iov, m.iovlen, &r, true);
	if (!iov)
		return r;
	if (m.control && !mem_ok(m.control, m.controllen, true)) {
		r = iov_done(iov, m.iovlen, r);
		return -EFAULT;
	}
	size_t hlen = m.control ? m.controllen * 2 + 64 : 0;
	uint8_t *ctl = hlen ? calloc(1, hlen) : NULL;
	struct msghdr h = { GP(m.name), m.namelen, iov, m.iovlen, ctl, hlen, 0 };
	r = H(SYS_recvmsg, fd, &h, flags);
	if (r >= 0) {
		uint32_t out = 0;
		for (struct cmsghdr *c = h.msg_controllen ? CMSG_FIRSTHDR(&h) : NULL; c; c = CMSG_NXTHDR(&h, c)) {
			uint32_t dlen = (uint32_t)(c->cmsg_len - CMSG_LEN(0));
			if (out + A_CMSG_HDR + dlen > m.controllen) {
				h.msg_flags |= MSG_CTRUNC;
				break;
			}
			uint32_t hdr[3] = { A_CMSG_HDR + dlen, (uint32_t)c->cmsg_level, (uint32_t)c->cmsg_type };
			memcpy(G(m.control + out), hdr, 12);
			memcpy(G(m.control + out + A_CMSG_HDR), CMSG_DATA(c), dlen);
			out += A_CMSG_ALIGN(A_CMSG_HDR + dlen);
		}
		m.controllen = out < m.controllen ? out : m.controllen;
		m.namelen = h.msg_namelen;
		m.flags = (uint32_t)h.msg_flags;
		memcpy(G(gm), &m, sizeof m);
	}
	free(ctl);
	r = iov_done(iov, m.iovlen, r);
	return r;
}

/* ---- ioctl ---- */

static int64_t do_ioctl(int fd, uint32_t cmd, uint32_t arg, gaddr pc)
{
	switch (cmd) {
	/* terminal calls with a pointer; struct termios and winsize are the
	   same on both */
	case 0x5401: case 0x5402: case 0x5403: case 0x5404:	/* TCGETS, TCSETS, TCSETSW, TCSETSF */
	case 0x540F: case 0x5410:				/* TIOCGPGRP, TIOCSPGRP */
	case 0x5413: case 0x5414:				/* TIOCGWINSZ, TIOCSWINSZ */
	case 0x541B: case 0x5421:				/* FIONREAD, FIONBIO */
		return H(SYS_ioctl, fd, cmd, GP(arg));
	/* with an integer or nothing */
	case 0x5409: case 0x540A: case 0x540B:			/* TCSBRK, TCXONC, TCFLSH */
	case 0x540E: case 0x5422:				/* TIOCSCTTY, TIOCNOTTY */
	case 0x5450: case 0x5451:				/* FIONCLEX, FIOCLEX */
		return H(SYS_ioctl, fd, cmd, arg);
	}
	if ((cmd & 0xff00) == 0x8900) {	/* SIOC*: struct ifreq and ifconf differ */
		rw_log("ioctl %08x (socket) at pc %08x: not built, -ENOSYS", cmd, pc);
		return -ENOSYS;
	}
	if ((cmd >> 16) & 0x3fff)	/* _IOC with a size: a pointer to that many bytes */
		return H(SYS_ioctl, fd, cmd, GP(arg));
	return H(SYS_ioctl, fd, cmd, arg);
}

/* ---- fcntl ---- */

static int64_t do_fcntl(int fd, uint32_t cmd, uint32_t arg)
{
	switch (cmd) {
	case 0: case 1030:		/* F_DUPFD, F_DUPFD_CLOEXEC */
	case 1: case 2:			/* F_GETFD, F_SETFD */
	case 1024: case 1025: case 1026: /* F_SETLEASE, F_GETLEASE, F_NOTIFY */
	case 1031: case 1032: case 1033: case 1034: /* pipe size, seals */
		return H(SYS_fcntl, fd, cmd, arg);
	case 3: {			/* F_GETFL */
		int64_t r = H(SYS_fcntl, fd, cmd, 0);
		if (r >= 0) {
			r = oflags_out((uint32_t)r);
			if (async_is_on(fd))
				r |= O_ASYNC_BIT;
		}
		return r;
	}
	case 4: {			/* F_SETFL: O_ASYNC is Runway's (guest signals) */
		int64_t r = H(SYS_fcntl, fd, cmd, oflags_in(arg & ~O_ASYNC_BIT));
		if (r == 0)
			r = async_set(fd, (arg & O_ASYNC_BIT) != 0);
		return r;
	}
	case 12: case 13: case 14:	/* F_GETLK64, F_SETLK64, F_SETLKW64: the host's flock */
		return H(SYS_fcntl, fd, cmd - 7, GP(arg));
	case 36: case 37: case 38:	/* F_OFD_*: struct flock64 */
		return H(SYS_fcntl, fd, cmd, GP(arg));
	case 8: return async_setown(fd, (int32_t)arg);	/* F_SETOWN */
	case 9: return async_getown(fd);		/* F_GETOWN */
	case 10: return async_setsig(fd, (int32_t)arg);	/* F_SETSIG */
	case 11: return async_getsig(fd);		/* F_GETSIG */
	case 5: case 6: case 7:		/* F_GETLK etc. with the 32-bit struct flock */
	default:
		rw_log("fcntl command %u: not built, -EINVAL", cmd);
		return -EINVAL;
	}
}

/* ---- prctl ---- */

#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define SECCOMP_MODE_STRICT 1
#define SECCOMP_MODE_FILTER 2

static int64_t do_prctl(struct gthread *t, const uint32_t *a)
{
	switch (a[0]) {
	case PR_SET_SECCOMP:
		if (a[1] == SECCOMP_MODE_FILTER)
			return seccomp_install(t, a[2]);
		return -EINVAL;
	case PR_GET_SECCOMP:
		return t->filters ? SECCOMP_MODE_FILTER : 0;
	case PR_SET_NO_NEW_PRIVS:
		if (a[1] != 1 || a[2] || a[3] || a[4])
			return -EINVAL;
		t->no_new_privs = true;
		return 0;
	case PR_GET_NO_NEW_PRIVS:
		return t->no_new_privs;
	case PR_SET_NAME:
		if (!mem_ok(a[1], 1, false))
			return -EFAULT;
		strncpy(t->name, (const char *)G(a[1]), 15);
		return 0;
	case PR_GET_NAME:
		if (!mem_ok(a[1], 16, true))
			return -EFAULT;
		memcpy(G(a[1]), t->name, 16);
		return 0;
	case PR_SET_PDEATHSIG:
	case PR_SET_DUMPABLE:
		return 0;
	case PR_GET_DUMPABLE:
		return 1;
	default:
		/* includes riscos-linux's own PR_RISCOS_SWI and PR_RISCOS_UND, which
		   a standard kernel refuses */
		return -EINVAL;
	}
}

/* ---- the log of calls Runway doesn't build ---- */

static const char *nr_name(uint32_t nr)
{
	if (nr < sizeof arm_nr_names / sizeof arm_nr_names[0] && arm_nr_names[nr])
		return arm_nr_names[nr];
	switch (nr) {
	case ARM_NR_cacheflush: return "cacheflush";
	case ARM_NR_set_tls: return "set_tls";
	case ARM_NR_get_tls: return "get_tls";
	case ARM_NR_breakpoint: return "breakpoint";
	case ARM_NR_usr26: return "usr26";
	case ARM_NR_usr32: return "usr32";
	}
	return "?";
}

static int64_t not_built(uint32_t nr, gaddr pc)
{
	static unsigned seen[512];
	unsigned *n = nr < 512 ? &seen[nr] : NULL;
	if (!n || (*n)++ < 3)
		rw_log("ENOSYS: system call %u (%s) at pc %08x", nr, nr_name(nr), pc);
	return -ENOSYS;
}

/* ---- signals from system calls ---- */

/* EPIPE from a write to a pipe or socket also sends SIGPIPE (write(2)). */
static int64_t epipe(struct gthread *t, int64_t r, bool nosignal)
{
	if (r == -EPIPE && !nosignal) {
		struct siginfo32 info;
		sig_init_info(&info, 13 /* SIGPIPE */, 0 /* SI_USER */);
		info.f[0] = (uint32_t)getpid();
		threads_lock_list();
		sig_send_thread(t, &info, NULL);
		threads_unlock_list();
	}
	return r;
}

/* A sleep a guest signal ends: ppoll with no descriptors. Fills `left` on
   EINTR. */
static int64_t sleep_for(struct gthread *t, int clock, int flags, const struct timespec *req, struct timespec *left)
{
	struct timespec rel = *req;
	if (req->tv_nsec < 0 || req->tv_nsec >= 1000000000L || req->tv_sec < 0)
		return -EINVAL;
	if (flags & 1) {	/* TIMER_ABSTIME */
		struct timespec now;
		clock_gettime(clock, &now);
		int64_t ns = (req->tv_sec - now.tv_sec) * 1000000000LL + (req->tv_nsec - now.tv_nsec);
		if (ns <= 0)
			return 0;
		rel.tv_sec = ns / 1000000000LL;
		rel.tv_nsec = ns % 1000000000LL;
	}
	struct timespec start, end;
	clock_gettime(CLOCK_MONOTONIC, &start);
	int64_t r = blocking_ppoll(t, NULL, 0, &rel);
	if (r == -EINTR && left && !(flags & 1)) {
		clock_gettime(CLOCK_MONOTONIC, &end);
		int64_t ns = (rel.tv_sec - (end.tv_sec - start.tv_sec)) * 1000000000LL +
			     (rel.tv_nsec - (end.tv_nsec - start.tv_nsec));
		if (ns < 0)
			ns = 0;
		left->tv_sec = ns / 1000000000LL;
		left->tv_nsec = ns % 1000000000LL;
	}
	return r < 0 ? r : 0;
}

/* ---- the calls ---- */

void do_syscall(struct gthread *t, tarmac_user_state *s)
{
	const uint32_t *a = s->r;
	uint32_t nr = s->r[7];
	gaddr pc = s->r[15] - 4;
	int64_t r;
	struct stat st;
	struct statfs sf;
	struct timespec ts, ts2;
	struct gbuf gb;

	switch (nr) {
	/* processes and threads */
	case ARM_NR_exit:
		thread_exit(t, I(0));
	case ARM_NR_exit_group:
		if (opt.stats) {
			uint64_t fast, slow;
			swi_stats(&fast, &slow);
			rw_log("SWIs: %llu in the run, %llu through an exit", (unsigned long long)fast,
			       (unsigned long long)slow);
		}
		code_stats_end();
		fflush(NULL);
		syscall(SYS_exit_group, I(0));
		__builtin_unreachable();
	case ARM_NR_clone:
		r = thread_clone(t, s, a[0], a[1], a[2], a[3], a[4]);
		break;
	case ARM_NR_getpid: r = H0(SYS_getpid); break;
	case ARM_NR_getppid: r = H0(SYS_getppid); break;
	case ARM_NR_gettid: r = t->tid; break;
	case ARM_NR_set_tid_address:
		t->clear_child_tid = a[0];
		r = t->tid;
		break;
	case ARM_NR_set_robust_list:	/* its list is in the 32-bit layout; nothing uses it here */
		r = 0;
		break;
	case ARM_NR_getuid32: r = H0(SYS_getuid); break;
	case ARM_NR_geteuid32: r = H0(SYS_geteuid); break;
	case ARM_NR_getgid32: r = H0(SYS_getgid); break;
	case ARM_NR_getegid32: r = H0(SYS_getegid); break;
	case ARM_NR_getgroups32: r = H(SYS_getgroups, I(0), P(1)); break;
	case ARM_NR_getpgid: r = H(SYS_getpgid, I(0)); break;
	case ARM_NR_setpgid: r = H(SYS_setpgid, I(0), I(1)); break;
	case ARM_NR_getsid: r = H(SYS_getsid, I(0)); break;
	case ARM_NR_setsid: r = H0(SYS_setsid); break;
	case ARM_NR_umask: r = H(SYS_umask, U(0)); break;
	case ARM_NR_prctl: r = do_prctl(t, a); break;
	case ARM_NR_seccomp:
		r = a[0] == 1 /* SECCOMP_SET_MODE_FILTER */ && a[1] == 0 ? seccomp_install(t, a[2]) : -EINVAL;
		break;
	case ARM_NR_ptrace:	/* answered as for a process that may not trace */
		r = -EPERM;
		break;
	case ARM_NR_uname: {
		struct utsname u;
		if (!mem_ok(a[0], sizeof u, true)) {
			r = -EFAULT;
			break;
		}
		r = H(SYS_uname, &u);
		if (r == 0) {
			strcpy(u.machine, "armv8l");	/* a 32-bit process on an ARMv8 kernel */
			memcpy(G(a[0]), &u, sizeof u);
		}
		break;
	}
	case ARM_NR_sched_yield: r = H0(SYS_sched_yield); break;
	case ARM_NR_sched_getaffinity: r = H(SYS_sched_getaffinity, I(0), U(1), P(2)); break;
	case ARM_NR_sched_setaffinity: r = H(SYS_sched_setaffinity, I(0), U(1), P(2)); break;
	case ARM_NR_getpriority: r = H(SYS_getpriority, I(0), I(1)); break;
	case ARM_NR_setpriority: r = H(SYS_setpriority, I(0), I(1), I(2)); break;
	case ARM_NR_prlimit64: r = H(SYS_prlimit64, I(0), I(1), P(2), P(3)); break;
	case ARM_NR_ugetrlimit: {
		uint64_t lim[2];
		r = H(SYS_prlimit64, 0, I(0), NULL, lim);
		if (r == 0) {
			if (!mem_ok(a[1], 8, true)) {
				r = -EFAULT;
				break;
			}
			uint32_t l[2];
			for (int i = 0; i < 2; i++)
				l[i] = lim[i] > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)lim[i];
			memcpy(G(a[1]), l, 8);
		}
		break;
	}
	case ARM_NR_getrandom: r = H(SYS_getrandom, P(0), U(1), U(2)); break;

	/* the ARM private calls */
	case ARM_NR_set_tls:
		s->tpidruro = a[0];
		r = 0;
		break;
	case ARM_NR_get_tls:
		r = s->tpidruro;
		break;
	case ARM_NR_cacheflush:
		/* Tarmac sees the processors' own stores into code; this is for code
		   that arrived another way (read(2) into memory, say). */
		if (a[1] > a[0])
			threads_invalidate_code(a[0], a[1] - a[0]);
		else
			threads_invalidate_code(0, 0xFFFFF000u);
		r = 0;
		break;

	/* memory */
	case ARM_NR_mmap2:
		r = mem_mmap(a[0], a[1], a[2], a[3], I(4), (uint64_t)a[5] << 12);
		break;
	case ARM_NR_munmap: r = mem_munmap(a[0], a[1]); break;
	case ARM_NR_mprotect: r = mem_mprotect(a[0], a[1], a[2]); break;
	case ARM_NR_mremap: r = mem_mremap(a[0], a[1], a[2], a[3], a[4]); break;
	case ARM_NR_mincore: {
		uint32_t n = (uint32_t)(((uint64_t)a[1] + GPAGE - 1) >> GPAGE_SHIFT);
		if (n && !mem_ok(a[2], n, true))
			r = -EFAULT;
		else
			r = mem_mincore(a[0], a[1], n ? G(a[2]) : NULL);
		break;
	}
	case ARM_NR_brk: r = mem_brk(a[0]); break;
	case ARM_NR_madvise: r = H(SYS_madvise, G(a[0]), U(1), I(2)); break;
	case ARM_NR_memfd_create: r = H(SYS_memfd_create, P(0), U(1)); break;

	/* signals (delivery is R2) */
	case ARM_NR_rt_sigaction: r = sys_rt_sigaction(I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigprocmask: r = sys_rt_sigprocmask(t, I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigreturn:
		sys_rt_sigreturn(t, s);
		if (opt.strace)
			rw_log("[%d] rt_sigreturn() to pc %08x", t->tid, s->r[15]);
		return;	/* every register comes from the frame */
	case ARM_NR_rt_sigpending: r = sys_rt_sigpending(t, a[0], a[1]); break;
	case ARM_NR_rt_sigsuspend:
		if (a[1] != 8)
			r = -EINVAL;
		else if (!sig_temp_mask(t, a[0]))
			r = -EFAULT;
		else
			while ((r = blocking_ppoll(t, NULL, 0, NULL)) != -EINTR)
				;
		break;
	case ARM_NR_kill: r = sys_kill(t, I(0), 0, I(1), false); break;
	case ARM_NR_tkill: r = sys_kill(t, -1, I(0), I(1), true); break;
	case ARM_NR_tgkill: r = sys_kill(t, I(0), I(1), I(2), true); break;
	case ARM_NR_timer_create: r = sys_timer_create(t, I(0), a[1], a[2]); break;
	case ARM_NR_timer_settime: r = sys_timer_settime(I(0), I(1), a[2], a[3], false); break;
	case ARM_NR_timer_settime64: r = sys_timer_settime(I(0), I(1), a[2], a[3], true); break;
	case ARM_NR_timer_gettime: r = sys_timer_gettime(I(0), a[1], false); break;
	case ARM_NR_timer_gettime64: r = sys_timer_gettime(I(0), a[1], true); break;
	case ARM_NR_timer_getoverrun: r = sys_timer_getoverrun(I(0)); break;
	case ARM_NR_timer_delete: r = sys_timer_delete(I(0)); break;
	case ARM_NR_sigaltstack: r = sys_sigaltstack(t, a[0], a[1], s->r[13]); break;

	/* files */
	case ARM_NR_read: r = buf_done(&gb, H(SYS_read, I(0), buf_get(&gb, a[1], a[2], true), U(2))); break;
	case ARM_NR_write: r = epipe(t, buf_done(&gb, H(SYS_write, I(0), buf_get(&gb, a[1], a[2], false), U(2))), false); break;
	case ARM_NR_pread64:
		r = buf_done(&gb, H(SYS_pread64, I(0), buf_get(&gb, a[1], a[2], true), U(2), PAIR(4, 5)));
		break;
	case ARM_NR_pwrite64:
		r = epipe(t, buf_done(&gb, H(SYS_pwrite64, I(0), buf_get(&gb, a[1], a[2], false), U(2), PAIR(4, 5))), false);
		break;
	case ARM_NR_readv:
	case ARM_NR_writev: {
		struct iovec *v = iov_in(a[1], a[2], &r, nr == ARM_NR_readv);
		if (v) {
			r = iov_done(v, a[2], H(nr == ARM_NR_readv ? SYS_readv : SYS_writev, I(0), v, U(2)));
			if (nr == ARM_NR_writev)
				r = epipe(t, r, false);
		}
		break;
	}
	case ARM_NR_open:
	case ARM_NR_openat: {
		bool at = nr == ARM_NR_openat;
		gaddr path = a[at ? 1 : 0];
		uint32_t fl = a[at ? 2 : 1];
		if (mem_ok(path, 1, false) && *(const char *)G(path) == '/' && (r = procfs_open(G(path), fl)) >= 0)
			break;
		r = H(SYS_openat, at ? I(0) : AT_FDCWD, G(path), oflags_in(fl), U(at ? 3 : 2));
		break;
	}
	case ARM_NR_creat: r = H(SYS_openat, AT_FDCWD, P(0), O_CREAT | O_WRONLY | O_TRUNC, U(1)); break;
	case ARM_NR_close:
		r = H(SYS_close, I(0));
		if (r == 0)
			async_closed(I(0));
		break;
	case ARM_NR_close_range: r = H(SYS_close_range, U(0), U(1), U(2)); break;
	case ARM_NR_dup: r = H(SYS_dup, I(0)); break;
	case ARM_NR_dup2:
		if (a[0] == a[1])
			r = H(SYS_fcntl, I(0), F_GETFD, 0) < 0 ? -EBADF : I(1);
		else
			r = H(SYS_dup3, I(0), I(1), 0);
		if (r >= 0 && a[0] != a[1])
			async_closed(I(1));
		break;
	case ARM_NR_dup3: r = H(SYS_dup3, I(0), I(1), oflags_in(a[2])); break;
	case ARM_NR_pipe: r = H(SYS_pipe2, P(0), 0); break;
	case ARM_NR_pipe2: r = H(SYS_pipe2, P(0), oflags_in(a[1])); break;
	case ARM_NR_lseek: r = H(SYS_lseek, I(0), I(1), I(2)); break;
	case ARM_NR__llseek: {
		int64_t off = (int64_t)((uint64_t)a[1] << 32 | a[2]);
		r = H(SYS_lseek, I(0), off, I(4));
		if (r >= 0) {
			if (!mem_ok(a[3], 8, true)) {
				r = -EFAULT;
				break;
			}
			memcpy(G(a[3]), &r, 8);
			r = 0;
		}
		break;
	}
	case ARM_NR_ioctl: r = do_ioctl(I(0), a[1], a[2], pc); break;
	case ARM_NR_fcntl:
	case ARM_NR_fcntl64: r = do_fcntl(I(0), a[1], a[2]); break;
	case ARM_NR_flock: r = H(SYS_flock, I(0), I(1)); break;
	case ARM_NR_fsync: r = H(SYS_fsync, I(0)); break;
	case ARM_NR_fdatasync: r = H(SYS_fdatasync, I(0)); break;
	case ARM_NR_truncate: r = H(SYS_truncate, P(0), I(1)); break;
	case ARM_NR_ftruncate: if ((r = H(SYS_ftruncate, I(0), I(1))) == 0) mem_file_resized(I(0)); break;
	case ARM_NR_truncate64: r = H(SYS_truncate, P(0), PAIR(2, 3)); break;
	case ARM_NR_ftruncate64: if ((r = H(SYS_ftruncate, I(0), PAIR(2, 3))) == 0) mem_file_resized(I(0)); break;
	case ARM_NR_fallocate:
		if ((r = H(SYS_fallocate, I(0), I(1), PAIR(2, 3), PAIR(4, 5))) == 0)
			mem_file_resized(I(0));
		break;
	case ARM_NR_getdents64: r = buf_done(&gb, H(SYS_getdents64, I(0), buf_get(&gb, a[1], a[2], true), U(2))); break;
	case ARM_NR_stat64: r = stat_out(H(SYS_newfstatat, AT_FDCWD, P(0), &st, 0), &st, a[1]); break;
	case ARM_NR_lstat64:
		r = stat_out(H(SYS_newfstatat, AT_FDCWD, P(0), &st, AT_SYMLINK_NOFOLLOW), &st, a[1]);
		break;
	case ARM_NR_fstat64: r = stat_out(H(SYS_fstat, I(0), &st), &st, a[1]); break;
	case ARM_NR_fstatat64: r = stat_out(H(SYS_newfstatat, I(0), P(1), &st, I(3)), &st, a[2]); break;
	case ARM_NR_statx: r = H(SYS_statx, I(0), P(1), I(2), U(3), P(4)); break;
	case ARM_NR_statfs64: r = statfs_out(H(SYS_statfs, P(0), &sf), &sf, a[2], a[1]); break;
	case ARM_NR_fstatfs64: r = statfs_out(H(SYS_fstatfs, I(0), &sf), &sf, a[2], a[1]); break;
	case ARM_NR_access: r = H(SYS_faccessat, AT_FDCWD, P(0), I(1), 0); break;
	case ARM_NR_faccessat: r = H(SYS_faccessat, I(0), P(1), I(2), 0); break;
	case ARM_NR_faccessat2: r = H(SYS_faccessat2, I(0), P(1), I(2), I(3)); break;
	case ARM_NR_chdir: r = H(SYS_chdir, P(0)); break;
	case ARM_NR_fchdir: r = H(SYS_fchdir, I(0)); break;
	case ARM_NR_getcwd: r = H(SYS_getcwd, P(0), U(1)); break;
	case ARM_NR_mkdir: r = H(SYS_mkdirat, AT_FDCWD, P(0), U(1)); break;
	case ARM_NR_mkdirat: r = H(SYS_mkdirat, I(0), P(1), U(2)); break;
	case ARM_NR_rmdir: r = H(SYS_unlinkat, AT_FDCWD, P(0), AT_REMOVEDIR); break;
	case ARM_NR_unlink: r = H(SYS_unlinkat, AT_FDCWD, P(0), 0); break;
	case ARM_NR_unlinkat: r = H(SYS_unlinkat, I(0), P(1), I(2)); break;
	case ARM_NR_rename: r = H(SYS_renameat2, AT_FDCWD, P(0), AT_FDCWD, P(1), 0); break;
	case ARM_NR_renameat: r = H(SYS_renameat2, I(0), P(1), I(2), P(3), 0); break;
	case ARM_NR_renameat2: r = H(SYS_renameat2, I(0), P(1), I(2), P(3), U(4)); break;
	case ARM_NR_link: r = H(SYS_linkat, AT_FDCWD, P(0), AT_FDCWD, P(1), 0); break;
	case ARM_NR_linkat: r = H(SYS_linkat, I(0), P(1), I(2), P(3), I(4)); break;
	case ARM_NR_symlink: r = H(SYS_symlinkat, P(0), AT_FDCWD, P(1)); break;
	case ARM_NR_symlinkat: r = H(SYS_symlinkat, P(0), I(1), P(2)); break;
	case ARM_NR_readlink:
	case ARM_NR_readlinkat: {
		bool at = nr == ARM_NR_readlinkat;
		gaddr path = a[at ? 1 : 0], buf = a[at ? 2 : 1];
		uint32_t size = a[at ? 3 : 2];
		if (mem_ok(path, 1, false) && mem_ok(buf, size, true) &&
		    (r = procfs_readlink(G(path), G(buf), size)) >= 0)
			break;
		r = H(SYS_readlinkat, at ? I(0) : AT_FDCWD, P(at ? 1 : 0), GP(buf), size);
		break;
	}
	case ARM_NR_chmod: r = H(SYS_fchmodat, AT_FDCWD, P(0), U(1)); break;
	case ARM_NR_fchmod: r = H(SYS_fchmod, I(0), U(1)); break;
	case ARM_NR_fchmodat: r = H(SYS_fchmodat, I(0), P(1), U(2)); break;
	case ARM_NR_chown32: r = H(SYS_fchownat, AT_FDCWD, P(0), U(1), U(2), 0); break;
	case ARM_NR_lchown32: r = H(SYS_fchownat, AT_FDCWD, P(0), U(1), U(2), AT_SYMLINK_NOFOLLOW); break;
	case ARM_NR_fchown32: r = H(SYS_fchown, I(0), U(1), U(2)); break;
	case ARM_NR_fchownat: r = H(SYS_fchownat, I(0), P(1), U(2), U(3), I(4)); break;
	case ARM_NR_mknodat: r = H(SYS_mknodat, I(0), P(1), U(2), U(3)); break;
	case ARM_NR_utimensat_time64: r = H(SYS_utimensat, I(0), P(1), P(2), I(3)); break;
	case ARM_NR_utimensat: {
		struct timespec tv[2];
		if (a[2] && (!ts_in(a[2], &tv[0]) || !ts_in(a[2] + 8, &tv[1]))) {
			r = -EFAULT;
			break;
		}
		r = H(SYS_utimensat, I(0), P(1), a[2] ? tv : NULL, I(3));
		break;
	}
	case ARM_NR_sync: r = H0(SYS_sync); break;

	/* extended attributes */
	case ARM_NR_setxattr: r = H(SYS_setxattr, P(0), P(1), P(2), U(3), I(4)); break;
	case ARM_NR_lsetxattr: r = H(SYS_lsetxattr, P(0), P(1), P(2), U(3), I(4)); break;
	case ARM_NR_fsetxattr: r = H(SYS_fsetxattr, I(0), P(1), P(2), U(3), I(4)); break;
	case ARM_NR_getxattr: r = H(SYS_getxattr, P(0), P(1), P(2), U(3)); break;
	case ARM_NR_lgetxattr: r = H(SYS_lgetxattr, P(0), P(1), P(2), U(3)); break;
	case ARM_NR_fgetxattr: r = H(SYS_fgetxattr, I(0), P(1), P(2), U(3)); break;
	case ARM_NR_listxattr: r = H(SYS_listxattr, P(0), P(1), U(2)); break;
	case ARM_NR_llistxattr: r = H(SYS_llistxattr, P(0), P(1), U(2)); break;
	case ARM_NR_flistxattr: r = H(SYS_flistxattr, I(0), P(1), U(2)); break;
	case ARM_NR_removexattr: r = H(SYS_removexattr, P(0), P(1)); break;
	case ARM_NR_lremovexattr: r = H(SYS_lremovexattr, P(0), P(1)); break;
	case ARM_NR_fremovexattr: r = H(SYS_fremovexattr, I(0), P(1)); break;

	/* sockets */
	case ARM_NR_socket: r = H(SYS_socket, I(0), I(1), I(2)); break;
	case ARM_NR_socketpair: r = H(SYS_socketpair, I(0), I(1), I(2), P(3)); break;
	case ARM_NR_bind: r = H(SYS_bind, I(0), P(1), U(2)); break;
	case ARM_NR_connect: r = H(SYS_connect, I(0), P(1), U(2)); break;
	case ARM_NR_listen: r = H(SYS_listen, I(0), I(1)); break;
	case ARM_NR_accept: r = H(SYS_accept4, I(0), P(1), P(2), 0); break;
	case ARM_NR_accept4: r = H(SYS_accept4, I(0), P(1), P(2), I(3)); break;
	case ARM_NR_getsockname: r = H(SYS_getsockname, I(0), P(1), P(2)); break;
	case ARM_NR_getpeername: r = H(SYS_getpeername, I(0), P(1), P(2)); break;
	case ARM_NR_send:
		r = epipe(t, buf_done(&gb, H(SYS_sendto, I(0), buf_get(&gb, a[1], a[2], false), U(2), U(3), NULL, 0)),
			  a[3] & MSG_NOSIGNAL);
		break;
	case ARM_NR_sendto:
		r = epipe(t, buf_done(&gb, H(SYS_sendto, I(0), buf_get(&gb, a[1], a[2], false), U(2), U(3), P(4), U(5))),
			  a[3] & MSG_NOSIGNAL);
		break;
	case ARM_NR_recv: r = buf_done(&gb, H(SYS_recvfrom, I(0), buf_get(&gb, a[1], a[2], true), U(2), U(3), NULL, NULL)); break;
	case ARM_NR_recvfrom:
		r = buf_done(&gb, H(SYS_recvfrom, I(0), buf_get(&gb, a[1], a[2], true), U(2), U(3), P(4), P(5)));
		break;
	case ARM_NR_sendmsg: r = epipe(t, do_sendmsg(I(0), a[1], a[2]), a[2] & MSG_NOSIGNAL); break;
	case ARM_NR_recvmsg: r = do_recvmsg(I(0), a[1], a[2]); break;
	case ARM_NR_shutdown: r = H(SYS_shutdown, I(0), I(1)); break;
	case ARM_NR_setsockopt: r = H(SYS_setsockopt, I(0), I(1), I(2), P(3), U(4)); break;
	case ARM_NR_getsockopt: r = H(SYS_getsockopt, I(0), I(1), I(2), P(3), P(4)); break;

	/* events */
	case ARM_NR_epoll_create: r = a[0] ? H(SYS_epoll_create1, 0) : -EINVAL; break;
	case ARM_NR_epoll_create1: r = H(SYS_epoll_create1, oflags_in(a[0])); break;
	case ARM_NR_epoll_ctl: r = H(SYS_epoll_ctl, I(0), I(1), I(2), P(3)); break;
	case ARM_NR_epoll_wait:
		r = mem_ok(a[1], a[2] * 16u, true) ? blocking_epoll_pwait(t, I(0), (void *)P(1), I(2), I(3)) : -EFAULT;
		break;
	case ARM_NR_epoll_pwait:
		if (!mem_ok(a[1], a[2] * 16u, true)) {
			r = -EFAULT;
			break;
		}
		if (a[4]) {
			if (a[5] != 8) {
				r = -EINVAL;
				break;
			}
			if (!sig_temp_mask(t, a[4])) {
				r = -EFAULT;
				break;
			}
		}
		r = blocking_epoll_pwait(t, I(0), (void *)P(1), I(2), I(3));
		if (a[4] && r != -EINTR)
			sig_restore_temp_mask(t);
		break;
	case ARM_NR_eventfd: r = H(SYS_eventfd2, U(0), 0); break;
	case ARM_NR_eventfd2: r = H(SYS_eventfd2, U(0), oflags_in(a[1])); break;
	case ARM_NR_poll:
		if (I(2) >= 0) {
			ts.tv_sec = I(2) / 1000;
			ts.tv_nsec = (I(2) % 1000) * 1000000L;
		}
		r = blocking_ppoll(t, (void *)P(0), a[1], I(2) >= 0 ? &ts : NULL);
		break;
	case ARM_NR_ppoll:
	case ARM_NR_ppoll_time64: {
		struct timespec *tp = NULL;
		if (a[2]) {
			if (nr == ARM_NR_ppoll ? !ts_in(a[2], &ts) : !mem_ok(a[2], 16, false)) {
				r = -EFAULT;
				break;
			}
			if (nr == ARM_NR_ppoll_time64) {
				int64_t w[2];
				memcpy(w, G(a[2]), 16);
				ts.tv_sec = w[0];
				ts.tv_nsec = w[1];
			}
			tp = &ts;
		}
		if (a[3] && (a[4] != 8 || !sig_temp_mask(t, a[3]))) {
			r = a[4] != 8 ? -EINVAL : -EFAULT;
			break;
		}
		r = blocking_ppoll(t, (void *)P(0), a[1], tp);
		if (a[3] && r != -EINTR)
			sig_restore_temp_mask(t);
		break;
	}
	case ARM_NR_inotify_init1: r = H(SYS_inotify_init1, oflags_in(a[0])); break;
	case ARM_NR_inotify_add_watch: r = H(SYS_inotify_add_watch, I(0), P(1), U(2)); break;
	case ARM_NR_inotify_rm_watch: r = H(SYS_inotify_rm_watch, I(0), I(1)); break;

	/* time */
	case ARM_NR_clock_gettime:
		r = H(SYS_clock_gettime, I(0), &ts);
		if (r == 0 && !ts_out(a[1], &ts))
			r = -EFAULT;
		break;
	case ARM_NR_clock_getres:
		r = H(SYS_clock_getres, I(0), &ts);
		if (r == 0 && a[1] && !ts_out(a[1], &ts))
			r = -EFAULT;
		break;
	case ARM_NR_clock_gettime64: r = H(SYS_clock_gettime, I(0), P(1)); break;
	case ARM_NR_clock_getres_time64: r = H(SYS_clock_getres, I(0), P(1)); break;
	case ARM_NR_gettimeofday: {
		r = H(SYS_clock_gettime, CLOCK_REALTIME, &ts);
		if (a[0]) {
			if (!mem_ok(a[0], 8, true)) {
				r = -EFAULT;
				break;
			}
			struct timeval32 tv = { (int32_t)ts.tv_sec, (int32_t)(ts.tv_nsec / 1000) };
			memcpy(G(a[0]), &tv, 8);
		}
		if (a[1] && mem_ok(a[1], 8, true))
			memset(G(a[1]), 0, 8);
		break;
	}
	case ARM_NR_nanosleep:
		if (!ts_in(a[0], &ts)) {
			r = -EFAULT;
			break;
		}
		r = sleep_for(t, CLOCK_MONOTONIC, 0, &ts, &ts2);
		if (r == -EINTR && a[1])
			ts_out(a[1], &ts2);
		break;
	case ARM_NR_clock_nanosleep:
		if (!ts_in(a[2], &ts)) {
			r = -EFAULT;
			break;
		}
		r = sleep_for(t, I(0), I(1), &ts, &ts2);
		if (r == -EINTR && a[3])
			ts_out(a[3], &ts2);
		break;
	case ARM_NR_clock_nanosleep_time64: {
		if (!mem_ok(a[2], 16, false)) {
			r = -EFAULT;
			break;
		}
		int64_t w[2];
		memcpy(w, G(a[2]), 16);
		ts.tv_sec = w[0];
		ts.tv_nsec = w[1];
		r = sleep_for(t, I(0), I(1), &ts, &ts2);
		if (r == -EINTR && a[3] && mem_ok(a[3], 16, true)) {
			int64_t o[2] = { ts2.tv_sec, ts2.tv_nsec };
			memcpy(G(a[3]), o, 16);
		}
		break;
	}

	/* futexes: the word is a guest address; the host's futex works on it,
	   as the guest's threads are host threads of this process (where the
	   host sees it: a shared file's page may be outside the block) */
	case ARM_NR_futex_time64:
	case ARM_NR_futex: {
		uint32_t op = a[1] & 127;
		void *timeout = NULL;
		if (op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET || op == FUTEX_LOCK_PI || op == FUTEX_WAIT_REQUEUE_PI) {
			if (a[3] && nr == ARM_NR_futex) {
				if (!ts_in(a[3], &ts)) {
					r = -EFAULT;
					break;
				}
				timeout = &ts;
			} else
				timeout = GP(a[3]);
		} else
			timeout = (void *)(uintptr_t)a[3];	/* val2, a number */
		r = H(SYS_futex, mem_host_ptr(a[0]), I(1), U(2), timeout, a[4] ? mem_host_ptr(a[4]) : NULL, U(5));
		break;
	}

	default:
		r = not_built(nr, pc);
		break;
	}

	if (opt.strace)
		rw_log("[%d] %s(%x, %x, %x, %x, %x, %x) = %lld", t->tid, nr_name(nr), a[0], a[1], a[2], a[3], a[4],
		       a[5], (long long)r);
	s->r[0] = (uint32_t)r;
}
