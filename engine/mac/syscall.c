/*
 * syscall.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's Linux system calls on macOS: the 32-bit ARM EABI (man 2
 * syscall: SVC #0, the number in R7, arguments in R0-R6, the result in R0),
 * with the layouts and constants of Linux's UAPI headers for arch/arm, done
 * with Darwin's calls. Constants that differ (open flags, errno values,
 * AT_* flags, socket levels and options, message flags, clocks, rlimits)
 * are converted, as are structures whose layouts differ (stat, statfs,
 * sockaddr, utsname, dirent, epoll_event, pollfd events, flock).
 *
 * Calls Darwin has no counterpart for are built from what it has: getdents64
 * from readdir, epoll from kqueue, memfd from an unlinked temporary file,
 * futexes from condition variables.
 */
#include "host.h"
#include "sharefs.h"
#include "usbfs.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netinet/tcp_fsm.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/disk.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define ARM_UNISTD_NAMES
#include "arm_unistd.h"

/* ---- results ---- */

/* Linux's errno for a Darwin one (errno(3), asm-generic/errno*.h). Values
   up to ERANGE (34) are the same, but EDEADLK (11 here, 35 there: a
   cloud file that can't be fetched gives it). */
static int linux_errno(int e)
{
	if (e == EDEADLK)
		return 35;
	if (e <= 34)
		return e;
	switch (e) {
	case EAGAIN: return 11;
	case EINPROGRESS: return 115;
	case EALREADY: return 114;
	case ENOTSOCK: return 88;
	case EDESTADDRREQ: return 89;
	case EMSGSIZE: return 90;
	case EPROTOTYPE: return 91;
	case ENOPROTOOPT: return 92;
	case EPROTONOSUPPORT: return 93;
	case ESOCKTNOSUPPORT: return 94;
	case ENOTSUP: return 95;
	case EOPNOTSUPP: return 95;
	case EPFNOSUPPORT: return 96;
	case EAFNOSUPPORT: return 97;
	case EADDRINUSE: return 98;
	case EADDRNOTAVAIL: return 99;
	case ENETDOWN: return 100;
	case ENETUNREACH: return 101;
	case ENETRESET: return 102;
	case ECONNABORTED: return 103;
	case ECONNRESET: return 104;
	case ENOBUFS: return 105;
	case EISCONN: return 106;
	case ENOTCONN: return 107;
	case ESHUTDOWN: return 108;
	case ETOOMANYREFS: return 109;
	case ETIMEDOUT: return 110;
	case ECONNREFUSED: return 111;
	case ELOOP: return 40;
	case ENAMETOOLONG: return 36;
	case EHOSTDOWN: return 112;
	case EHOSTUNREACH: return 113;
	case ENOTEMPTY: return 39;
	case EUSERS: return 87;
	case EDQUOT: return 122;
	case ESTALE: return 116;
	case EREMOTE: return 66;
	case ENOLCK: return 37;
	case ENOSYS: return 38;
	case EOVERFLOW: return 75;
	case ECANCELED: return 125;
	case EIDRM: return 43;
	case ENOMSG: return 42;
	case EILSEQ: return 84;
	case ENOATTR: return 61;	/* ENODATA */
	case EBADMSG: return 74;
	case EMULTIHOP: return 72;
	case ENODATA: return 61;
	case ENOLINK: return 67;
	case ENOSR: return 63;
	case ENOSTR: return 60;
	case EPROTO: return 71;
	case ETIME: return 62;
	case ENOTRECOVERABLE: return 131;
	case EOWNERDEAD: return 130;
	default: return 5;	/* EIO */
	}
}

static inline int64_t R(long v) { return v == -1 ? -errno : v; }

/* arguments: a signed int, an unsigned word, a 64-bit pair */
#define I(n) ((int)(int32_t)a[n])
#define U(n) (a[n])
#define PAIR(lo, hi) ((int64_t)((uint64_t)a[hi] << 32 | a[lo]))

/* Linux's AT_FDCWD (-100) as Darwin's */
static int D(int fd) { return fd == -100 ? AT_FDCWD : fd; }
/* D(I(n)) for a call whose path is in pathbuf[slot]: a name looked up in
   a directory of the guest's /riscos (or "riscos" in /) is rewritten as the
   Mac's path for it (mac/media.c) */
#define DP(n, slot) path_at(D(I(n)), slot)

/* ---- guest buffers ---- */

/* A path argument: the guest's string (copied, since it may cross pages
   that aren't in the block). NULL if unreadable. */
#define PATHMAX 4096
static __thread char pathbuf[2][PATHMAX];
/* protected (mac/root.c): the guest's relative path, kept for path_at,
   and whether the path is in a read-only place (/opt/riscos, /etc, /) */
static __thread char relbuf[2][PATHMAX];
static __thread bool path_ro[2];
static __thread const char *traced_path;

/* O_PATH (open(2)): a descriptor that only names a file. macOS has none, so
   a directory is opened for real (it may be a dirfd for *at calls), and
   anything else gets a stand-in descriptor (on /dev/null) that remembers
   the file's path: opening it for real could fail (a mode-000 file) or do
   something (a device). */
#define NPATHFDS 4096
static char *pathfd[NPATHFDS];
static bool pathfd_nofollow[NPATHFDS];

static const char *pathfd_of(int fd)
{
	return fd >= 0 && fd < NPATHFDS ? pathfd[fd] : NULL;
}

/* ---- memfds, shifted to line up with host pages ----

   RISC OS on Linux gives each dynamic area a memfd and maps it from offset
   0 at the area's base, which is 4 KB aligned. With 16 KB host pages, an
   area whose base isn't 16 KB aligned can't map the file straight into the
   block (mem_darwin.c's "indirect" pages, slower for Tarmac). So the file's
   contents are kept `shift` bytes into the host file, the shift chosen at
   its first mapping to put that mapping in step with host pages; every
   offset and size the guest sees is the host's less the shift. A later
   mapping out of step stays indirect, as before. */
#define NMEMFDS 1024
struct memfd {
	bool decided;	/* mapped once: the shift is fixed */
	uint32_t shift;
};
static struct memfd memfds[NMEMFDS];
uint64_t map_calls;	/* mmap2, munmap, mremap, mprotect: for the slow-path log */
static uint16_t fd_memfd[NPATHFDS];	/* memfds[n - 1], or 0 */

static struct memfd *memfd_of(int fd)
{
	return fd >= 0 && fd < NPATHFDS && fd_memfd[fd] ? &memfds[fd_memfd[fd] - 1] : NULL;
}

/* the host's offset for the guest's off in fd */
static int64_t mshift(int fd, int64_t off)
{
	struct memfd *m = memfd_of(fd);
	return m ? off + m->shift : off;
}

/* a first mapping of memfd fd at addr, from guest offset off: choose the
   shift, moving what the file holds already */
static void memfd_first_map(int fd, uint32_t addr, uint64_t off)
{
	struct memfd *m = memfd_of(fd);
	if (!m || m->decided)
		return;
	m->decided = true;
	static int noshift = -1;	/* RUNWAY_NO_MEMFD_SHIFT=1: never shifted (for comparison) */
	if (noshift < 0)
		noshift = rw_getenv("RUNWAY_NO_MEMFD_SHIFT") != NULL;
	if (noshift)
		return;
	uint32_t want = (uint32_t)(addr - off) & 0x3FFFu;	/* within a 16 KB host page */
	if (!addr || !want)
		return;
	struct stat st;
	if (fstat(fd, &st))
		return;
	off_t size = st.st_size;
	off_t pos = lseek(fd, 0, SEEK_CUR);
	if (ftruncate(fd, size + want))
		return;
	/* the data, from the end, by its extents (the file is mostly holes) */
	static uint8_t buf[1 << 16];
	off_t end = size;
	while (end > 0) {
		off_t n = end < (off_t)sizeof buf ? end : (off_t)sizeof buf;
		off_t at = end - n;
		ssize_t r = pread(fd, buf, (size_t)n, at);
		if (r != n)
			break;
		bool zero = true;
		for (off_t i = 0; i < n && zero; i++)
			zero = !buf[i];
		if (!zero && pwrite(fd, buf, (size_t)n, at + want) != n)
			break;
		if (zero) {	/* (where it moves to must read as zero too) */
			memset(buf, 0, (size_t)n);
			if (pwrite(fd, buf, (size_t)n, at + want) != n)
				break;
		}
		end = at;
	}
	memset(buf, 0, want);
	if (pwrite(fd, buf, want, 0) != (ssize_t)want)
		return;
	m->shift = want;
	if (pos >= 0)
		lseek(fd, pos + want, SEEK_SET);
	static int logged;
	if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 100)
		rw_log("memfd %d: kept %u bytes in, so its mapping at %08x lines up with host pages", fd, want, addr);
}

static void pathfd_dup(int from, int64_t to)
{
	procfs_maps_dup(from, to);
	if (to >= 0 && to < NPATHFDS && from >= 0 && from < NPATHFDS)
		fd_memfd[to] = fd_memfd[from];
	if (to >= 0 && to < NPATHFDS && pathfd_of(from)) {
		free(pathfd[to]);
		pathfd[to] = strdup(pathfd[from]);
		pathfd_nofollow[to] = pathfd_nofollow[from];
	}
}

/* fstat on a descriptor, stand-ins included */
static int fd_stat(int fd, struct stat *st)
{
	const char *p = pathfd_of(fd);
	if (p)
		return pathfd_nofollow[fd] ? lstat(p, st) : stat(p, st);
	int r = fstat(fd, st);
	struct memfd *m = memfd_of(fd);
	if (!r && m && st->st_size >= m->shift)
		st->st_size -= m->shift;
	return r;
}

/* a descriptor's path, stand-ins included */
static int fd_getpath(int fd, char *buf)
{
	const char *p = pathfd_of(fd);
	if (p) {
		snprintf(buf, PATH_MAX, "%s", p);
		return 0;
	}
	return fcntl(fd, F_GETPATH, buf);
}

/* /proc/self/fd/N (and /proc/<pid>/fd/N, /dev/fd/N), and paths through it:
   the file that descriptor N is open on, which macOS doesn't offer as a
   path. Rewrites buf in place; false if N isn't open. */
static bool fd_path(char *buf)
{
	const char *p = NULL;
	char pfx[48];
	snprintf(pfx, sizeof pfx, "/proc/%d/fd/", getpid());
	if (!strncmp(buf, "/proc/self/fd/", 14))
		p = buf + 14;
	else if (!strncmp(buf, "/proc/thread-self/fd/", 21))
		p = buf + 21;
	else if (!strncmp(buf, pfx, strlen(pfx)))
		p = buf + strlen(pfx);
	else
		return true;
	char *end;
	long fd = strtol(p, &end, 10);
	if (end == p || (*end && *end != '/'))
		return true;
	char base[PATH_MAX], out[PATHMAX];
	if (fd_getpath((int)fd, base) < 0)
		return false;
	if (snprintf(out, sizeof out, "%s%s", base, end) >= (int)sizeof out)
		return false;
	strcpy(buf, out);
	return true;
}

/* ---- file names: RISC OS's characters and the Mac's UTF-8 ----
   RISC OS names are bytes in RISC OS's character set (Latin-1, with Acorn's
   characters at &80-&9F); Linux takes any bytes in a name, but macOS wants
   UTF-8 and refuses others with EILSEQ (IXFS: "Name not recognised"), so a
   file such as Wimp.Test.[<arrows>£<arrows>] in RISC OS 3.71's sources
   couldn't be copied. Going to the Mac, a name that isn't UTF-8 of
   characters outside RISC OS's set has its top-bit bytes made UTF-8 by
   RISC OS's table (the ROM's, for &80-&9F; Unicode arrows for &88-&8B, and
   private-use characters for &83, &84 and &87, which it doesn't map); coming
   back, a name whose characters are all in RISC OS's set (after NFC, as
   macOS may keep é as e + accent) gets its RISC OS bytes, so it's shown and
   given back as it was. Others (emoji, Chinese) pass as their UTF-8 bytes,
   as before. */
static const uint16_t ro_hi[32] = {
	0x20AC, 0x0174, 0x0175, 0xF083, 0xF084, 0x0176, 0x0177, 0xF087,	/* &80-&87 */
	0x21E6, 0x21E8, 0x21E9, 0x21E7, 0x2026, 0x2122, 0x2030, 0x2022,	/* &88-&8F */
	0x2018, 0x2019, 0x2039, 0x203A, 0x201C, 0x201D, 0x201E, 0x2013,	/* &90-&97 */
	0x2014, 0x2212, 0x0152, 0x0153, 0x2020, 0x2021, 0xFB01, 0xFB02,	/* &98-&9F */
};

static int ro_byte(uint32_t u)	/* a character's RISC OS byte, or -1 */
{
	if (u < 0x80 || (u >= 0xA0 && u <= 0xFF))
		return (int)u;
	for (int i = 0; i < 32; i++)
		if (ro_hi[i] == u)
			return 0x80 + i;
	return -1;
}

/* the next UTF-8 character of s, or -1 if s isn't UTF-8 there */
static long utf8_next(const unsigned char **s)
{
	const unsigned char *p = *s;
	uint32_t u;
	int n;
	if (p[0] < 0x80)
		u = p[0], n = 0;
	else if ((p[0] & 0xE0) == 0xC0 && p[0] >= 0xC2)
		u = p[0] & 0x1F, n = 1;
	else if ((p[0] & 0xF0) == 0xE0)
		u = p[0] & 0x0F, n = 2;
	else if ((p[0] & 0xF8) == 0xF0 && p[0] <= 0xF4)
		u = p[0] & 0x07, n = 3;
	else
		return -1;
	for (int i = 1; i <= n; i++) {
		if ((p[i] & 0xC0) != 0x80)
			return -1;
		u = u << 6 | (p[i] & 0x3F);
	}
	*s = p + n + 1;
	return (long)u;
}

static size_t utf8_put(char *o, uint32_t u)
{
	if (u < 0x80) { o[0] = (char)u; return 1; }
	if (u < 0x800) { o[0] = (char)(0xC0 | u >> 6); o[1] = (char)(0x80 | (u & 0x3F)); return 2; }
	o[0] = (char)(0xE0 | u >> 12); o[1] = (char)(0x80 | ((u >> 6) & 0x3F)); o[2] = (char)(0x80 | (u & 0x3F));
	return 3;
}

/* a guest path for the Mac, in place (n bytes of room) */
static void name_in(char *p, size_t n)
{
	bool top = false, utf8 = true, outside = false;
	for (const unsigned char *s = (const unsigned char *)p; *s;) {
		top |= *s >= 0x80;
		long u = utf8_next(&s);
		if (u < 0) {
			utf8 = false;
			break;
		}
		outside |= ro_byte((uint32_t)u) < 0;
	}
	if (!top || (utf8 && outside))
		return;
	char out[PATHMAX * 3];
	size_t o = 0;
	for (const unsigned char *s = (const unsigned char *)p; *s && o + 4 < sizeof out; s++)
		o += *s < 0x80 ? (out[o] = (char)*s, 1) : utf8_put(out + o, *s < 0xA0 ? ro_hi[*s - 0x80] : *s);
	out[o] = 0;
	if (o < n)
		memcpy(p, out, o + 1);
}

/* a Mac name or path for the guest: its RISC OS bytes, if every character
   (in NFC) has one; else as it is. out has n bytes; gives the length. */
static size_t name_out(const char *in, char *out, size_t n)
{
	size_t l = strlen(in);
	bool top = false;
	for (size_t i = 0; i < l; i++)
		top |= (unsigned char)in[i] >= 0x80;
	char nfc[PATHMAX * 2];
	const char *src = in;
	if (top) {
		CFMutableStringRef m = CFStringCreateMutable(NULL, 0);
		CFStringAppendCString(m, in, kCFStringEncodingUTF8);
		CFStringNormalize(m, kCFStringNormalizationFormC);
		if (CFStringGetCString(m, nfc, sizeof nfc, kCFStringEncodingUTF8))
			src = nfc;
		CFRelease(m);
		char ro[PATHMAX];
		size_t o = 0;
		bool ok = true;
		for (const unsigned char *s = (const unsigned char *)src; *s && ok;) {
			long u = utf8_next(&s);
			int b = u < 0 ? -1 : ro_byte((uint32_t)u);
			if (b < 0 || o + 1 >= sizeof ro)
				ok = false;
			else
				ro[o++] = (char)b;
		}
		if (ok) {
			ro[o] = 0;
			src = ro;
			l = o;
			if (l >= n)
				l = n - 1;
			memcpy(out, src, l);
			out[l] = 0;
			return l;
		}
		src = in;
	}
	if (l >= n)
		l = n - 1;
	memcpy(out, src, l);
	out[l] = 0;
	return l;
}

/* a string that isn't a path (an extended attribute's name) */
static const char *str_in(gaddr g, int slot)
{
	return g && mem_copy_str(pathbuf[slot], g, PATHMAX) ? pathbuf[slot] : NULL;
}

size_t name_to_riscos(const char *in, char *out, size_t n)
{
	return name_out(in, out, n);
}

/* a guest path in RISC OS's characters as the Mac's (RoMac's drag out) */
bool guest_mac_path(const char *g, char *out, size_t n)
{
	char p[PATHMAX * 2];
	bool ro;
	snprintf(p, sizeof p, "%s", g);
	name_in(p, sizeof p);
	return root_map(p, out, n, &ro);
}

/* The host's working directory, kept from one getcwd to the next: macOS's
   getcwd opens "." and asks for its path, which cost IXFS more than the
   lookup itself (each relative path the guest gives goes through it). Only
   the guest's chdir and fchdir move it once RISC OS runs (and the start, in
   mac/root.c, before that). */
static char cwd_c[PATH_MAX];
static bool cwd_ok;
static pthread_mutex_t cwd_lock = PTHREAD_MUTEX_INITIALIZER;
static char *host_cwd(char *buf, size_t n)
{
	pthread_mutex_lock(&cwd_lock);
	if (!cwd_ok && getcwd(cwd_c, sizeof cwd_c))
		cwd_ok = true;
	char *r = cwd_ok && strlen(cwd_c) < n ? strcpy(buf, cwd_c) : NULL;
	pthread_mutex_unlock(&cwd_lock);
	return r;
}
static void host_cwd_moved(void)
{
	pthread_mutex_lock(&cwd_lock);
	cwd_ok = false;
	pthread_mutex_unlock(&cwd_lock);
}

/* protected: a guest path (absolute, or relative to the guest directory
   whose Mac path is dir) as the Mac's, into p; a path outside the tree
   becomes one that doesn't exist */
static void guest_to_mac(char *p, const char *rel, const char *dir, int slot)
{
	char g[PATHMAX * 2], gd[PATHMAX];
	if (rel[0] == '/')
		snprintf(g, sizeof g, "%s", rel);
	else if (dir && root_guest(dir, gd, sizeof gd))
		snprintf(g, sizeof g, "%s/%s", gd, rel);
	else
		g[0] = 0;
	if (!g[0] || !root_map(g, p, PATHMAX, &path_ro[slot]))
		strcpy(p, "/nonexistent/romac/outside");
}

static const char *path_in(gaddr g, int slot)
{
	if (!g || !mem_copy_str(pathbuf[slot], g, PATHMAX))
		return NULL;
	name_in(pathbuf[slot], PATHMAX);
	path_ro[slot] = false;
	relbuf[slot][0] = 0;
	if (root_on()) {
		char *p = pathbuf[slot];
		if (p[0] == '/' && p[1] == 'p' && strncmp(p, "/proc/", 6) == 0) {
			char probe[PATHMAX];
			strcpy(probe, p);
			if (!fd_path(probe))
				strcpy(p, "/nonexistent/romac/bad-fd");
			else if (strcmp(probe, p)) {
				/* a descriptor's file: a Mac path already, kept if in the tree */
				char gg[PATHMAX];
				strcpy(p, root_guest(probe, gg, sizeof gg) ? probe : "/nonexistent/romac/outside");
			}
		} else if (p[0]) {
			char rel[PATHMAX], cwd[PATH_MAX];
			strcpy(rel, p);
			if (rel[0] != '/')
				strcpy(relbuf[slot], rel);
			guest_to_mac(p, rel, rel[0] == '/' ? NULL : host_cwd(cwd, sizeof cwd), slot);
		}
		if (slot == 0)
			traced_path = pathbuf[0];
		return pathbuf[slot];
	}
	if (pathbuf[slot][0] == '/' && pathbuf[slot][1] == 'p' && !fd_path(pathbuf[slot]))
		strcpy(pathbuf[slot], "/nonexistent/romac/bad-fd");
	if (pathbuf[slot][0] == '/' && pathbuf[slot][1] == 'r')
		media_path(pathbuf[slot], PATHMAX);	/* /riscos: the Mac's discs */
	if (slot == 0)
		traced_path = pathbuf[0];
	return pathbuf[slot];
}

/* the directory descriptor for a call whose path is in pathbuf[slot]: a
   relative path is worked out from that directory's place in the guest's
   tree (protected), or a name in Runway's /riscos made the Mac's path
   (mac/media.c) */
static int path_at(int dirfd, int slot)
{
	if (!root_on())
		return media_at(dirfd, pathbuf[slot], PATHMAX);
	if (relbuf[slot][0] && dirfd != AT_FDCWD) {
		char dir[PATH_MAX];
		guest_to_mac(pathbuf[slot], relbuf[slot], fd_getpath(dirfd, dir) < 0 ? NULL : dir, slot);
	}
	return dirfd;
}

/* protected: a file just opened that a Mac symlink took outside the tree is
   closed again (ENOENT) */
static int64_t opened_inside(int64_t fd)
{
	char m[PATH_MAX], g[PATH_MAX];
	if (fd < 0 || !root_on() || fcntl((int)fd, F_GETPATH, m) < 0 || root_guest(m, g, sizeof g))
		return fd;
	close((int)fd);
	return -ENOENT;
}

/* a Mac path given to the guest (getcwd, readlink): its place in the tree */
static void path_out(char *p, size_t n)
{
	char g[PATH_MAX];
	if (root_on() && p[0] == '/' && root_guest(p, g, sizeof g) && strlen(g) < n)
		strcpy(p, g);
}

/* A buffer the host reads (out = false) or fills (out = true): the guest's
   memory itself where it can be, otherwise a copy, put back by buf_done. */
struct gbuf {
	void *p;
	gaddr g;
	uint32_t len;
	bool copy, out;
};
static bool buf_get(struct gbuf *b, gaddr g, uint32_t len, bool out)
{
	*b = (struct gbuf){ NULL, g, len, false, out };
	if (!mem_ok(g, len, out))
		return false;
	if (mem_direct(g, len)) {
		b->p = len ? G(g) : NULL;
		return true;
	}
	b->copy = true;
	b->p = malloc(len ? len : 1);
	if (!out)
		mem_copy_in(b->p, g, len);
	return true;
}
static void buf_done(struct gbuf *b, int64_t n)
{
	if (b->copy) {
		if (b->out && n > 0)
			mem_copy_out(b->g, b->p, (uint32_t)(n < b->len ? n : b->len));
		free(b->p);
	}
}

/* small fixed structures */
static bool get(void *h, gaddr g, uint32_t len)
{
	if (!mem_ok(g, len, false))
		return false;
	mem_copy_in(h, g, len);
	return true;
}
static bool put(gaddr g, const void *h, uint32_t len)
{
	if (!mem_ok(g, len, true))
		return false;
	mem_copy_out(g, h, len);
	return true;
}

/* ---- flags ---- */

#define L_O_ACCMODE 3
#define L_O_CREAT 0100
#define L_O_EXCL 0200
#define L_O_NOCTTY 0400
#define L_O_TRUNC 01000
#define L_O_APPEND 02000
#define L_O_NONBLOCK 04000
#define L_O_DSYNC 010000
#define L_O_ASYNC 020000
#define L_O_DIRECTORY 040000	/* ARM's */
#define L_O_NOFOLLOW 0100000	/* ARM's */
#define L_O_DIRECT 0200000
#define L_O_LARGEFILE 0400000
#define L_O_NOATIME 01000000
#define L_O_CLOEXEC 02000000
#define L_O_SYNC 04000000
#define L_O_PATH 010000000

static int oflags_in(uint32_t f)
{
	int h = (int)(f & L_O_ACCMODE);
	if (f & L_O_CREAT) h |= O_CREAT;
	if (f & L_O_EXCL) h |= O_EXCL;
	if (f & L_O_NOCTTY) h |= O_NOCTTY;
	if (f & L_O_TRUNC) h |= O_TRUNC;
	if (f & L_O_APPEND) h |= O_APPEND;
	if (f & L_O_NONBLOCK) h |= O_NONBLOCK;
	if (f & L_O_DSYNC) h |= O_DSYNC;
	if (f & L_O_DIRECTORY) h |= O_DIRECTORY;
	if (f & L_O_NOFOLLOW) h |= O_NOFOLLOW;
	if (f & L_O_CLOEXEC) h |= O_CLOEXEC;
	if (f & L_O_SYNC) h |= O_SYNC;
	return h;
}

static uint32_t oflags_out(int h)
{
	uint32_t f = (uint32_t)(h & O_ACCMODE);
	if (h & O_APPEND) f |= L_O_APPEND;
	if (h & O_NONBLOCK) f |= L_O_NONBLOCK;
	if (h & O_DSYNC) f |= L_O_DSYNC;
	if (h & O_SYNC) f |= L_O_SYNC;
	return f | L_O_LARGEFILE;
}

#define L_AT_SYMLINK_NOFOLLOW 0x100
#define L_AT_REMOVEDIR 0x200
#define L_AT_EACCESS 0x200
#define L_AT_SYMLINK_FOLLOW 0x400
#define L_AT_EMPTY_PATH 0x1000

static int atflags(uint32_t f, bool access)
{
	int h = 0;
	if (f & L_AT_SYMLINK_NOFOLLOW) h |= AT_SYMLINK_NOFOLLOW;
	if (access) {
		if (f & L_AT_EACCESS) h |= AT_EACCESS;
	} else if (f & L_AT_REMOVEDIR)
		h |= AT_REMOVEDIR;
	if (f & L_AT_SYMLINK_FOLLOW) h |= AT_SYMLINK_FOLLOW;
	return h;
}

static void set_cloexec(int fd, bool on)
{
	if (on)
		fcntl(fd, F_SETFD, FD_CLOEXEC);
}
static void set_nonblock(int fd, bool on)
{
	if (on)
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static clockid_t clock_in(int32_t c)
{
	switch (c) {
	case 0: case 5: return CLOCK_REALTIME;	/* REALTIME, REALTIME_COARSE */
	case 2: return CLOCK_PROCESS_CPUTIME_ID;
	case 3: return CLOCK_THREAD_CPUTIME_ID;
	case 4: return CLOCK_MONOTONIC_RAW;
	default: return CLOCK_MONOTONIC;		/* MONOTONIC, COARSE, BOOTTIME */
	}
}

/* ---- 32-bit structures ---- */

struct timespec32 { int32_t sec, nsec; };
struct tv32 { int32_t sec, usec; };
struct iovec32 { uint32_t base, len; };

static bool ts_in(gaddr g, struct timespec *t)
{
	struct timespec32 s;
	if (!get(&s, g, 8))
		return false;
	t->tv_sec = s.sec;
	t->tv_nsec = s.nsec;
	return true;
}
static bool ts_out(gaddr g, const struct timespec *t)
{
	struct timespec32 s = { (int32_t)t->tv_sec, (int32_t)t->tv_nsec };
	return put(g, &s, 8);
}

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

/* A Mac file outside RoMac's own folders (path m, or descriptor fd when m
   is NULL) isn't a program RISC OS can run: its execute bits, which
   IXFS would show as UnixEx (cloud drives and FAT discs set them on every
   file), are left out */
static void mac_noexec(int64_t r, struct stat *st, const char *m, int fd)
{
	if (r < 0 || !root_on() || !S_ISREG(st->st_mode) || !(st->st_mode & 0111))
		return;
	char b[MAXPATHLEN];
	if (!m) {
		if (fd < 0 || fcntl(fd, F_GETPATH, b) < 0)
			return;
		m = b;
	}
	if (root_noexec(m))
		st->st_mode &= ~0111;
}

static int64_t stat_out(int64_t r, const struct stat *st, gaddr g)
{
	if (r < 0)
		return r;
	struct stat nx;
	if (S_ISREG(st->st_mode) && (st->st_mode & 0111) && media_noexec(st->st_dev)) {
		nx = *st;
		nx.st_mode &= ~0111;
		st = &nx;
	}
	struct arm_stat64 s;
	memset(&s, 0, sizeof s);
	s.st_dev = (uint64_t)(uint32_t)st->st_dev;
	s.st_ino32 = (uint32_t)st->st_ino;
	s.st_mode = st->st_mode;
	s.st_nlink = st->st_nlink;
	s.st_uid = st->st_uid;
	s.st_gid = st->st_gid;
	s.st_rdev = (uint64_t)(uint32_t)st->st_rdev;
	s.st_size = st->st_size;
	s.st_blksize = (uint32_t)st->st_blksize;
	s.st_blocks = (uint64_t)st->st_blocks;
	s.atime = (uint32_t)st->st_atimespec.tv_sec;
	s.atime_nsec = (uint32_t)st->st_atimespec.tv_nsec;
	s.mtime = (uint32_t)st->st_mtimespec.tv_sec;
	s.mtime_nsec = (uint32_t)st->st_mtimespec.tv_nsec;
	s.ctime_ = (uint32_t)st->st_ctimespec.tv_sec;
	s.ctime_nsec = (uint32_t)st->st_ctimespec.tv_nsec;
	s.st_ino = st->st_ino;
	return put(g, &s, sizeof s) ? 0 : -EFAULT;
}

/* struct statx (linux/stat.h): the fields a program reads */
static int64_t statx_out(int64_t r, const struct stat *st, gaddr g)
{
	if (r < 0)
		return r;
	struct stat nx;
	if (S_ISREG(st->st_mode) && (st->st_mode & 0111) && media_noexec(st->st_dev)) {
		nx = *st;
		nx.st_mode &= ~0111;
		st = &nx;
	}
	uint8_t b[256];
	memset(b, 0, sizeof b);
	uint32_t mask = 0x7ff;	/* STATX_BASIC_STATS */
	uint32_t w32[] = { mask, (uint32_t)st->st_blksize };
	memcpy(b, w32, 8);
	uint64_t attrs = 0;
	memcpy(b + 8, &attrs, 8);
	uint32_t nlink = st->st_nlink, uid = st->st_uid, gid = st->st_gid;
	uint16_t mode = st->st_mode;
	memcpy(b + 16, &nlink, 4);
	memcpy(b + 20, &uid, 4);
	memcpy(b + 24, &gid, 4);
	memcpy(b + 28, &mode, 2);
	uint64_t ino = st->st_ino, size = (uint64_t)st->st_size, blocks = (uint64_t)st->st_blocks;
	memcpy(b + 32, &ino, 8);
	memcpy(b + 40, &size, 8);
	memcpy(b + 48, &blocks, 8);
	const struct timespec *ts[4] = { &st->st_atimespec, &st->st_birthtimespec, &st->st_ctimespec,
					 &st->st_mtimespec };
	for (int i = 0; i < 4; i++) {
		int64_t sec = ts[i]->tv_sec;
		uint32_t ns = (uint32_t)ts[i]->tv_nsec;
		memcpy(b + 64 + 16 * i, &sec, 8);
		memcpy(b + 72 + 16 * i, &ns, 4);
	}
	uint32_t devs[4] = { 0, 0, (uint32_t)major(st->st_dev), (uint32_t)minor(st->st_dev) };
	devs[0] = (uint32_t)major(st->st_rdev);
	devs[1] = (uint32_t)minor(st->st_rdev);
	memcpy(b + 128, devs, 16);
	return put(g, b, sizeof b) ? 0 : -EFAULT;
}

struct __attribute__((packed, aligned(4))) arm_statfs64 {
	uint32_t f_type, f_bsize;
	uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
	int32_t f_fsid[2];
	uint32_t f_namelen, f_frsize, f_flags, f_spare[4];
};
_Static_assert(sizeof(struct arm_statfs64) == 84, "ARM statfs64 is 84 bytes");

/* IXFS (RISC OS on Linux's module, unchanged) asks with fstatfs64 for
   OS_FSControl 49 and 55 (free space and the disc's size), and keeps only the
   low 32 bits of the bytes it works out, high words 0: on a disc of more than
   4 GB a program saw a few MB free, at random. Its answers are capped at
   4 GB - 1, as an older RISC OS filing system would give. !DiscIcon's Free
   asks with statfs64 on a path, and gets the whole disc. */
#define STATFS_CAP32(blocks, bsize) do { uint64_t c_ = 0xFFFFFFFFull / ((bsize) ? (bsize) : 1); \
	if ((blocks) > c_) (blocks) = c_; } while (0)

static int64_t statfs_out(int64_t r, const struct statfs *h, gaddr g, uint32_t size, bool cap32)
{
	if (r < 0)
		return r;
	if (size != sizeof(struct arm_statfs64))
		return -EINVAL;
	struct arm_statfs64 s;
	memset(&s, 0, sizeof s);
	s.f_type = 0xEF53;	/* as a Linux disc would say (EXT4_SUPER_MAGIC) */
	s.f_bsize = h->f_bsize;
	s.f_blocks = h->f_blocks;
	s.f_bfree = h->f_bfree;
	s.f_bavail = h->f_bavail;
	s.f_files = h->f_files;
	s.f_ffree = h->f_ffree;
	memcpy(s.f_fsid, &h->f_fsid, 8);
	s.f_namelen = 255;
	s.f_frsize = h->f_bsize;
	if (cap32) {
		STATFS_CAP32(s.f_blocks, s.f_bsize);
		STATFS_CAP32(s.f_bfree, s.f_bsize);
		STATFS_CAP32(s.f_bavail, s.f_bsize);
	}
	return put(g, &s, sizeof s) ? 0 : -EFAULT;
}

/* ---- I/O vectors ---- */

struct gvec {
	struct iovec *v;
	struct gbuf *b;
	uint32_t n;
};
static int64_t vec_get(struct gvec *x, gaddr g, uint32_t n, bool out)
{
	x->n = 0;
	if (n > 1024)
		return -EINVAL;
	x->v = calloc(n ? n : 1, sizeof *x->v);
	x->b = calloc(n ? n : 1, sizeof *x->b);
	for (uint32_t i = 0; i < n; i++) {
		struct iovec32 e;
		if (!get(&e, g + i * 8, 8) || !buf_get(&x->b[i], e.base, e.len, out)) {
			x->n = i;
			return -EFAULT;
		}
		x->n = i + 1;
		x->v[i].iov_base = x->b[i].p;
		x->v[i].iov_len = e.len;
	}
	return 0;
}
static void vec_done(struct gvec *x, int64_t total)
{
	for (uint32_t i = 0; i < x->n; i++) {
		int64_t n = total < 0 ? 0 : (total < (int64_t)x->b[i].len ? total : (int64_t)x->b[i].len);
		buf_done(&x->b[i], n);
		if (total > 0)
			total -= n;
	}
	free(x->v);
	free(x->b);
}

/* ---- sockets ---- */

#define L_SOL_SOCKET 1
#define L_AF_INET6 10
#define L_MSG_OOB 1
#define L_MSG_PEEK 2
#define L_MSG_DONTROUTE 4
#define L_MSG_CTRUNC 8
#define L_MSG_TRUNC 0x20
#define L_MSG_DONTWAIT 0x40
#define L_MSG_EOR 0x80
#define L_MSG_WAITALL 0x100
#define L_MSG_NOSIGNAL 0x4000
#define L_SOCK_NONBLOCK 04000
#define L_SOCK_CLOEXEC 02000000

static int msgflags_in(uint32_t f)
{
	int h = 0;
	if (f & L_MSG_OOB) h |= MSG_OOB;
	if (f & L_MSG_PEEK) h |= MSG_PEEK;
	if (f & L_MSG_DONTROUTE) h |= MSG_DONTROUTE;
	if (f & L_MSG_DONTWAIT) h |= MSG_DONTWAIT;
	if (f & L_MSG_EOR) h |= MSG_EOR;
	if (f & L_MSG_WAITALL) h |= MSG_WAITALL;
	return h;
}
static uint32_t msgflags_out(int h)
{
	uint32_t f = 0;
	if (h & MSG_OOB) f |= L_MSG_OOB;
	if (h & MSG_TRUNC) f |= L_MSG_TRUNC;
	if (h & MSG_CTRUNC) f |= L_MSG_CTRUNC;
	if (h & MSG_EOR) f |= L_MSG_EOR;
	return f;
}

static int domain_in(int d) { return d == L_AF_INET6 ? AF_INET6 : d; }

/* the other ends of the guest's seqpacket sockets, until connected */
#define SEQFDS 4096
static int seqpeer[SEQFDS];
static void seqpeer_set(int fd, int peer)
{
	if (fd < 0 || fd >= SEQFDS)
		return;
	if (seqpeer[fd] > 0)
		close(seqpeer[fd] - 1);
	seqpeer[fd] = peer + 1;
}
/* ICMP datagram sockets (Linux's ping sockets, which RISC OS 5.31-32's
   Ping uses): Linux gives a received message without its IP header,
   macOS with it, so it's taken off here */
static bool icmpfd[SEQFDS];
static uint16_t icmpid[SEQFDS];
static void icmp_set(int fd, bool on)
{
	if (fd >= 0 && fd < SEQFDS) {
		icmpfd[fd] = on;
		icmpid[fd] = 0;
	}
}
static bool icmp_is(int fd) { return fd >= 0 && fd < SEQFDS && icmpfd[fd]; }
/* the echo identifier each ICMP socket last sent, plus 1: Linux gives a
   ping socket only the replies to its own requests, macOS gives every
   ICMP socket every reply, so RISC OS (which opens two) saw each twice */
static void icmp_sent(int fd, const struct msghdr *h)
{
	if (!icmp_is(fd) || h->msg_iovlen < 1 || h->msg_iov[0].iov_len < 8)
		return;
	const uint8_t *p = h->msg_iov[0].iov_base;
	if (p[0] == 8)						/* an echo request */
		icmpid[fd] = (uint16_t)((p[4] << 8 | p[5]) + 1);
}
/* whether a received message (IP header already off) is this socket's */
static bool icmp_mine(int fd, const uint8_t *p, int64_t n)
{
	if (!icmp_is(fd) || n < 8 || p[0] != 0)	/* not an echo reply */
		return true;
	/* (a socket that has sent no request would have no identifier on
	   Linux, so gets no replies) */
	return (uint16_t)((p[4] << 8 | p[5]) + 1) == icmpid[fd];
}
/* a received message: the IP header taken off; the new length */
static int64_t icmp_strip(uint8_t *p, int64_t n)
{
	if (n < 20 || (p[0] >> 4) != 4)
		return n;
	int hl = (p[0] & 15) * 4;
	if (hl < 20 || hl > n)
		return n;
	memmove(p, p + hl, (size_t)(n - hl));
	return n - hl;
}
static int seqpeer_take(int fd)
{
	if (fd < 0 || fd >= SEQFDS || !seqpeer[fd])
		return -1;
	int p = seqpeer[fd] - 1;
	seqpeer[fd] = 0;
	return p;
}

/* a Linux sockaddr (a 16-bit family first) as Darwin's (length, family) */
static int64_t sa_in(gaddr g, uint32_t len, struct sockaddr_storage *h, socklen_t *hlen)
{
	uint8_t b[sizeof(struct sockaddr_storage)];
	if (len > sizeof b || len < 2 || !get(b, g, len))
		return -EINVAL;
	uint16_t fam;
	memcpy(&fam, b, 2);
	memset(h, 0, sizeof *h);
	if (fam == AF_UNIX) {
		struct sockaddr_un *u = (struct sockaddr_un *)h;
		u->sun_family = AF_UNIX;
		size_t n = len - 2;
		if (n >= sizeof u->sun_path)
			n = sizeof u->sun_path - 1;
		memcpy(u->sun_path, b + 2, n);
		u->sun_len = (uint8_t)(2 + n);
		*hlen = (socklen_t)(2 + n);
	} else if (fam == AF_INET) {
		struct sockaddr_in *in = (struct sockaddr_in *)h;
		in->sin_len = sizeof *in;
		in->sin_family = AF_INET;
		memcpy(&in->sin_port, b + 2, 2);
		memcpy(&in->sin_addr, b + 4, 4);
		*hlen = sizeof *in;
	} else if (fam == L_AF_INET6) {
		struct sockaddr_in6 *in = (struct sockaddr_in6 *)h;
		in->sin6_len = sizeof *in;
		in->sin6_family = AF_INET6;
		memcpy(&in->sin6_port, b + 2, 2);
		memcpy(&in->sin6_flowinfo, b + 4, 4);
		memcpy(&in->sin6_addr, b + 8, 16);
		memcpy(&in->sin6_scope_id, b + 24, 4);
		*hlen = sizeof *in;
	} else
		return -EAFNOSUPPORT;
	return 0;
}

static void sa_out(const struct sockaddr_storage *h, socklen_t hlen, gaddr g, gaddr glen)
{
	uint32_t room;
	if (!g || !glen || !get(&room, glen, 4))
		return;
	uint8_t b[sizeof(struct sockaddr_storage)];
	memset(b, 0, sizeof b);
	uint32_t n;
	uint16_t fam = h->ss_family;
	if (fam == AF_INET6)
		fam = L_AF_INET6;
	memcpy(b, &fam, 2);
	if (h->ss_family == AF_UNIX) {
		const struct sockaddr_un *u = (const struct sockaddr_un *)h;
		size_t pl = hlen > 2 ? hlen - 2 : 0;
		if (pl > sizeof u->sun_path)
			pl = sizeof u->sun_path;
		memcpy(b + 2, u->sun_path, pl);
		n = (uint32_t)(2 + strnlen(u->sun_path, pl) + (pl ? 1 : 0));
	} else if (h->ss_family == AF_INET) {
		const struct sockaddr_in *in = (const struct sockaddr_in *)h;
		memcpy(b + 2, &in->sin_port, 2);
		memcpy(b + 4, &in->sin_addr, 4);
		n = 16;
	} else if (h->ss_family == AF_INET6) {
		const struct sockaddr_in6 *in = (const struct sockaddr_in6 *)h;
		memcpy(b + 2, &in->sin6_port, 2);
		memcpy(b + 4, &in->sin6_flowinfo, 4);
		memcpy(b + 8, &in->sin6_addr, 16);
		memcpy(b + 24, &in->sin6_scope_id, 4);
		n = 28;
	} else
		n = 2;
	put(g, b, n < room ? n : room);
	put(glen, &n, 4);
}

/* ShareFS while another RoMac has its ports (sharefs.h) */
static bool sharefs_drop(const struct sockaddr_in *to, socklen_t n)
{
	return sharefs_unplugged && to && n >= sizeof *to && to->sin_family == AF_INET && sharefs_port(ntohs(to->sin_port));
}

static int64_t bind_guest(int fd, const struct sockaddr *sa, socklen_t sl)
{
	int64_t r = R(bind(fd, sa, sl));
	const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
	int type = 0;
	socklen_t tl = sizeof type;
	if (r != -EADDRINUSE || sa->sa_family != AF_INET || !sharefs_port(ntohs(in->sin_port)) ||
	    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) || type != SOCK_DGRAM)
		return r;
	struct sockaddr_in lo = { .sin_len = sizeof lo, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (bind(fd, (struct sockaddr *)&lo, sizeof lo))
		return r;
	if (!atomic_exchange(&sharefs_unplugged, true))
		fprintf(stderr, "runway: ShareFS: another program (another RoMac?) has its ports, so this one sees no shared discs\n");
	return 0;
}

/* setsockopt and getsockopt: SOL_SOCKET's options have other numbers */
static bool sockopt_in(int *level, int *name)
{
	if (*level != L_SOL_SOCKET)
		return true;
	*level = SOL_SOCKET;
	switch (*name) {
	case 2: *name = SO_REUSEADDR; return true;
	case 3: *name = SO_TYPE; return true;
	case 4: *name = SO_ERROR; return true;
	case 5: *name = SO_DONTROUTE; return true;
	case 6: *name = SO_BROADCAST; return true;
	case 7: *name = SO_SNDBUF; return true;
	case 8: *name = SO_RCVBUF; return true;
	case 9: *name = SO_KEEPALIVE; return true;
	case 10: *name = SO_OOBINLINE; return true;
	case 15: *name = SO_REUSEPORT; return true;
	case 18: *name = SO_RCVLOWAT; return true;
	case 19: *name = SO_SNDLOWAT; return true;
	case 30: *name = SO_ACCEPTCONN; return true;
	default: return false;
	}
}

struct arm_msghdr {
	uint32_t name, namelen, iov, iovlen, control, controllen, flags;
};
#define A_CMSG_ALIGN(n) (((n) + 3u) & ~3u)
#define A_CMSG_HDR 12u

/* A broadcast to 255.255.255.255 (LanMan98's NetBIOS name queries): macOS
   sends it out of the primary interface only, and refuses it with
   EADDRNOTAVAIL when that is a VPN's point-to-point link (utun). Then it goes
   to each broadcast-capable network's own broadcast address instead, which
   is what reaches the machines next to the Mac. */
static int64_t send_bcast(int fd, struct msghdr *h, int flags)
{
	if (sharefs_drop(h->msg_name, h->msg_namelen)) {
		int64_t n = 0;
		for (int i = 0; i < h->msg_iovlen; i++)
			n += (int64_t)h->msg_iov[i].iov_len;
		return n;
	}
	icmp_sent(fd, h);
	int64_t r = R(sendmsg(fd, h, flags));
	/* a ping to a neighbour that doesn't answer: macOS refuses the send
	   once it has given up finding it (EHOSTUNREACH, or EPIPE on a
	   connected socket), Linux takes it and the request goes unanswered
	   (RISC OS's Ping said "sendto: EPIPE") */
	if (icmp_is(fd) && (r == -EHOSTUNREACH || r == -EHOSTDOWN || r == -EPIPE)) {
		int64_t n = 0;
		for (int i = 0; i < h->msg_iovlen; i++)
			n += (int64_t)h->msg_iov[i].iov_len;
		return n;
	}
	struct sockaddr_in *to = (struct sockaddr_in *)h->msg_name;
	if ((r != -EADDRNOTAVAIL && r != -ENETUNREACH && r != -EHOSTUNREACH) || !to ||
	    h->msg_namelen < sizeof *to || to->sin_family != AF_INET || to->sin_addr.s_addr != INADDR_BROADCAST)
		return r;
	struct ifaddrs *ifs;
	if (getifaddrs(&ifs))
		return r;
	struct sockaddr_in each = *to;
	int64_t best = r;
	for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_broadaddr ||
		    (i->ifa_flags & (IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_LOOPBACK)) != (IFF_UP | IFF_RUNNING | IFF_BROADCAST))
			continue;
		each.sin_addr = ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr;
		h->msg_name = &each;
		int64_t e = R(sendmsg(fd, h, flags));
		if (e >= 0 && best < 0)
			best = e;
	}
	h->msg_name = to;
	freeifaddrs(ifs);
	return best;
}

static int64_t do_sendmsg(struct gthread *t, int fd, gaddr gm, uint32_t flags)
{
	struct arm_msghdr m;
	if (!get(&m, gm, sizeof m))
		return -EFAULT;
	struct gvec v;
	int64_t r = vec_get(&v, m.iov, m.iovlen, false);
	if (r) {
		vec_done(&v, -1);
		return r;
	}
	struct sockaddr_storage sa;
	socklen_t salen = 0;
	if (m.name && (r = sa_in(m.name, m.namelen, &sa, &salen))) {
		vec_done(&v, -1);
		return r;
	}
	struct msghdr h = { m.name ? &sa : NULL, salen, v.v, (int)m.iovlen, NULL, 0, 0 };
	uint8_t *ctl = NULL;
	if (m.control && m.controllen) {
		uint8_t *gc = malloc(m.controllen);
		if (!get(gc, m.control, m.controllen)) {
			free(gc);
			vec_done(&v, -1);
			return -EFAULT;
		}
		ctl = calloc(1, m.controllen * 2 + 64);
		size_t out = 0;
		for (uint32_t off = 0; off + A_CMSG_HDR <= m.controllen;) {
			uint32_t len, level, type;
			memcpy(&len, gc + off, 4);
			memcpy(&level, gc + off + 4, 4);
			memcpy(&type, gc + off + 8, 4);
			if (len < A_CMSG_HDR || off + len > m.controllen)
				break;
			struct cmsghdr *c = (struct cmsghdr *)(ctl + out);
			c->cmsg_len = CMSG_LEN(len - A_CMSG_HDR);
			c->cmsg_level = level == L_SOL_SOCKET ? SOL_SOCKET : (int)level;
			c->cmsg_type = (int)type;	/* SCM_RIGHTS is 1 on both */
			memcpy(CMSG_DATA(c), gc + off + A_CMSG_HDR, len - A_CMSG_HDR);
			out += CMSG_SPACE(len - A_CMSG_HDR);
			off += A_CMSG_ALIGN(len);
		}
		free(gc);
		h.msg_control = ctl;
		h.msg_controllen = (socklen_t)out;
	}
	r = send_bcast(fd, &h, msgflags_in(flags));
	free(ctl);
	vec_done(&v, r);
	return r;
}

static int64_t do_recvmsg(int fd, gaddr gm, uint32_t flags)
{
	struct arm_msghdr m;
	if (!get(&m, gm, sizeof m) || !mem_ok(gm, sizeof m, true))
		return -EFAULT;
	struct gvec v;
	int64_t r = vec_get(&v, m.iov, m.iovlen, true);
	if (r) {
		vec_done(&v, -1);
		return r;
	}
	if (m.control && !mem_ok(m.control, m.controllen, true)) {
		vec_done(&v, -1);
		return -EFAULT;
	}
	size_t hlen = m.control ? m.controllen * 2 + 64 : 0;
	uint8_t *ctl = hlen ? calloc(1, hlen) : NULL;
	struct sockaddr_storage sa;
	struct msghdr h = { m.name ? &sa : NULL, m.name ? (socklen_t)sizeof sa : 0, v.v, (int)m.iovlen, ctl,
			    (socklen_t)hlen, 0 };
	for (;;) {
		r = R(recvmsg(fd, &h, msgflags_in(flags)));
		if (r > 0 && icmp_is(fd) && m.iovlen == 1) {
			r = icmp_strip(v.v[0].iov_base, r);
			if (!icmp_mine(fd, v.v[0].iov_base, r)) {
				h.msg_namelen = m.name ? (socklen_t)sizeof sa : 0;
				h.msg_controllen = (socklen_t)hlen;
				continue;
			}
		}
		break;
	}
	if (r >= 0) {
		uint32_t out = 0;
		uint32_t fl = msgflags_out(h.msg_flags);
		for (struct cmsghdr *c = h.msg_controllen ? CMSG_FIRSTHDR(&h) : NULL; c; c = CMSG_NXTHDR(&h, c)) {
			uint32_t dlen = (uint32_t)(c->cmsg_len - CMSG_LEN(0));
			if (out + A_CMSG_HDR + dlen > m.controllen) {
				fl |= L_MSG_CTRUNC;
				break;
			}
			uint32_t hdr[3] = { A_CMSG_HDR + dlen,
					    c->cmsg_level == SOL_SOCKET ? L_SOL_SOCKET : (uint32_t)c->cmsg_level,
					    (uint32_t)c->cmsg_type };
			put(m.control + out, hdr, 12);
			put(m.control + out + A_CMSG_HDR, CMSG_DATA(c), dlen);
			out += A_CMSG_ALIGN(A_CMSG_HDR + dlen);
		}
		m.controllen = out < m.controllen ? out : m.controllen;
		if (m.name) {
			uint32_t nl = m.namelen;
			gaddr tmpl = gm + 4;	/* namelen's own word */
			put(tmpl, &nl, 4);
			sa_out(&sa, h.msg_namelen, m.name, tmpl);
			get(&m.namelen, tmpl, 4);
		}
		m.flags = fl;
		put(gm, &m, sizeof m);
	}
	free(ctl);
	vec_done(&v, r);
	return r;
}

/* ---- directories: getdents64 from readdir ---- */

#define NFDS 4096
static struct dirstate {
	DIR *d;
	struct dirent pend;
	bool has_pend;
	bool hide;	/* leave out what the Finder hides (root_hides_in) */
	char *mac;	/* the folder's Mac path, for root_gone */
	const char *const *extra;	/* names listed after the folder's own (root_extra) */
	int nextra, xi;
} *dirs[NFDS];

/* what the Finder doesn't show: names starting with '.', and files flagged
   hidden (~/Library) */
static bool finder_hidden(DIR *d, const struct dirent *e)
{
	const char *n = e->d_name;
	if (n[0] == '.')
		return n[1] && strcmp(n, "..");
	struct stat st;
	return fstatat(dirfd(d), n, &st, AT_SYMLINK_NOFOLLOW) == 0 && (st.st_flags & UF_HIDDEN);
}

static void dir_forget(int fd)
{
	if (fd >= 0 && fd < NFDS && dirs[fd]) {
		closedir(dirs[fd]->d);
		free(dirs[fd]->mac);
		free(dirs[fd]);
		dirs[fd] = NULL;
	}
}

static int64_t do_getdents64(int fd, gaddr g, uint32_t size)
{
	if (fd < 0 || fd >= NFDS)
		return -EBADF;
	struct stat st;
	if (fstat(fd, &st))
		return -errno;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	if (!dirs[fd]) {
		/* a folder opened for searching (O_SEARCH, the openat case) reads
		   as empty: opened again here to read it */
		int fl = fcntl(fd, F_GETFL);
		int d2 = fl >= 0 && (fl & O_EXEC) ? openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : dup(fd);
		DIR *d = d2 < 0 ? NULL : fdopendir(d2);
		if (!d) {
			if (d2 >= 0)
				close(d2);
			return -errno;
		}
		dirs[fd] = calloc(1, sizeof *dirs[fd]);
		dirs[fd]->d = d;
		char m[PATH_MAX];
		if (fcntl(fd, F_GETPATH, m) == 0) {
			dirs[fd]->hide = root_hides_in(m);
			dirs[fd]->mac = strdup(m);
			dirs[fd]->extra = root_extra(m, &dirs[fd]->nextra);
		}
	}
	struct dirstate *ds = dirs[fd];
	struct gbuf b;
	if (!buf_get(&b, g, size, true))
		return -EFAULT;
	uint8_t *out = b.p;
	uint32_t used = 0;
	for (;;) {
		struct dirent *e, xe;
		bool x = false;
		if (ds->has_pend)
			e = &ds->pend;
		else {
			errno = 0;
			e = readdir(ds->d);
			if (!e) {
				if (ds->xi >= ds->nextra)
					break;
				memset(&xe, 0, sizeof xe);
				snprintf(xe.d_name, sizeof xe.d_name, "%s", ds->extra[ds->xi]);
				xe.d_ino = 0x7f000000u + (unsigned)ds->xi;
				xe.d_type = DT_DIR;
				e = &xe;
				x = true;
			}
		}
		if (e != &ds->pend && ((ds->hide && (finder_hidden(ds->d, e) || (ds->mac && root_gone(ds->mac, e->d_name)))) ||
					       (!strcmp(e->d_name, ".DS_Store") && root_hides_finder_files())))
			continue;
		char nm[1024];
		uint32_t nl = (uint32_t)name_out(e->d_name, nm, sizeof nm);
		uint32_t reclen = (19 + nl + 1 + 7) & ~7u;
		if (used + reclen > size) {
			if (e != &ds->pend && !x) {
				ds->pend = *e;
				ds->has_pend = true;
			}
			if (!used) {
				buf_done(&b, 0);
				return -EINVAL;
			}
			break;
		}
		ds->has_pend = false;
		if (x)
			ds->xi++;
		uint64_t ino = e->d_ino;
		int64_t off = used + reclen;
		uint16_t rl = (uint16_t)reclen;
		memset(out + used, 0, reclen);
		memcpy(out + used, &ino, 8);
		memcpy(out + used + 8, &off, 8);
		memcpy(out + used + 16, &rl, 2);
		out[used + 18] = e->d_type;
		memcpy(out + used + 19, nm, nl);
		used += reclen;
	}
	buf_done(&b, used);
	return used;
}

/* ---- epoll from kqueue ---- */

#define L_EPOLLIN 0x001
#define L_EPOLLPRI 0x002
#define L_EPOLLOUT 0x004
#define L_EPOLLERR 0x008
#define L_EPOLLHUP 0x010
#define L_EPOLLRDHUP 0x2000
#define L_EPOLLONESHOT (1u << 30)
#define L_EPOLLET (1u << 31)

static bool is_epoll[NFDS];

static int64_t epoll_create(uint32_t flags)
{
	int kq = kqueue();
	if (kq < 0)
		return -errno;
	set_cloexec(kq, flags & L_O_CLOEXEC);
	if (kq < NFDS)
		is_epoll[kq] = true;
	return kq;
}

static int64_t epoll_ctl(int ep, int op, int fd, gaddr gev)
{
	if (ep < 0 || ep >= NFDS || !is_epoll[ep])
		return -EINVAL;
	uint32_t ev[4] = { 0 };	/* events, pad, data (64 bits) */
	if (op != 2 && !get(ev, gev, 16))
		return -EFAULT;
	struct stat st;
	if (fstat(fd, &st))
		return -EBADF;
	if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))
		return -EPERM;	/* epoll_ctl(2): files are always ready, and refused */
	uint64_t data = (uint64_t)ev[3] << 32 | ev[2];
	struct kevent k[2];
	uint16_t base = (ev[0] & L_EPOLLET) ? EV_CLEAR : 0;
	if (ev[0] & L_EPOLLONESHOT)
		base |= EV_DISPATCH;
	switch (op) {
	case 1: case 3: {	/* EPOLL_CTL_ADD, EPOLL_CTL_MOD */
		EV_SET(&k[0], fd, EVFILT_READ, (ev[0] & (L_EPOLLIN | L_EPOLLPRI | L_EPOLLRDHUP)) ?
		       EV_ADD | EV_ENABLE | base : EV_ADD | EV_DISABLE, 0, 0, (void *)(uintptr_t)data);
		EV_SET(&k[1], fd, EVFILT_WRITE, (ev[0] & L_EPOLLOUT) ? EV_ADD | EV_ENABLE | base : EV_ADD | EV_DISABLE,
		       0, 0, (void *)(uintptr_t)data);
		return R(kevent(ep, k, 2, NULL, 0, NULL)) < 0 ? -errno : 0;
	}
	case 2:			/* EPOLL_CTL_DEL */
		EV_SET(&k[0], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
		EV_SET(&k[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
		kevent(ep, k, 2, NULL, 0, NULL);
		return 0;
	}
	return -EINVAL;
}

/* events ready now, as ARM epoll_events (16 bytes: events, pad, data) */
int64_t epoll_collect(int ep, gaddr gev, int max)
{
	struct kevent k[64];
	if (max > 64)
		max = 64;
	struct timespec zero = { 0, 0 };
	int n = kevent(ep, NULL, 0, k, max, &zero);
	if (n < 0)
		return -errno;
	uint32_t out[64][4];
	uintptr_t ids[64];
	int m = 0;
	for (int i = 0; i < n; i++) {
		uint32_t e = 0;
		if (k[i].filter == EVFILT_READ)
			e |= L_EPOLLIN;
		if (k[i].filter == EVFILT_WRITE)
			e |= L_EPOLLOUT;
		if (k[i].flags & EV_EOF)
			e |= L_EPOLLHUP | (k[i].filter == EVFILT_READ ? L_EPOLLRDHUP : 0);
		if (k[i].flags & EV_ERROR)
			e |= L_EPOLLERR;
		int j = 0;
		while (j < m && ids[j] != k[i].ident)
			j++;
		if (j == m) {
			ids[m] = k[i].ident;
			uint64_t data = (uint64_t)(uintptr_t)k[i].udata;
			out[m][0] = 0;
			out[m][1] = 0;
			out[m][2] = (uint32_t)data;
			out[m][3] = (uint32_t)(data >> 32);
			m++;
		}
		out[j][0] |= e;
	}
	if (m && !put(gev, out, (uint32_t)m * 16))
		return -EFAULT;
	return m;
}

/* ---- memfd from an unlinked temporary file ---- */

static int64_t do_memfd_create(uint32_t flags)
{
	int fd = host_anon_file("romac-memfd", flags & 1 /* MFD_CLOEXEC */);
	if (fd < 0)
		return -errno;
	if (fd < NPATHFDS) {	/* an entry no descriptor has now */
		static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
		static bool used[NMEMFDS + 1];
		pthread_mutex_lock(&lk);
		memset(used, 0, sizeof used);
		for (int i = 0; i < NPATHFDS; i++)
			used[fd_memfd[i]] = true;
		unsigned m = 1;
		while (m <= NMEMFDS && used[m])
			m++;
		if (m <= NMEMFDS) {
			memfds[m - 1] = (struct memfd){ false, 0 };
			fd_memfd[fd] = (uint16_t)m;
		}
		pthread_mutex_unlock(&lk);
	}
	return fd;
}

/* ---- futexes ---- */

struct fwaiter {
	gaddr addr;
	uint32_t bitset;
	bool woken;
	pthread_cond_t cv;
	struct fwaiter *next;
};
static pthread_mutex_t fut_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fwaiter *fwaiters;

static int64_t futex_wait(struct gthread *t, gaddr addr, uint32_t val, const struct timespec *rel, uint32_t bitset,
			  bool absolute, clockid_t clk)
{
	if (!mem_ok(addr, 4, false))
		return -EFAULT;
	struct timespec deadline;
	if (rel) {
		if (absolute) {
			/* convert to the realtime clock condition variables use */
			struct timespec now, rt;
			clock_gettime(clk, &now);
			clock_gettime(CLOCK_REALTIME, &rt);
			int64_t ns = (rel->tv_sec - now.tv_sec) * 1000000000LL + (rel->tv_nsec - now.tv_nsec);
			if (ns < 0)
				ns = 0;
			deadline.tv_sec = rt.tv_sec + (rt.tv_nsec + ns) / 1000000000LL;
			deadline.tv_nsec = (rt.tv_nsec + ns) % 1000000000LL;
		} else {
			clock_gettime(CLOCK_REALTIME, &deadline);
			deadline.tv_sec += rel->tv_sec;
			deadline.tv_nsec += rel->tv_nsec;
			if (deadline.tv_nsec >= 1000000000L) {
				deadline.tv_sec++;
				deadline.tv_nsec -= 1000000000L;
			}
		}
	}
	struct fwaiter w = { addr, bitset, false, PTHREAD_COND_INITIALIZER, NULL };
	pthread_mutex_lock(&fut_lock);
	uint32_t cur_val;
	mem_copy_in(&cur_val, addr, 4);
	if (cur_val != val) {
		pthread_mutex_unlock(&fut_lock);
		return -EAGAIN;
	}
	w.next = fwaiters;
	fwaiters = &w;
	t->futex_waiter = &w;
	__atomic_store_n(&t->in_block, 1, __ATOMIC_SEQ_CST);
	int64_t r = 0;
	for (;;) {
		if (w.woken)
			break;
		if (__atomic_exchange_n(&t->wake_pending, 0, __ATOMIC_SEQ_CST)) {
			pthread_mutex_unlock(&fut_lock);
			bool d = sig_deliverable(t);
			pthread_mutex_lock(&fut_lock);
			if (d && !w.woken) {
				r = -EINTR;
				break;
			}
			continue;
		}
		int e = rel ? pthread_cond_timedwait(&w.cv, &fut_lock, &deadline) : pthread_cond_wait(&w.cv, &fut_lock);
		if (e == ETIMEDOUT && !w.woken) {
			r = -ETIMEDOUT;
			break;
		}
	}
	for (struct fwaiter **p = &fwaiters; *p; p = &(*p)->next)
		if (*p == &w) {
			*p = w.next;
			break;
		}
	t->futex_waiter = NULL;
	__atomic_store_n(&t->in_block, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&fut_lock);
	pthread_cond_destroy(&w.cv);
	if (r == 0 || r == -ETIMEDOUT)
		return r;
	return sig_deliverable(t) ? -EINTR : 0;
}

static int64_t futex_wake(gaddr addr, uint32_t n, uint32_t bitset)
{
	int64_t woken = 0;
	pthread_mutex_lock(&fut_lock);
	for (struct fwaiter *w = fwaiters; w && woken < n; w = w->next)
		if (w->addr == addr && !w->woken && (w->bitset & bitset)) {
			w->woken = true;
			pthread_cond_signal(&w->cv);
			woken++;
		}
	pthread_mutex_unlock(&fut_lock);
	return woken;
}

void host_futex_wake(gaddr a, int n) { futex_wake(a, (uint32_t)n, ~0u); }

void host_futex_kick(struct gthread *t)
{
	pthread_mutex_lock(&fut_lock);
	__atomic_store_n(&t->wake_pending, 1, __ATOMIC_SEQ_CST);
	struct fwaiter *w = t->futex_waiter;
	if (w)
		pthread_cond_signal(&w->cv);
	pthread_mutex_unlock(&fut_lock);
}

/* ---- the rest ---- */

#define PR_SET_PDEATHSIG 1
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39

static int64_t do_prctl(struct gthread *t, const uint32_t *a)
{
	switch (a[0]) {
	case PR_SET_SECCOMP:
		return a[1] == 2 ? seccomp_install(t, a[2]) : -EINVAL;
	case PR_GET_SECCOMP:
		return t->filters ? 2 : 0;
	case PR_SET_NO_NEW_PRIVS:
		if (a[1] != 1 || a[2] || a[3] || a[4])
			return -EINVAL;
		t->no_new_privs = true;
		return 0;
	case PR_GET_NO_NEW_PRIVS:
		return t->no_new_privs;
	case PR_SET_NAME: {
		char n[16] = "";
		for (int i = 0; i < 15; i++) {
			if (!get(&n[i], a[1] + i, 1))
				return -EFAULT;
			if (!n[i])
				break;
		}
		memcpy(t->name, n, 16);
		return 0;
	}
	case PR_GET_NAME:
		return put(a[1], t->name, 16) ? 0 : -EFAULT;
	case PR_SET_PDEATHSIG:
	case PR_SET_DUMPABLE:
		return 0;
	case PR_GET_DUMPABLE:
		return 1;
	default:
		return -EINVAL;
	}
}

static const char *nr_name(uint32_t nr)
{
	if (nr < sizeof arm_nr_names / sizeof arm_nr_names[0] && arm_nr_names[nr])
		return arm_nr_names[nr];
	switch (nr) {
	case ARM_NR_cacheflush: return "cacheflush";
	case ARM_NR_set_tls: return "set_tls";
	case ARM_NR_get_tls: return "get_tls";
	case ARM_NR_runway_stricthw: return "runway_stricthw";
	case ARM_NR_breakpoint: return "breakpoint";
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

/* A send on a TCP socket whose connect is still in progress: Linux says
   EAGAIN (or waits, if the socket blocks), macOS says ENOTCONN. Iris sends
   its first bytes straight after a non-blocking connect, so a site that is
   slow to answer failed with "socket is not connected". */
static int64_t send_connecting(int fd, int64_t r)
{
	if (r != -ENOTCONN)
		return r;
	struct tcp_connection_info ci;
	socklen_t len = sizeof ci;
	if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &ci, &len) < 0 ||
	    (ci.tcpi_state != TCPS_SYN_SENT && ci.tcpi_state != TCPS_SYN_RECEIVED))
		return r;
	/* only a non-blocking socket can be sent to while it connects (a
	   blocking connect returns when it's done) */
	int fl = fcntl(fd, F_GETFL);
	return fl >= 0 && (fl & O_NONBLOCK) ? -EAGAIN : r;
}

static int64_t sleep_for(struct gthread *t, clockid_t clock, int flags, const struct timespec *req,
			 struct timespec *left)
{
	struct timespec rel = *req;
	if (req->tv_nsec < 0 || req->tv_nsec >= 1000000000L || req->tv_sec < 0)
		return -EINVAL;
	if (flags & 1) {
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

/* Linux's flock64 (12-14, 36-38): there is one process, so no lock is ever
   held by another; F_GETLK says so. */
static int64_t do_lock(uint32_t cmd, gaddr arg)
{
	if (cmd == 12 || cmd == 36) {	/* F_GETLK64, F_OFD_GETLK */
		uint16_t unlck = 2;	/* F_UNLCK */
		return put(arg, &unlck, 2) ? 0 : -EFAULT;
	}
	return mem_ok(arg, 24, false) ? 0 : -EFAULT;
}

static int64_t do_fcntl(int fd, uint32_t cmd, uint32_t arg)
{
	switch (cmd) {
	case 0: { int64_t r = R(fcntl(fd, F_DUPFD, (int)arg)); pathfd_dup(fd, r); return r; }
	case 1030: { int64_t r = R(fcntl(fd, F_DUPFD_CLOEXEC, (int)arg)); pathfd_dup(fd, r); return r; }
	case 1031:	/* F_SETPIPE_SZ: macOS sizes its pipes itself (up to 64 KB);
			   say the size asked for, at least a page, as Linux does */
	case 1032: {	/* F_GETPIPE_SZ */
		struct stat st;
		if (fstat(fd, &st) < 0)
			return -errno;
		if (!S_ISFIFO(st.st_mode))
			return -EBADF;
		uint32_t n = cmd == 1031 ? arg : 65536;
		uint32_t p = 4096;
		while (p < n && p < (1u << 20))
			p <<= 1;
		return p;
	}
	case 1: return R(fcntl(fd, F_GETFD));
	case 2: return R(fcntl(fd, F_SETFD, (int)(arg & 1)));
	case 3: {
		int64_t r = R(fcntl(fd, F_GETFL));
		if (r >= 0) {
			r = oflags_out((int)r);
			if (async_is_on(fd))
				r |= L_O_ASYNC;
		}
		return r;
	}
	case 4: {
		int h = oflags_in(arg & ~L_O_ASYNC) & (O_APPEND | O_NONBLOCK);
		int64_t r = R(fcntl(fd, F_SETFL, h));
		if (r == 0)
			r = async_set(fd, (arg & L_O_ASYNC) != 0);
		return r;
	}
	case 12: case 13: case 14: case 36: case 37: case 38:
		return do_lock(cmd, arg);
	case 8: return async_setown(fd, (int32_t)arg);
	case 9: return async_getown(fd);
	case 10: return async_setsig(fd, (int32_t)arg);
	case 11: return async_getsig(fd);
	case 1033: case 1034: return -EINVAL;	/* seals */
	default:
		rw_log("fcntl command %u: not built, -EINVAL", cmd);
		return -EINVAL;
	}
}

/* A disc device's size and sector size (FileCore discs given to SCSILinux,
   mac/media.c): -1 if fd isn't a disc. */
static int64_t disk_bytes(int fd, uint32_t *secsize)
{
	struct stat st;
	uint32_t bs = 0;
	uint64_t n = 0;
	if (fstat(fd, &st) || !(S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) ||
	    ioctl(fd, DKIOCGETBLOCKSIZE, &bs) || ioctl(fd, DKIOCGETBLOCKCOUNT, &n) || !bs)
		return -1;
	if (secsize)
		*secsize = bs;
	return (int64_t)(n * bs);
}

/* pread/pwrite, also on a raw disc (FileCore discs given to SCSILinux,
   mac/media.c), where macOS takes only whole sectors: other transfers
   are made of whole ones (read, changed, written back). */
static ssize_t disc_pio(int fd, void *p, size_t n, off_t off, bool wr)
{
	ssize_t r = wr ? pwrite(fd, p, n, off) : pread(fd, p, n, off);
	uint32_t bs;
	if (r >= 0 || errno != EINVAL || !n)
		return r;
	if (disk_bytes(fd, &bs) < 0) {
		errno = EINVAL;	/* (not a disc: the transfer's own error) */
		return -1;
	}
	off_t lo = off & ~(off_t)(bs - 1), hi = (off + (off_t)n + bs - 1) & ~(off_t)(bs - 1);
	size_t len = (size_t)(hi - lo), at = (size_t)(off - lo);
	uint8_t *t = valloc(len);
	if (!t) {
		errno = ENOMEM;
		return -1;
	}
	ssize_t g = pread(fd, t, len, lo);
	if (g < 0) {
		free(t);
		return -1;
	}
	if (!wr) {
		size_t c = (size_t)g > at ? (size_t)g - at : 0;
		if (c > n)
			c = n;
		memcpy(p, t + at, c);
		free(t);
		return (ssize_t)c;
	}
	if ((size_t)g < len)
		memset(t + g, 0, len - (size_t)g);
	memcpy(t + at, p, n);
	g = pwrite(fd, t, len, lo);
	free(t);
	return g < 0 ? -1 : (ssize_t)n;
}

/* Network interfaces (Linux's SIOCGIF* calls, include/uapi/linux/if.h and
   linux/sockios.h), from getifaddrs. On 32-bit ARM, struct ifreq is 32
   bytes (a 16-byte name, then a 16-byte union) and struct ifconf is 8 (int
   ifc_len, then the buffer's address). SIOCGIFCONF lists IPv4 addresses
   only, as Linux does. RISC OS 5.31-32's ShareFS and Freeway ask for it. */
#include <net/if_dl.h>
static uint32_t ifflags_out(unsigned f)
{
	uint32_t l = f & 0x3ff;			/* UP ... ALLMULTI: the same bits */
	if (f & IFF_MULTICAST)
		l |= 0x1000;
	return l;
}
static void sin_out(uint8_t *g, const struct sockaddr *a)
{
	memset(g, 0, 16);
	if (!a || a->sa_family != AF_INET)
		return;
	g[0] = 2;				/* AF_INET, little-endian u16 */
	memcpy(g + 4, &((const struct sockaddr_in *)a)->sin_addr, 4);
}
static int64_t do_ifioctl(uint32_t cmd, uint32_t arg)
{
	struct ifaddrs *ifs, *i;
	if (getifaddrs(&ifs))
		return -errno;
	int64_t r = 0;
	if (cmd == 0x8912) {				/* SIOCGIFCONF */
		uint32_t ifc[2];
		if (!get(ifc, arg, 8)) {
			freeifaddrs(ifs);
			return -EFAULT;
		}
		uint32_t n = 0;
		for (i = ifs; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP))
				continue;
			if (ifc[1]) {
				if (n + 32 > ifc[0])
					break;
				uint8_t e[32] = { 0 };
				strncpy((char *)e, i->ifa_name, 15);
				sin_out(e + 16, i->ifa_addr);
				if (!put(ifc[1] + n, e, 32)) {
					r = -EFAULT;
					break;
				}
			}
			n += 32;
		}
		ifc[0] = n;
		if (r == 0 && !put(arg, ifc, 4))
			r = -EFAULT;
		freeifaddrs(ifs);
		return r;
	}
	uint8_t q[32];
	if (!get(q, arg, 32)) {
		freeifaddrs(ifs);
		return -EFAULT;
	}
	char name[17] = { 0 };
	memcpy(name, q, 16);
	if (cmd == 0x8910) {				/* SIOCGIFNAME: by index */
		uint32_t ix;
		memcpy(&ix, q + 16, 4);
		char nm[IF_NAMESIZE];
		freeifaddrs(ifs);
		if (!if_indextoname(ix, nm))
			return -ENODEV;
		memset(q, 0, 16);
		strncpy((char *)q, nm, 15);
		return put(arg, q, 32) ? 0 : -EFAULT;
	}
	struct ifaddrs *in4 = NULL, *any = NULL, *link = NULL;
	for (i = ifs; i; i = i->ifa_next) {
		if (strcmp(i->ifa_name, name))
			continue;
		any = any ? any : i;
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !in4)
			in4 = i;
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_LINK && !link)
			link = i;
	}
	if (!any) {
		freeifaddrs(ifs);
		return -ENODEV;
	}
	uint8_t *u = q + 16;
	memset(u, 0, 16);
	switch (cmd) {
	case 0x8913: {					/* SIOCGIFFLAGS */
		uint16_t f = (uint16_t)ifflags_out(any->ifa_flags);
		memcpy(u, &f, 2);
		break;
	}
	case 0x8915: case 0x8917: case 0x8919: case 0x891b: {	/* ADDR, DSTADDR, BRDADDR, NETMASK */
		if (!in4) {
			r = -EADDRNOTAVAIL;
			break;
		}
		sin_out(u, cmd == 0x8915 ? in4->ifa_addr : cmd == 0x891b ? in4->ifa_netmask : in4->ifa_dstaddr);
		break;
	}
	case 0x8921: {					/* SIOCGIFMTU */
		uint32_t mtu = 1500;
		if (link && link->ifa_data)
			mtu = ((struct if_data *)link->ifa_data)->ifi_mtu;
		memcpy(u, &mtu, 4);
		break;
	}
	case 0x8927: {					/* SIOCGIFHWADDR */
		uint16_t fam = (any->ifa_flags & IFF_LOOPBACK) ? 772 : 1;	/* ARPHRD_LOOPBACK, ARPHRD_ETHER */
		memcpy(u, &fam, 2);
		if (link) {
			struct sockaddr_dl *dl = (struct sockaddr_dl *)link->ifa_addr;
			if (dl->sdl_alen == 6)
				memcpy(u + 2, LLADDR(dl), 6);
		}
		break;
	}
	case 0x8933: {					/* SIOCGIFINDEX */
		uint32_t ix = if_nametoindex(name);
		memcpy(u, &ix, 4);
		break;
	}
	default:
		r = -ENOTTY;
	}
	freeifaddrs(ifs);
	if (r == 0 && !put(arg, q, 32))
		r = -EFAULT;
	return r;
}

static int64_t do_ioctl(int fd, uint32_t cmd, uint32_t arg, gaddr pc)
{
	switch (cmd) {
	case 0x8910: case 0x8912: case 0x8913: case 0x8915: case 0x8917:
	case 0x8919: case 0x891b: case 0x8921: case 0x8927: case 0x8933:
		return do_ifioctl(cmd, arg);
	}
	switch (cmd) {
	case 0x1268: {						/* BLKSSZGET */
		uint32_t bs;
		if (disk_bytes(fd, &bs) < 0)
			return -ENOTTY;
		int v = (int)bs;
		return put(arg, &v, 4) ? 0 : -EFAULT;
	}
	case 0x1260: {						/* BLKGETSIZE: 512-byte sectors */
		int64_t b = disk_bytes(fd, NULL);
		if (b < 0)
			return -ENOTTY;
		uint32_t v = (uint32_t)((uint64_t)b >> 9);
		return put(arg, &v, 4) ? 0 : -EFAULT;
	}
	case 0x80041272: {					/* BLKGETSIZE64 */
		int64_t b = disk_bytes(fd, NULL);
		if (b < 0)
			return -ENOTTY;
		return put(arg, &b, 8) ? 0 : -EFAULT;
	}
	case 0x5401: case 0x5402: case 0x5403: case 0x5404:	/* TCGETS ...: not a terminal */
	case 0x540F: case 0x5410: case 0x5413: case 0x5414:
		return -ENOTTY;
	case 0x541B: {						/* FIONREAD */
		int n = 0;
		/* the sound FIFO's write end: what RISC OS has queued, as Linux
		   says of a FIFO (macOS says 0 of a pipe's write end) */
		int64_t r = sound_queued(fd, &n) ? 0 : R(ioctl(fd, FIONREAD, &n));
		if (r == 0 && !put(arg, &n, 4))
			r = -EFAULT;
		return r;
	}
	case 0x5421: {						/* FIONBIO */
		int on;
		if (!get(&on, arg, 4))
			return -EFAULT;
		return R(ioctl(fd, FIONBIO, &on));
	}
	case 0x5450: return R(fcntl(fd, F_SETFD, 0));		/* FIONCLEX */
	}
	/* usbfs (include/uapi/linux/usbdevice_fs.h): type 'U', on the game
	   controllers' nodes (usbfs.c) */
	if (((cmd >> 8) & 0xff) == 'U') {
		int64_t r;
		if (usbfs_ioctl(fd, cmd, arg, &r))
			return r;
	}
	switch (cmd) {
	default: break;
	case 0x5451: return R(fcntl(fd, F_SETFD, FD_CLOEXEC));	/* FIOCLEX */
	}
	static int logged;
	if (logged++ < 5)
		rw_log("ioctl %08x at pc %08x: not built, -ENOTTY", cmd, pc);
	return -ENOTTY;
}

static int rlimit_in(int r)
{
	switch (r) {
	case 5: return RLIMIT_RSS;
	case 6: return RLIMIT_NPROC;
	case 7: return RLIMIT_NOFILE;
	case 8: return RLIMIT_MEMLOCK;
	case 9: return RLIMIT_AS;
	default: return r <= 4 ? r : -1;
	}
}

static void closed(int fd)
{
	procfs_maps_closed(fd);
	usbfs_closed(fd);
	if (fd >= 0 && fd < NPATHFDS)
		fd_memfd[fd] = 0;
	if (fd >= 0 && fd < NPATHFDS && pathfd[fd]) {
		free(pathfd[fd]);
		pathfd[fd] = NULL;
	}
	async_closed(fd);
	dir_forget(fd);
	if (fd >= 0 && fd < NFDS)
		is_epoll[fd] = false;
}

/* utimensat's times: UTIME_NOW and UTIME_OMIT have other values */
static bool times_in(gaddr g, struct timespec tv[2], bool time64)
{
	for (int i = 0; i < 2; i++) {
		if (time64) {
			int64_t w[2];
			if (!get(w, g + 16 * i, 16))
				return false;
			tv[i].tv_sec = w[0];
			tv[i].tv_nsec = w[1];
		} else if (!ts_in(g + 8 * i, &tv[i]))
			return false;
		if (tv[i].tv_nsec == (1l << 30) - 1)
			tv[i].tv_nsec = UTIME_NOW;
		else if (tv[i].tv_nsec == (1l << 30) - 2)
			tv[i].tv_nsec = UTIME_OMIT;
	}
	return true;
}

static int64_t open_path(int dirfd, const char *path, uint32_t fl)
{
	bool nofollow = (fl & L_O_NOFOLLOW) != 0;
	struct stat st;
	if (fstatat(dirfd, path, &st, nofollow ? AT_SYMLINK_NOFOLLOW : 0))
		return -errno;
	if ((fl & L_O_DIRECTORY) && !S_ISDIR(st.st_mode))
		return -ENOTDIR;
	int cloexec = (fl & L_O_CLOEXEC) ? O_CLOEXEC : 0;
	if (S_ISDIR(st.st_mode)) {
		int fd = openat(dirfd, path, O_SEARCH | cloexec | (nofollow ? O_NOFOLLOW : 0));
		if (fd >= 0)
			return fd;
	}
	/* the stand-in: the file's absolute path */
	char full[PATH_MAX], dir[PATH_MAX];
	if (path[0] == '/')
		snprintf(full, sizeof full, "%s", path);
	else {
		if (dirfd == AT_FDCWD ? !host_cwd(dir, sizeof dir) : fd_getpath(dirfd, dir) < 0)
			return -EBADF;
		snprintf(full, sizeof full, "%s/%s", dir, path);
	}
	int fd = open("/dev/null", O_RDONLY | cloexec);
	if (fd < 0)
		return -errno;
	if (fd >= NPATHFDS) {
		close(fd);
		return -EMFILE;
	}
	free(pathfd[fd]);
	pathfd[fd] = strdup(full);
	pathfd_nofollow[fd] = nofollow;
	return fd;
}

#define PATH(n, slot) const char *p##slot = path_in(a[n], slot); if (!p##slot) { r = -EFAULT; break; }
/* a change to a read-only place in the guest's tree (protected) */
#define RO(slot) if (path_ro[slot]) { r = -EROFS; break; }

void do_syscall(struct gthread *t, tarmac_user_state *s)
{
	const uint32_t *a = s->r;
	uint32_t nr = s->r[7];
	gaddr pc = s->r[15] - 4;
	int64_t r;
	struct stat st;
	struct statfs sf;
	struct timespec ts, ts2;
	struct gbuf b;
	traced_path = NULL;

	switch (nr) {
	case ARM_NR_exit:
		thread_exit(t, I(0));
	case ARM_NR_exit_group:
		exit_profile_write(t->cpu);
		if (opt.stats) {
			uint64_t fast, slow;
			swi_stats(&fast, &slow);
			rw_log("SWIs: %llu in the run, %llu through an exit", (unsigned long long)fast,
			       (unsigned long long)slow);
			extern uint64_t block_faults;
			rw_log("flat-map faults: %llu", (unsigned long long)block_faults);
			rw_log("guest: %llu instructions in %.3f s of running: %.0f MIPS", (unsigned long long)guest_insns,
			       guest_run_ns / 1e9, guest_run_ns ? guest_insns / (guest_run_ns / 1e3) : 0.0);
			extern void mem_fault_report(void);
			mem_fault_report();
		}
		host_exit_group(I(0));
	case ARM_NR_clone:
		r = thread_clone(t, s, a[0], a[1], a[2], a[3], a[4]);
		break;
	case ARM_NR_getpid: r = getpid(); break;
	case ARM_NR_getppid: r = getppid(); break;
	case ARM_NR_gettid: r = t->tid; break;
	case ARM_NR_set_tid_address:
		t->clear_child_tid = a[0];
		r = t->tid;
		break;
	case ARM_NR_set_robust_list: r = 0; break;
	case ARM_NR_getuid32: r = getuid(); break;
	case ARM_NR_geteuid32: r = geteuid(); break;
	case ARM_NR_getgid32: r = getgid(); break;
	case ARM_NR_getegid32: r = getegid(); break;
	case ARM_NR_getgroups32: {
		gid_t g[64];
		int n = getgroups(64, g);
		if (n < 0) {
			r = -errno;
			break;
		}
		if (a[0]) {
			if ((int)a[0] < n) {
				r = -EINVAL;
				break;
			}
			uint32_t g32[64];
			for (int i = 0; i < n; i++)
				g32[i] = g[i];
			if (!put(a[1], g32, (uint32_t)n * 4)) {
				r = -EFAULT;
				break;
			}
		}
		r = n;
		break;
	}
	case ARM_NR_getpgid: r = R(getpgid(I(0))); break;
	case ARM_NR_setpgid: r = R(setpgid(I(0), I(1))); break;
	case ARM_NR_getsid: r = R(getsid(I(0))); break;
	case ARM_NR_setsid: r = R(setsid()); break;
	case ARM_NR_umask: r = umask((mode_t)U(0)); break;
	case ARM_NR_prctl: r = do_prctl(t, a); break;
	case ARM_NR_seccomp:
		r = a[0] == 1 && a[1] == 0 ? seccomp_install(t, a[2]) : -EINVAL;
		break;
	case ARM_NR_ptrace: r = -EPERM; break;
	case ARM_NR_uname: {
		/* Linux's struct utsname: six 65-byte fields */
		char u[6][65];
		memset(u, 0, sizeof u);
		struct utsname h;
		uname(&h);
		strcpy(u[0], "Linux");
		snprintf(u[1], 65, "%s", h.nodename);
		strcpy(u[2], "6.1.0-romac");
		strcpy(u[3], "#1 SMP");
		strcpy(u[4], "armv8l");
		strcpy(u[5], "(none)");
		r = put(a[0], u, sizeof u) ? 0 : -EFAULT;
		break;
	}
	case ARM_NR_sched_yield: sched_yield(); r = 0; break;
	case ARM_NR_sched_getaffinity: {
		int n = 1;
		size_t len = sizeof n;
		sysctlbyname("hw.ncpu", &n, &len, NULL, 0);
		uint8_t mask[128];
		memset(mask, 0, sizeof mask);
		for (int i = 0; i < n && i < 1024; i++)
			mask[i / 8] |= (uint8_t)(1 << (i % 8));
		uint32_t sz = a[1] < sizeof mask ? a[1] : (uint32_t)sizeof mask;
		r = put(a[2], mask, sz) ? (int64_t)sz : -EFAULT;
		break;
	}
	case ARM_NR_sched_setaffinity: r = 0; break;
	case ARM_NR_getpriority: errno = 0; r = getpriority(I(0), (id_t)I(1)); r = errno ? -errno : 20 - r; break;
	case ARM_NR_setpriority: r = R(setpriority(I(0), (id_t)I(1), I(2))); break;
	case ARM_NR_prlimit64:
	case ARM_NR_ugetrlimit: {
		bool p64 = nr == ARM_NR_prlimit64;
		int res = rlimit_in(p64 ? I(1) : I(0));
		if (p64 && I(0) && I(0) != getpid()) {
			r = -ESRCH;
			break;
		}
		struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
		if (res >= 0 && getrlimit(res, &rl)) {
			r = -errno;
			break;
		}
		r = 0;
		gaddr out = p64 ? a[3] : a[1];
		if (out) {
			if (p64) {
				uint64_t l[2] = { rl.rlim_cur == RLIM_INFINITY ? ~0ull : rl.rlim_cur,
						  rl.rlim_max == RLIM_INFINITY ? ~0ull : rl.rlim_max };
				r = put(out, l, 16) ? 0 : -EFAULT;
			} else {
				uint32_t l[2];
				l[0] = rl.rlim_cur > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)rl.rlim_cur;
				l[1] = rl.rlim_max > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)rl.rlim_max;
				r = put(out, l, 8) ? 0 : -EFAULT;
			}
		}
		break;
	}
	case ARM_NR_getrandom:
		if (!buf_get(&b, a[0], a[1], true)) {
			r = -EFAULT;
			break;
		}
		arc4random_buf(b.p, a[1]);
		buf_done(&b, a[1]);
		r = a[1];
		break;

	case ARM_NR_set_tls: s->tpidruro = a[0]; r = 0; break;
	case ARM_NR_get_tls: r = s->tpidruro; break;
	case ARM_NR_runway_stricthw: r = stricthw_call(a[0], a[1], a[2]); break;
	case ARM_NR_runway_sharefs: r = sharefs_call(a[0], a[1], a[2]); break;
	case ARM_NR_cacheflush: {
		extern int inval_why;
		inval_why = 1;
		if (a[1] > a[0])
			threads_invalidate_code(a[0], a[1] - a[0]);
		else
			threads_invalidate_code(0, 0xFFFFF000u);
		/* strict hardware mode: Tarmac waits for this, so code read from
		   a file's window (indirect pages) goes as well (mem_packed.c) */
		if (stricthw_on())
			mem_invalidate_views(a[1] > a[0] ? a[0] : 0, a[1] > a[0] ? a[1] - a[0] : 0xFFFFF000u);
		inval_why = 0;
		r = 0;
	}
		break;

	case ARM_NR_mmap2:
		map_calls++;
		if (!(a[3] & 0x20) && memfd_of(I(4)))	/* not MAP_ANONYMOUS */
			memfd_first_map(I(4), a[0], (uint64_t)a[5] << 12);
		r = mem_mmap(a[0], a[1], a[2], a[3], I(4), (uint64_t)mshift(I(4), (int64_t)((uint64_t)a[5] << 12)));
		break;
	case ARM_NR_munmap:
		map_calls++;
		r = mem_munmap(a[0], a[1]);
		if (r == 0)
			stricthw_unmapped(a[0], a[1]);
		break;
	case ARM_NR_mprotect: map_calls++; r = mem_mprotect(a[0], a[1], a[2]); break;
	case ARM_NR_brk: r = mem_brk(a[0]); break;
	case ARM_NR_madvise: r = 0; break;
	case ARM_NR_mremap: map_calls++; r = mem_mremap(a[0], a[1], a[2], a[3], a[4]); break;
	case ARM_NR_mincore: {
		uint32_t n = (uint32_t)(((uint64_t)a[1] + GPAGE - 1) >> GPAGE_SHIFT);
		uint8_t *v = n ? malloc(n) : NULL;
		if (n && !v)
			r = -ENOMEM;
		else if ((r = mem_mincore(a[0], a[1], v)) == 0 && n) {
			if (mem_ok(a[2], n, true))
				mem_copy_out(a[2], v, n);
			else
				r = -EFAULT;
		}
		free(v);
		break;
	}
	case ARM_NR_memfd_create: r = do_memfd_create(a[1]); break;

	case ARM_NR_rt_sigaction: r = sys_rt_sigaction(I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigprocmask: r = sys_rt_sigprocmask(t, I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigreturn:
		sys_rt_sigreturn(t, s);
		if (opt.strace)
			rw_log("[%d] rt_sigreturn() to pc %08x", t->tid, s->r[15]);
		return;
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
	case ARM_NR_read:
	case ARM_NR_pread64:
		if (!buf_get(&b, a[1], a[2], true)) {
			r = -EFAULT;
			break;
		}
		procfs_maps_read(I(0));
		r = nr == ARM_NR_read ? R(read(I(0), b.p, a[2])) : R(disc_pio(I(0), b.p, a[2], mshift(I(0), PAIR(4, 5)), false));
		buf_done(&b, r);
		break;
	case ARM_NR_write:
	case ARM_NR_pwrite64:
		if (!buf_get(&b, a[1], a[2], false)) {
			r = -EFAULT;
			break;
		}
		if (nr == ARM_NR_write && I(0) == 1 && guest_stdout(b.p, a[2]))
			r = a[2];
		else
			r = nr == ARM_NR_write ? R(write(I(0), b.p, a[2])) : R(disc_pio(I(0), b.p, a[2], mshift(I(0), PAIR(4, 5)), true));
		if (nr == ARM_NR_pwrite64 && r > 0)
			mem_file_written(I(0), mshift(I(0), PAIR(4, 5)), r);
		buf_done(&b, r);
		r = epipe(t, r, false);
		break;
	case ARM_NR_readv:
	case ARM_NR_writev: {
		struct gvec v;
		bool rd = nr == ARM_NR_readv;
		r = vec_get(&v, a[1], a[2], rd);
		if (rd)
			procfs_maps_read(I(0));
		if (r == 0)
			r = rd ? R(readv(I(0), v.v, (int)a[2])) : R(writev(I(0), v.v, (int)a[2]));
		vec_done(&v, rd ? r : -1);
		if (!rd)
			r = epipe(t, r, false);
		break;
	}
	case ARM_NR_open:
	case ARM_NR_openat: {
		bool at = nr == ARM_NR_openat;
		PATH(at ? 1 : 0, 0);
		uint32_t fl = a[at ? 2 : 1];
		if (p0[0] == '/' && (r = procfs_open(p0, fl)) >= 0)
			break;
		/* RISC OS's sound FIFO: played by Runway (mac/sound.c) */
		if (p0[0] == '/' && (r = sound_open(p0, oflags_in(fl))) != -ENOSYS)
			break;
		if (fl & L_O_PATH) {
			r = open_path(at ? DP(0, 0) : AT_FDCWD, p0, fl);
			break;
		}
		int dfd = at ? DP(0, 0) : AT_FDCWD;
		if (path_ro[0] && (fl & (L_O_ACCMODE | L_O_CREAT | L_O_TRUNC))) {
			r = -EROFS;
			break;
		}
		/* a folder opened only to read: for searching (O_SEARCH), as a
		   folder's descriptor is mostly used to look up names in it.
		   Under the home folder macOS takes about 4 us to open one to
		   read, under 1 us to search, and IXFS opens each folder on a
		   path for each lookup. getdents64 opens it again to read
		   (do_getdents64). */
		int hfl = oflags_in(fl);
		if ((fl & L_O_DIRECTORY) && !(fl & (L_O_ACCMODE | L_O_CREAT | L_O_TRUNC)))
			hfl |= O_SEARCH;
		r = opened_inside(R(openat(dfd, p0, hfl, (int)U(at ? 3 : 2))));
		break;
	}
	case ARM_NR_creat: {
		PATH(0, 0);
		RO(0);
		r = R(open(p0, O_CREAT | O_WRONLY | O_TRUNC, (int)U(1)));
		break;
	}
	case ARM_NR_close:
		closed(I(0));
		r = R(close(I(0)));
		break;
	case ARM_NR_close_range:
		for (uint32_t fd = a[0]; fd <= a[1] && fd < NFDS; fd++) {
			closed((int)fd);
			if (a[2] & 4)	/* CLOSE_RANGE_CLOEXEC */
				fcntl((int)fd, F_SETFD, FD_CLOEXEC);
			else
				close((int)fd);
		}
		r = 0;
		break;
	case ARM_NR_dup: r = R(dup(I(0))); pathfd_dup(I(0), r); break;
	case ARM_NR_dup2:
	case ARM_NR_dup3:
		if (a[0] == a[1]) {
			r = nr == ARM_NR_dup3 ? -EINVAL : (fcntl(I(0), F_GETFD) < 0 ? -EBADF : I(1));
			break;
		}
		closed(I(1));
		r = R(dup2(I(0), I(1)));
		pathfd_dup(I(0), r);
		if (r >= 0 && nr == ARM_NR_dup3)
			set_cloexec(I(1), a[2] & L_O_CLOEXEC);
		break;
	case ARM_NR_pipe:
	case ARM_NR_pipe2: {
		int p[2];
		r = R(pipe(p));
		if (r == 0) {
			uint32_t fl = nr == ARM_NR_pipe2 ? a[1] : 0;
			for (int i = 0; i < 2; i++) {
				set_cloexec(p[i], fl & L_O_CLOEXEC);
				set_nonblock(p[i], fl & L_O_NONBLOCK);
			}
			if (!put(a[0], p, 8)) {
				close(p[0]);
				close(p[1]);
				r = -EFAULT;
			}
		}
		break;
	}
	case ARM_NR_lseek:
	case ARM_NR__llseek: {
		bool ll = nr == ARM_NR__llseek;
		int64_t off = ll ? (int64_t)((uint64_t)a[1] << 32 | a[2]) : I(1);
		int whence = ll ? I(4) : I(2);
		whence = whence == 3 ? SEEK_DATA : whence == 4 ? SEEK_HOLE : whence;
		if (whence == SEEK_SET && off == 0 && I(0) >= 0 && I(0) < NFDS && dirs[I(0)]) {
			rewinddir(dirs[I(0)]->d);
			dirs[I(0)]->has_pend = false;
		}
		/* a disc device: its end is its size (macOS's lseek says 0) */
		int64_t db = whence == SEEK_END ? disk_bytes(I(0), NULL) : -1;
		struct memfd *mf = memfd_of(I(0));
		if (db >= 0)
			r = R(lseek(I(0), db + off, SEEK_SET));
		else
			r = R(lseek(I(0), whence == SEEK_SET || whence == SEEK_DATA || whence == SEEK_HOLE ? mshift(I(0), off) : off,
				    whence));
		if (mf && r >= 0)
			r = r >= mf->shift ? r - mf->shift : 0;
		if (ll && r >= 0)
			r = put(a[3], &r, 8) ? 0 : -EFAULT;
		break;
	}
	case ARM_NR_ioctl: r = do_ioctl(I(0), a[1], a[2], pc); break;
	case ARM_NR_fcntl:
	case ARM_NR_fcntl64: r = do_fcntl(I(0), a[1], a[2]); break;
	case ARM_NR_flock: r = R(flock(I(0), I(1))); break;
	case ARM_NR_fsync:
	case ARM_NR_fdatasync: r = R(fsync(I(0))); break;
	case ARM_NR_truncate:
	case ARM_NR_truncate64: {
		PATH(0, 0);
		RO(0);
		r = R(truncate(p0, nr == ARM_NR_truncate ? I(1) : PAIR(2, 3)));
		if (r == 0) {
			int tf = open(p0, O_RDONLY | O_CLOEXEC);
			if (tf >= 0) {
				mem_file_resized(tf);
				close(tf);
			}
		}
		break;
	}
	case ARM_NR_ftruncate: r = R(ftruncate(I(0), mshift(I(0), I(1)))); if (r == 0) mem_file_resized(I(0)); break;
	case ARM_NR_ftruncate64: r = R(ftruncate(I(0), mshift(I(0), PAIR(2, 3)))); if (r == 0) mem_file_resized(I(0)); break;
	case ARM_NR_fallocate: {
		/* FALLOC_FL_PUNCH_HOLE (with KEEP_SIZE): the range reads as zero
		   (written, so every mapping of the file sees it at once) */
		int mode = I(1);
		int64_t off = mshift(I(0), PAIR(2, 3)), len = PAIR(4, 5);
		if (mode == 3) {
			static const uint8_t zero[65536];
			r = 0;
			while (len > 0 && r == 0) {
				size_t n = len < (int64_t)sizeof zero ? (size_t)len : sizeof zero;
				ssize_t w = pwrite(I(0), zero, n, off);
				if (w < 0)
					r = -errno;
				off += w > 0 ? w : 0;
				len -= w > 0 ? w : (int64_t)n;
			}
		} else if (mode == 0 || mode == 1) {
			if (fstat(I(0), &st)) {
				r = -errno;
				break;
			}
			r = (mode == 0 && st.st_size < off + len) ? R(ftruncate(I(0), off + len)) : 0;
			if (r == 0)
				mem_file_resized(I(0));
		} else
			r = -EOPNOTSUPP;
		break;
	}
	case ARM_NR_getdents64: r = do_getdents64(I(0), a[1], a[2]); break;
	case ARM_NR_stat64: { PATH(0, 0); r = R(stat(p0, &st)); mac_noexec(r, &st, p0, -1); r = stat_out(r, &st, a[1]); break; }
	case ARM_NR_lstat64: { PATH(0, 0); r = R(lstat(p0, &st)); mac_noexec(r, &st, p0, -1); r = stat_out(r, &st, a[1]); break; }
	case ARM_NR_fstat64: r = R(fd_stat(I(0), &st)); mac_noexec(r, &st, pathfd_of(I(0)), I(0)); r = stat_out(r, &st, a[1]); break;
	case ARM_NR_fstatat64:
	case ARM_NR_statx: {
		bool sx = nr == ARM_NR_statx;
		uint32_t fl = a[sx ? 2 : 3];
		const char *p0 = path_in(a[1], 0);
		if (!p0) {
			r = -EFAULT;
			break;
		}
		if (!p0[0] && (fl & L_AT_EMPTY_PATH)) {
			r = R(fd_stat(I(0), &st));
			mac_noexec(r, &st, pathfd_of(I(0)), I(0));
		} else {
			int d0 = DP(0, 0);
			r = R(fstatat(d0, p0, &st, atflags(fl, false)));
			if (r >= 0 && (st.st_mode & 0111) && S_ISREG(st.st_mode)) {
				char b[MAXPATHLEN * 2];
				if (p0[0] == '/')
					mac_noexec(r, &st, p0, -1);
				else if (d0 >= 0 && fcntl(d0, F_GETPATH, b) >= 0) {
					size_t l = strlen(b);
					snprintf(b + l, sizeof b - l, "/%s", p0);
					mac_noexec(r, &st, b, -1);
				}
			}
		}
		r = sx ? statx_out(r, &st, a[4]) : stat_out(r, &st, a[2]);
		break;
	}
	case ARM_NR_statfs64: { PATH(0, 0); r = statfs_out(R(statfs(p0, &sf)), &sf, a[2], a[1], false); break; }
	case ARM_NR_fstatfs64: r = statfs_out(R(fstatfs(I(0), &sf)), &sf, a[2], a[1], true); break;
	case ARM_NR_access: { PATH(0, 0); r = R(access(p0, I(1))); break; }
	case ARM_NR_faccessat: { PATH(1, 0); r = R(faccessat(DP(0, 0), p0, I(2), 0)); break; }
	case ARM_NR_faccessat2: { PATH(1, 0); r = R(faccessat(DP(0, 0), p0, I(2), atflags(a[3], true))); break; }
	case ARM_NR_chdir: { PATH(0, 0); r = R(chdir(p0)); host_cwd_moved(); break; }
	case ARM_NR_fchdir: r = R(fchdir(I(0))); host_cwd_moved(); break;
	case ARM_NR_getcwd: {
		char cwd[PATH_MAX];
		if (!getcwd(cwd, sizeof cwd)) {
			r = -errno;
			break;
		}
		char gc[PATH_MAX];
		path_out(cwd, sizeof cwd);
		uint32_t n = (uint32_t)name_out(cwd, gc, sizeof gc) + 1;
		r = n > a[1] ? -ERANGE : put(a[0], gc, n) ? (int64_t)n : -EFAULT;
		break;
	}
	case ARM_NR_mkdir: { PATH(0, 0); RO(0); r = R(mkdir(p0, (mode_t)U(1))); break; }
	case ARM_NR_mkdirat: { PATH(1, 0); int d0 = DP(0, 0); RO(0); r = R(mkdirat(d0, p0, (mode_t)U(2))); break; }
	case ARM_NR_rmdir: { PATH(0, 0); RO(0); r = R(rmdir(p0)); break; }
	case ARM_NR_unlink: { PATH(0, 0); RO(0); r = R(unlink(p0)); break; }
	case ARM_NR_unlinkat: { PATH(1, 0); int d0 = DP(0, 0); RO(0); r = R(unlinkat(d0, p0, atflags(a[2], false))); break; }
	case ARM_NR_rename: { PATH(0, 0); PATH(1, 1); RO(0); RO(1); r = R(rename(p0, p1)); break; }
	case ARM_NR_renameat:
	case ARM_NR_renameat2: {
		PATH(1, 0);
		PATH(3, 1);
		int d0 = DP(0, 0), d1 = DP(2, 1);
		RO(0);
		RO(1);
		uint32_t fl = nr == ARM_NR_renameat2 ? a[4] : 0;
		unsigned hf = 0;
		if (fl & 1) hf |= RENAME_EXCL;	/* RENAME_NOREPLACE */
		if (fl & 2) hf |= RENAME_SWAP;	/* RENAME_EXCHANGE */
		r = R(renameatx_np(d0, p0, d1, p1, hf));
		break;
	}
	case ARM_NR_link: { PATH(0, 0); PATH(1, 1); RO(1); r = R(link(p0, p1)); break; }
	case ARM_NR_linkat: { PATH(1, 0); PATH(3, 1); int d0 = DP(0, 0), d1 = DP(2, 1); RO(1); r = R(linkat(d0, p0, d1, p1, atflags(a[4], false))); break; }
	case ARM_NR_symlink: { PATH(0, 0); PATH(1, 1); RO(1); r = R(symlink(p0, p1)); break; }
	case ARM_NR_symlinkat: { PATH(0, 0); PATH(2, 1); int d1 = DP(1, 1); RO(1); r = R(symlinkat(p0, d1, p1)); break; }
	case ARM_NR_readlink:
	case ARM_NR_readlinkat: {
		bool at = nr == ARM_NR_readlinkat;
		PATH(at ? 1 : 0, 0);
		gaddr buf = a[at ? 2 : 1];
		uint32_t size = a[at ? 3 : 2];
		char out[PATH_MAX];
		uint32_t room = size < sizeof out ? size : (uint32_t)sizeof out;
		int n = procfs_readlink(p0, out, room);
		if (n < 0 && strncmp(p0, (const char *)G(a[at ? 1 : 0]), 6) && mem_ok(a[at ? 1 : 0], 6, false)) {
			/* a /proc/self/fd/N path rewritten: its file's path */
			char pb[PATHMAX];
			mem_copy_str(pb, a[at ? 1 : 0], PATHMAX);
			if (!strncmp(pb, "/proc/", 6)) {
				n = (int)strlen(p0);
				if ((uint32_t)n > room)
					n = (int)room;
				memcpy(out, p0, (size_t)n);
			}
		}
		if (n < 0)
			n = (int)R(readlinkat(at ? DP(0, 0) : AT_FDCWD, p0, out, room));
		if (n >= 0) {
			char t[PATH_MAX + 1], g2[PATH_MAX + 1];
			memcpy(t, out, (size_t)n);
			t[n] = 0;
			path_out(t, sizeof t);
			n = (int)name_out(t, g2, sizeof g2);
			if ((uint32_t)n > room)
				n = (int)room;
			memcpy(out, g2, (size_t)n);
		}
		r = n < 0 ? n : put(buf, out, (uint32_t)n) ? n : -EFAULT;
		break;
	}
	case ARM_NR_chmod: { PATH(0, 0); RO(0); r = R(chmod(p0, (mode_t)U(1))); break; }
	case ARM_NR_fchmod: r = R(fchmod(I(0), (mode_t)U(1))); break;
	case ARM_NR_fchmodat: { PATH(1, 0); int d0 = DP(0, 0); RO(0); r = R(fchmodat(d0, p0, (mode_t)U(2), 0)); break; }
	case ARM_NR_chown32: { PATH(0, 0); RO(0); r = R(chown(p0, U(1), U(2))); break; }
	case ARM_NR_lchown32: { PATH(0, 0); RO(0); r = R(lchown(p0, U(1), U(2))); break; }
	case ARM_NR_fchown32: r = R(fchown(I(0), U(1), U(2))); break;
	case ARM_NR_fchownat: { PATH(1, 0); int d0 = DP(0, 0); RO(0); r = R(fchownat(d0, p0, U(2), U(3), atflags(a[4], false))); break; }
	case ARM_NR_mknodat: { PATH(1, 0); int d0 = DP(0, 0); RO(0); r = R(mknodat(d0, p0, (mode_t)U(2), (dev_t)U(3))); break; }
	case ARM_NR_utimensat:
	case ARM_NR_utimensat_time64: {
		struct timespec tv[2];
		if (a[2] && !times_in(a[2], tv, nr == ARM_NR_utimensat_time64)) {
			r = -EFAULT;
			break;
		}
		if (!a[1])	/* Linux: the descriptor itself */
			r = R(futimens(I(0), a[2] ? tv : NULL));
		else {
			PATH(1, 0);
			int d0 = DP(0, 0);
			RO(0);
			r = R(utimensat(d0, p0, a[2] ? tv : NULL, atflags(a[3], false)));
		}
		break;
	}
	case ARM_NR_sync: sync(); r = 0; break;

	/* extended attributes */
	case ARM_NR_setxattr:
	case ARM_NR_lsetxattr:
	case ARM_NR_fsetxattr: {
		bool f = nr == ARM_NR_fsetxattr;
		const char *p0 = f ? "" : path_in(a[0], 0), *p1 = str_in(a[1], 1);
		if (!f && path_ro[0]) {
			r = -EROFS;
			break;
		}
		if (!p0 || !p1 || !buf_get(&b, a[2], a[3], false)) {
			r = -EFAULT;
			break;
		}
		int fl = ((a[4] & 1) ? XATTR_CREATE : 0) | ((a[4] & 2) ? XATTR_REPLACE : 0) |
			 (nr == ARM_NR_lsetxattr ? XATTR_NOFOLLOW : 0);
		r = f ? R(fsetxattr(I(0), p1, b.p, a[3], 0, fl)) : R(setxattr(p0, p1, b.p, a[3], 0, fl));
		buf_done(&b, 0);
		break;
	}
	case ARM_NR_getxattr:
	case ARM_NR_lgetxattr:
	case ARM_NR_fgetxattr: {
		bool f = nr == ARM_NR_fgetxattr;
		const char *p0 = f ? "" : path_in(a[0], 0), *p1 = str_in(a[1], 1);
		if (!p0 || !p1 || !buf_get(&b, a[2], a[3], true)) {
			r = -EFAULT;
			break;
		}
		int fl = nr == ARM_NR_lgetxattr ? XATTR_NOFOLLOW : 0;
		void *v = a[3] ? b.p : NULL;
		r = f ? R(fgetxattr(I(0), p1, v, a[3], 0, fl)) : R(getxattr(p0, p1, v, a[3], 0, fl));
		/* macOS refuses an item it protects (a share's .TemporaryItems,
		   say) with EPERM where Linux, for a file its owner can read,
		   says it has no such attribute. IXFS, reading a file's RISC OS
		   type, takes ENODATA as "none" but not EPERM: it used the last
		   file's type, or on a first look, a stale pointer in the Filer. */
		if (r == -EPERM)
			r = -ENODATA;	/* host numbers: made Linux's on the way out */
		buf_done(&b, r);
		break;
	}
	case ARM_NR_listxattr:
	case ARM_NR_llistxattr:
	case ARM_NR_flistxattr: {
		bool f = nr == ARM_NR_flistxattr;
		const char *p0 = f ? "" : path_in(a[0], 0);
		if (!p0 || !buf_get(&b, a[1], a[2], true)) {
			r = -EFAULT;
			break;
		}
		int fl = nr == ARM_NR_llistxattr ? XATTR_NOFOLLOW : 0;
		char *v = a[2] ? b.p : NULL;
		r = f ? R(flistxattr(I(0), v, a[2], fl)) : R(listxattr(p0, v, a[2], fl));
		buf_done(&b, r);
		break;
	}
	case ARM_NR_removexattr:
	case ARM_NR_lremovexattr:
	case ARM_NR_fremovexattr: {
		bool f = nr == ARM_NR_fremovexattr;
		const char *p0 = f ? "" : path_in(a[0], 0), *p1 = str_in(a[1], 1);
		if (!p0 || !p1) {
			r = -EFAULT;
			break;
		}
		int fl = nr == ARM_NR_lremovexattr ? XATTR_NOFOLLOW : 0;
		if (!f && path_ro[0]) {
			r = -EROFS;
			break;
		}
		r = f ? R(fremovexattr(I(0), p1, fl)) : R(removexattr(p0, p1, fl));
		break;
	}

	/* sockets */
	case ARM_NR_socket:
	case ARM_NR_socketpair: {
		int type = I(1) & 0xf;
		int fl = I(1);
		/* a Unix seqpacket socket (macOS has none): one end of a datagram
		   pair, which keeps messages whole; connecting it to an abstract
		   name Runway serves gives that the other end */
		bool seqp = I(0) == AF_UNIX && type == 5;
		if (seqp)
			type = SOCK_DGRAM;
		if (nr == ARM_NR_socket && seqp) {
			int sv[2];
			r = R(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
			if (r == 0) {
				r = sv[0];
				seqpeer_set(sv[0], sv[1]);
				fcntl(sv[1], F_SETFD, FD_CLOEXEC);
				set_cloexec(sv[0], fl & L_SOCK_CLOEXEC);
				set_nonblock(sv[0], fl & L_SOCK_NONBLOCK);
			}
		} else if (nr == ARM_NR_socket) {
			r = R(socket(domain_in(I(0)), type, I(2)));
			if (r >= 0)
				icmp_set((int)r, I(0) == AF_INET && type == SOCK_DGRAM && I(2) == IPPROTO_ICMP);
			if (r >= 0) {
				set_cloexec((int)r, fl & L_SOCK_CLOEXEC);
				set_nonblock((int)r, fl & L_SOCK_NONBLOCK);
				int one = 1;
				setsockopt((int)r, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
			}
		} else {
			int sv[2];
			r = R(socketpair(domain_in(I(0)), type, I(2), sv));
			if (r == 0) {
				for (int i = 0; i < 2; i++) {
					set_cloexec(sv[i], fl & L_SOCK_CLOEXEC);
					set_nonblock(sv[i], fl & L_SOCK_NONBLOCK);
				}
				if (!put(a[3], sv, 8))
					r = -EFAULT;
			}
		}
		break;
	}
	case ARM_NR_bind:
	case ARM_NR_connect: {
		struct sockaddr_storage sa;
		socklen_t sl;
		r = sa_in(a[1], a[2], &sa, &sl);
		/* an abstract name (Linux's: sun_path starts with a zero byte):
		   Runway's own services, for a seqpacket socket */
		if (r == 0 && nr == ARM_NR_connect && sa.ss_family == AF_UNIX && sl > 3 &&
		    ((struct sockaddr_un *)&sa)->sun_path[0] == 0) {
			/* RISC3D's helper (mac/risc3d.c), on a stream socket */
			if (risc3d_connect(I(0), ((struct sockaddr_un *)&sa)->sun_path + 1, sl - 3, &r))
				break;
			int peer = seqpeer_take(I(0));
			if (peer >= 0 && media_connect(((struct sockaddr_un *)&sa)->sun_path + 1, sl - 3, peer))
				r = 0;
			else {
				if (peer >= 0)
					close(peer);
				r = -ECONNREFUSED;
			}
			break;
		}
		if (r == 0)
			r = nr == ARM_NR_bind ? bind_guest(I(0), (struct sockaddr *)&sa, sl)
					      : R(connect(I(0), (struct sockaddr *)&sa, sl));
		break;
	}
	case ARM_NR_listen: r = R(listen(I(0), I(1))); break;
	case ARM_NR_accept:
	case ARM_NR_accept4: {
		struct sockaddr_storage sa;
		socklen_t sl = sizeof sa;
		r = R(accept(I(0), a[1] ? (struct sockaddr *)&sa : NULL, a[1] ? &sl : NULL));
		if (r >= 0) {
			uint32_t fl = nr == ARM_NR_accept4 ? a[3] : 0;
			set_cloexec((int)r, fl & L_SOCK_CLOEXEC);
			set_nonblock((int)r, fl & L_SOCK_NONBLOCK);
			if (a[1])
				sa_out(&sa, sl, a[1], a[2]);
		}
		break;
	}
	case ARM_NR_getsockname:
	case ARM_NR_getpeername: {
		struct sockaddr_storage sa;
		socklen_t sl = sizeof sa;
		r = nr == ARM_NR_getsockname ? R(getsockname(I(0), (struct sockaddr *)&sa, &sl))
					     : R(getpeername(I(0), (struct sockaddr *)&sa, &sl));
		if (r == 0)
			sa_out(&sa, sl, a[1], a[2]);
		break;
	}
	case ARM_NR_send:
	case ARM_NR_sendto: {
		if (!buf_get(&b, a[1], a[2], false)) {
			r = -EFAULT;
			break;
		}
		struct sockaddr_storage sa;
		socklen_t sl = 0;
		r = 0;
		if (nr == ARM_NR_sendto && a[4])
			r = sa_in(a[4], a[5], &sa, &sl);
		if (r == 0) {
			struct iovec io = { b.p, a[2] };
			struct msghdr h = { sl ? &sa : NULL, sl, &io, 1, NULL, 0, 0 };
			r = send_bcast(I(0), &h, msgflags_in(a[3]));
		}
		buf_done(&b, 0);
		r = epipe(t, r, a[3] & L_MSG_NOSIGNAL);
		break;
	}
	case ARM_NR_recv:
	case ARM_NR_recvfrom: {
		if (!buf_get(&b, a[1], a[2], true)) {
			r = -EFAULT;
			break;
		}
		struct sockaddr_storage sa;
		socklen_t sl = sizeof sa;
		bool from = nr == ARM_NR_recvfrom && a[4];
		if (icmp_is(I(0))) {
			uint8_t *tmp = malloc(a[2] + 64u);
			do {
				sl = sizeof sa;
				r = R(recvfrom(I(0), tmp, a[2] + 64u, msgflags_in(a[3]), from ? (struct sockaddr *)&sa : NULL,
					       from ? &sl : NULL));
				if (r >= 0)
					r = icmp_strip(tmp, r);
			} while (r >= 0 && !icmp_mine(I(0), tmp, r));
			if (r >= 0) {
				if (r > a[2])
					r = a[2];
				memcpy(b.p, tmp, (size_t)r);
			}
			free(tmp);
		} else
			r = R(recvfrom(I(0), b.p, a[2], msgflags_in(a[3]), from ? (struct sockaddr *)&sa : NULL,
				       from ? &sl : NULL));
		buf_done(&b, r);
		if (r >= 0 && from)
			sa_out(&sa, sl, a[4], a[5]);
		break;
	}
	case ARM_NR_sendmsg: r = epipe(t, do_sendmsg(t, I(0), a[1], a[2]), a[2] & L_MSG_NOSIGNAL); break;
	case ARM_NR_recvmsg: r = do_recvmsg(I(0), a[1], a[2]); break;
	case ARM_NR_shutdown: r = R(shutdown(I(0), I(1))); break;
	case ARM_NR_setsockopt: {
		int level = I(1), name = I(2);
		if (!sockopt_in(&level, &name)) {
			r = -ENOPROTOOPT;
			break;
		}
		if (!buf_get(&b, a[3], a[4], false)) {
			r = -EFAULT;
			break;
		}
		r = R(setsockopt(I(0), level, name, b.p, a[4]));
		buf_done(&b, 0);
		break;
	}
	case ARM_NR_getsockopt: {
		int level = I(1), name = I(2);
		uint32_t len;
		if (!sockopt_in(&level, &name)) {
			r = -ENOPROTOOPT;
			break;
		}
		if (!get(&len, a[4], 4) || !buf_get(&b, a[3], len, true)) {
			r = -EFAULT;
			break;
		}
		socklen_t hl = len;
		r = R(getsockopt(I(0), level, name, b.p, &hl));
		if (r == 0 && level == SOL_SOCKET && name == SO_ERROR && hl == 4) {
			int e;
			memcpy(&e, b.p, 4);
			e = linux_errno(e);
			memcpy(b.p, &e, 4);
		}
		buf_done(&b, r == 0 ? hl : 0);
		len = hl;
		if (r == 0)
			put(a[4], &len, 4);
		break;
	}

	/* events */
	case ARM_NR_epoll_create: r = a[0] ? epoll_create(0) : -EINVAL; break;
	case ARM_NR_epoll_create1: r = epoll_create(a[0]); break;
	case ARM_NR_epoll_ctl: r = epoll_ctl(I(0), I(1), I(2), a[3]); break;
	case ARM_NR_epoll_wait:
	case ARM_NR_epoll_pwait: {
		if (I(2) <= 0) {
			r = -EINVAL;
			break;
		}
		if (!mem_ok(a[1], a[2] * 16u, true)) {
			r = -EFAULT;
			break;
		}
		bool masked = nr == ARM_NR_epoll_pwait && a[4];
		if (masked && (a[5] != 8 || !sig_temp_mask(t, a[4]))) {
			r = a[5] != 8 ? -EINVAL : -EFAULT;
			break;
		}
		r = blocking_epoll_pwait(t, I(0), (void *)(uintptr_t)a[1], I(2), I(3));
		if (masked && r != -EINTR)
			sig_restore_temp_mask(t);
		break;
	}
	case ARM_NR_poll:
		if (I(2) >= 0) {
			ts.tv_sec = I(2) / 1000;
			ts.tv_nsec = (I(2) % 1000) * 1000000L;
		}
		r = blocking_ppoll(t, (void *)(uintptr_t)a[0], a[1], I(2) >= 0 ? &ts : NULL);
		break;
	case ARM_NR_ppoll:
	case ARM_NR_ppoll_time64: {
		struct timespec *tp = NULL;
		if (a[2]) {
			if (nr == ARM_NR_ppoll) {
				if (!ts_in(a[2], &ts)) {
					r = -EFAULT;
					break;
				}
			} else {
				int64_t w[2];
				if (!get(w, a[2], 16)) {
					r = -EFAULT;
					break;
				}
				ts.tv_sec = w[0];
				ts.tv_nsec = w[1];
			}
			tp = &ts;
		}
		if (a[3] && (a[4] != 8 || !sig_temp_mask(t, a[3]))) {
			r = a[4] != 8 ? -EINVAL : -EFAULT;
			break;
		}
		r = blocking_ppoll(t, (void *)(uintptr_t)a[0], a[1], tp);
		if (a[3] && r != -EINTR)
			sig_restore_temp_mask(t);
		break;
	}

	/* time */
	case ARM_NR_clock_gettime:
	case ARM_NR_clock_getres:
		r = nr == ARM_NR_clock_gettime ? R(clock_gettime(clock_in(I(0)), &ts)) : R(clock_getres(clock_in(I(0)), &ts));
		if (r == 0 && a[1] && !ts_out(a[1], &ts))
			r = -EFAULT;
		break;
	case ARM_NR_clock_gettime64:
	case ARM_NR_clock_getres_time64:
		r = nr == ARM_NR_clock_gettime64 ? R(clock_gettime(clock_in(I(0)), &ts))
						 : R(clock_getres(clock_in(I(0)), &ts));
		if (r == 0 && a[1]) {
			int64_t w[2] = { ts.tv_sec, ts.tv_nsec };
			if (!put(a[1], w, 16))
				r = -EFAULT;
		}
		break;
	case ARM_NR_gettimeofday:
		clock_gettime(CLOCK_REALTIME, &ts);
		r = 0;
		if (a[0]) {
			struct tv32 tv = { (int32_t)ts.tv_sec, (int32_t)(ts.tv_nsec / 1000) };
			if (!put(a[0], &tv, 8))
				r = -EFAULT;
		}
		if (a[1]) {
			uint32_t z[2] = { 0, 0 };
			put(a[1], z, 8);
		}
		break;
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
		r = sleep_for(t, clock_in(I(0)), I(1), &ts, &ts2);
		if (r == -EINTR && a[3])
			ts_out(a[3], &ts2);
		break;
	case ARM_NR_clock_nanosleep_time64: {
		int64_t w[2];
		if (!get(w, a[2], 16)) {
			r = -EFAULT;
			break;
		}
		ts.tv_sec = w[0];
		ts.tv_nsec = w[1];
		r = sleep_for(t, clock_in(I(0)), I(1), &ts, &ts2);
		if (r == -EINTR && a[3]) {
			int64_t o[2] = { ts2.tv_sec, ts2.tv_nsec };
			put(a[3], o, 16);
		}
		break;
	}

	case ARM_NR_futex_time64:
	case ARM_NR_futex: {
		uint32_t op = a[1] & 127;
		bool realtime = (a[1] & 256) != 0;	/* FUTEX_CLOCK_REALTIME */
		switch (op) {
		case 0:		/* FUTEX_WAIT */
		case 9: {	/* FUTEX_WAIT_BITSET */
			struct timespec *tp = NULL;
			if (a[3]) {
				if (nr == ARM_NR_futex) {
					if (!ts_in(a[3], &ts)) {
						r = -EFAULT;
						goto done;
					}
				} else {
					int64_t w[2];
					if (!get(w, a[3], 16)) {
						r = -EFAULT;
						goto done;
					}
					ts.tv_sec = w[0];
					ts.tv_nsec = w[1];
				}
				tp = &ts;
			}
			uint32_t bits = op == 9 ? a[5] : ~0u;
			if (!bits) {
				r = -EINVAL;
				break;
			}
			r = futex_wait(t, a[0], a[2], tp, bits, op == 9,
				       realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC);
			break;
		}
		case 1:		/* FUTEX_WAKE */
			r = futex_wake(a[0], a[2], ~0u);
			break;
		case 10:	/* FUTEX_WAKE_BITSET */
			r = a[5] ? futex_wake(a[0], a[2], a[5]) : -EINVAL;
			break;
		default:
			rw_log("futex op %u: not built, -ENOSYS", op);
			r = -ENOSYS;
		}
		break;
	}

	default:
		r = not_built(nr, pc);
		break;
	}
done:
	if (nr == ARM_NR_write || nr == ARM_NR_writev || nr == ARM_NR_send || nr == ARM_NR_sendto || nr == ARM_NR_sendmsg)
		r = send_connecting((int)a[0], r);
	/* Linux signals an O_ASYNC socket that it can be written to after a
	   write found no room, and when a connect in progress ends */
	if ((r == -EAGAIN && (nr == ARM_NR_write || nr == ARM_NR_writev || nr == ARM_NR_send || nr == ARM_NR_sendto ||
			      nr == ARM_NR_sendmsg)) ||
	    (r == -EINPROGRESS && nr == ARM_NR_connect))
		async_note_full((int)a[0]);
	if (r < 0 && r >= -4095)
		r = -linux_errno((int)-r);
	if (opt.strace)
		rw_log("[%d] %s(%x, %x, %x, %x, %x, %x) = %lld%s%s", t->tid, nr_name(nr), a[0], a[1], a[2], a[3], a[4],
		       a[5], (long long)r, traced_path ? "  " : "", traced_path ? traced_path : "");
	s->r[0] = (uint32_t)r;
}
