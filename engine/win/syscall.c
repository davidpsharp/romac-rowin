/*
 * syscall.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's Linux system calls on Windows (RoWin): the 32-bit ARM EABI
 * (man 2 syscall: SVC #0, the number in R7, arguments in R0-R6, the result
 * in R0), with the layouts and constants of Linux's UAPI headers for
 * arch/arm, done with Win32.
 *
 * Windows has no one numbering for files, pipes and sockets, so the guest's
 * descriptors are Runway's own: a table of objects (a console, a file, a
 * directory, a memfd, a pipe end, an epoll set), shared by dup as Linux
 * shares an open file description (the offset with it). Paths are the
 * guest's, under a root folder (RUNWAY_ROOT, else the folder RoWin started
 * in): guest /tmp/x is ROOT\tmp\x.
 *
 * memfds are paging-file sections reserved large (MEMFD_RESERVE) and
 * committed as ftruncate grows them, since a section's size is fixed when
 * it is made; the whole section is mapped once, and that view is the window
 * mem_packed.c's indirect pages point into. The file starts MEMFD_PAD into
 * its section, so that RISC OS's application space (the task's memfd from
 * offset 0 at &8000) meets the section on 64 KB boundaries, as Windows maps
 * views: mem_packed.c maps those 64 KB steps of it straight into the guest's
 * memory (win_fd_section).
 *
 * Stage 1 of the plan (boot to *): the calls the boot and BASIC make, and
 * the file calls IXFS needs; sockets, xattrs (file types use ,xxx) and the
 * I/O thread come later.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#include "sharefs.h"
#include "host.h"
#include "win.h"
#include "usbfs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wctype.h>

#define ARM_UNISTD_NAMES
#include "arm_unistd.h"

/* ---- results ---- */

/* Linux's errno for a host (MinGW) one: the same up to ERANGE (34) */
bool win_show_hidden;	/* Show Hidden Windows Files (win/kvm.c's setting) */
static int linux_errno(int e)
{
	if (e <= 34)
		return e;
	switch (e) {
	case EDEADLK: return 35;
	case ENAMETOOLONG: return 36;
	case ENOLCK: return 37;
	case ENOSYS: return 38;
	case ENOTEMPTY: return 39;
	case EILSEQ: return 84;
	case ELOOP: return 40;
	case ENODATA: return 61;
	case ETIME: return 62;
	case EOVERFLOW: return 75;
	case ENOTSOCK: return 88;
	case EMSGSIZE: return 90;
	case EPROTOTYPE: return 91;
	case ENOPROTOOPT: return 92;
	case EPROTONOSUPPORT: return 93;
	case ENOTSUP: return 95;
	case EOPNOTSUPP: return 95;
	case EAFNOSUPPORT: return 97;
	case EADDRINUSE: return 98;
	case EADDRNOTAVAIL: return 99;
	case ENETDOWN: return 100;
	case ENETUNREACH: return 101;
	case ECONNABORTED: return 103;
	case ECONNRESET: return 104;
	case ENOBUFS: return 105;
	case EISCONN: return 106;
	case ENOTCONN: return 107;
	case ETIMEDOUT: return 110;
	case ECONNREFUSED: return 111;
	case EHOSTUNREACH: return 113;
	case EALREADY: return 114;
	case EINPROGRESS: return 115;
	case ECANCELED: return 125;
	default: return 5;	/* EIO */
	}
}

/* the errno for a Win32 error */
static int werr(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
	case ERROR_INVALID_NAME:
	case ERROR_BAD_PATHNAME:
	case ERROR_INVALID_DRIVE:
		return ENOENT;
	case ERROR_ACCESS_DENIED: return EACCES;
	case ERROR_INVALID_HANDLE: return EBADF;
	case ERROR_NOT_ENOUGH_MEMORY:
	case ERROR_OUTOFMEMORY:
	case ERROR_COMMITMENT_LIMIT:
		return ENOMEM;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS:
		return EEXIST;
	case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
	case ERROR_SHARING_VIOLATION:
	case ERROR_LOCK_VIOLATION:
		return EBUSY;
	case ERROR_DIRECTORY: return ENOTDIR;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
		return ENOSPC;
	case ERROR_BROKEN_PIPE:
	case ERROR_NO_DATA:
		return EPIPE;
	case ERROR_WRITE_PROTECT: return EROFS;
	case ERROR_NOT_SAME_DEVICE: return EXDEV;
	case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
	case ERROR_NEGATIVE_SEEK: return EINVAL;
	default: {
		/* in the log, once each: an error RISC OS only sees as EIO
		   ("Disc error"). 362: OneDrive isn't giving an online-only
		   file (seen on a test PC: no program could) */
		static uint8_t said[1024];
		if (e < 8192 && !(said[e >> 3] & 1 << (e & 7))) {
			said[e >> 3] |= (uint8_t)(1 << (e & 7));
			rw_log("file: Windows error %lu%s, given RISC OS as EIO", (unsigned long)e,
			       e == 362 ? " (OneDrive isn't giving an online-only file: is it paused or signed out?)"
				   : e >= 360 && e <= 400 ? " (a cloud drive's file)" : "");
		}
		return EIO;
	}
	}
}

#define I(n) ((int)(int32_t)a[n])
#define U(n) (a[n])
#define PAIR(lo, hi) ((int64_t)((uint64_t)a[hi] << 32 | a[lo]))
#define L_AT_FDCWD (-100)

/* ---- guest memory ---- */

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

void *win_reserve_block(size_t size)
{
	uint8_t *b = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!b)
		return NULL;
	DWORD old;
	if (size > (1ull << 32))
		VirtualProtect(b + (1ull << 32), size - (1ull << 32), PAGE_NOACCESS, &old);
	return b;
}

/* ---- the descriptor table ---- */

enum { K_CON = 1, K_NULL, K_FILE, K_DIR, K_MEMFD, K_PIPE, K_EPOLL, K_SEQ, K_SOUND, K_SOCK, K_MAPS };

#define L_O_ACCMODE 3
#define L_O_WRONLY 1
#define L_O_RDWR 2
#define L_O_CREAT 0x40
#define L_O_EXCL 0x80
#define L_O_TRUNC 0x200
#define L_O_APPEND 0x400
#define L_O_NONBLOCK 0x800
#define L_O_DIRECTORY 0x4000
#define L_O_NOFOLLOW 0x8000
#define L_O_LARGEFILE 0x20000
#define L_O_CLOEXEC 0x80000
#define L_O_PATH 0x200000

#define MEMFD_RESERVE (1ull << 30)	/* the most a memfd can grow to */
#define MEMFD_PAD 0x8000u		/* where a memfd starts in its section (above) */

struct dent {
	char *name;
	uint8_t type;		/* DT_DIR 4, DT_REG 8 */
	uint64_t ino;
};

struct epi {
	int fd;
	uint32_t events;
	uint64_t data;
};

/* K_SEQ: one end of an in-process SOCK_SEQPACKET pair (RoWin's own front
   end holds the other): messages kept whole, with any descriptors passed
   (SCM_RIGHTS) as the objects themselves */
struct wobj;
struct seqmsg {
	struct seqmsg *next;
	size_t len;
	struct wobj *rights[4];
	int nrights;
	uint8_t data[];
};
struct seqend {
	struct seqpair *pair;
	struct seqmsg *head, *tail;
	bool closed;		/* its owner has closed it */
	int async_fd;		/* the guest's end: its descriptor while O_ASYNC is on, else -1 */
	pthread_cond_t cv;
};
struct seqpair {
	pthread_mutex_t m;
	struct seqend e[2];	/* [0] the guest's, [1] RoWin's */
};

struct wobj {
	int refs;
	int kind;
	HANDLE h;
	char *gpath;		/* the guest's path, for directories and names */
	uint32_t oflags;	/* the open flags, for F_GETFL */
	uint64_t pos;
	pthread_mutex_t lk;
	bool zero;		/* K_NULL: reads give zeros (/dev/zero), else end of file */
	/* K_FILE on a raw disc (win/filecore.c): its sector size (else 0), size */
	uint32_t secsize;
	uint64_t disc_bytes;
	/* K_DIR: the listing, made at the first getdents64 */
	struct dent *ents;
	int nents, di;
	bool listed;
	/* K_MEMFD */
	HANDLE sec;
	uint8_t *view;			/* the file's start, pad bytes into the section's view */
	uint32_t pad;
	bool own_section;		/* made here (MEMFD_RESERVE and 64 KB), not adopted */
	bool pad_fixed;			/* written, or its view given out: the pad stays */
	bool host_view;			/* its view given to host code (win_obj_view) */
	uint64_t wgen;			/* written or resized: counted, for mem_packed.c's code identity */
	uint64_t size, committed, id;
	/* K_EPOLL */
	struct epi *epi;
	int nepi;
	/* K_SEQ */
	struct seqend *seq;
	/* K_SOCK: win/net.c's */
	void *sk;
	/* K_MAPS: /proc/self/maps, made a chunk at a time as it's read */
	char *mbuf;
	size_t mlen, moff;
	uint32_t mcursor;	/* UINT32_MAX: the end */
};

/* RISC OS from 5.31-34 on keeps its dynamic areas' memfds at 1024 up, and
   without them the desktop stays in a 640x480 mode (as in win/events.c) */
#define NFDS 4096
static struct wobj *fds[NFDS];
static bool fd_cloexec[NFDS];
static SRWLOCK fd_lock = SRWLOCK_INIT;
const char *image_path_abs;
static char cwd_g[PATH_MAX] = "/";
static char root_u8[PATH_MAX];

static struct wobj *obj_new(int kind)
{
	struct wobj *o = calloc(1, sizeof *o);
	o->refs = 1;
	o->kind = kind;
	o->h = INVALID_HANDLE_VALUE;
	pthread_mutex_init(&o->lk, NULL);
	return o;
}

static void seq_close(struct seqend *e);

static void obj_put(struct wobj *o)
{
	if (!o || __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL))
		return;
	if (o->seq)
		seq_close(o->seq);
	if (o->kind == K_SOUND)
		win_sound_close();
	if (o->kind == K_SOCK)
		net_close(o->sk);
	if (o->h != INVALID_HANDLE_VALUE && o->kind != K_CON)
		CloseHandle(o->h);
	if (o->view)
		UnmapViewOfFile(o->view - o->pad);
	if (o->sec)
		CloseHandle(o->sec);
	for (int i = 0; i < o->nents; i++)
		free(o->ents[i].name);
	free(o->ents);
	free(o->epi);
	free(o->gpath);
	free(o->mbuf);
	pthread_mutex_destroy(&o->lk);
	free(o);
}

/* fd's object with a reference taken, or NULL */
static struct wobj *obj_get(int fd)
{
	if (fd < 0 || fd >= NFDS)
		return NULL;
	AcquireSRWLockShared(&fd_lock);
	struct wobj *o = fds[fd];
	if (o)
		__atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
	ReleaseSRWLockShared(&fd_lock);
	return o;
}

/* a descriptor for o (its reference passes to the table), the lowest free
   at or above min, or -EMFILE */
static int fd_install(struct wobj *o, int min, bool cloexec)
{
	AcquireSRWLockExclusive(&fd_lock);
	int fd = min < 0 ? 0 : min;
	while (fd < NFDS && fds[fd])
		fd++;
	if (fd < NFDS) {
		fds[fd] = o;
		fd_cloexec[fd] = cloexec;
	}
	ReleaseSRWLockExclusive(&fd_lock);
	if (fd == NFDS) {
		obj_put(o);
		return -EMFILE;
	}
	return fd;
}

static int fd_close(int fd)
{
	if (fd < 0 || fd >= NFDS)
		return -EBADF;
	AcquireSRWLockExclusive(&fd_lock);
	struct wobj *o = fds[fd];
	fds[fd] = NULL;
	ReleaseSRWLockExclusive(&fd_lock);
	if (!o)
		return -EBADF;
	async_closed(fd);
	obj_put(o);
	return 0;
}

void win_fds_init(void);
void win_fds_init(void)
{
	static bool done;
	if (done)
		return;
	done = true;
	DWORD std[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
	for (int i = 0; i < 3; i++) {
		struct wobj *o = obj_new(K_CON);
		o->h = GetStdHandle(std[i]);
		o->oflags = i ? L_O_WRONLY : 0;
		o->gpath = strdup("/dev/console");
		fds[i] = o;
	}
	const char *r = rw_getenv("RUNWAY_ROOT");
	if (r && *r)
		snprintf(root_u8, sizeof root_u8, "%s", r);
	else if (!getcwd(root_u8, sizeof root_u8))
		strcpy(root_u8, ".");
	size_t n = strlen(root_u8);
	while (n > 1 && (root_u8[n - 1] == '/' || root_u8[n - 1] == '\\'))
		root_u8[--n] = 0;
	rw_log("the guest's / is %s", root_u8);
	/* /dev/bus/usb, for the game controllers (usbfs.c makes it, win/hid.c
	   fills it) */
	char ub[PATH_MAX + 16];
	snprintf(ub, sizeof ub, "%s/dev/bus/usb", root_u8);
	usbfs_dir(ub);
}

/* usbfs.c: the file a descriptor is open on (its volume and file index), so
   a game controller's node is known however it was opened */
bool win_fd_file_id(int fd, uint64_t *fdev, uint64_t *ino)
{
	struct wobj *o = obj_get(fd);
	BY_HANDLE_FILE_INFORMATION bi;
	bool ok = o && o->kind == K_FILE && o->h && GetFileInformationByHandle(o->h, &bi);
	obj_put(o);
	if (ok) {
		*fdev = bi.dwVolumeSerialNumber;
		*ino = (uint64_t)bi.nFileIndexHigh << 32 | bi.nFileIndexLow;
	}
	return ok;
}

/* ---- paths ---- */

#define PATHMAX 4096

/* base (absolute, the guest's) joined with rel, with "." and ".." worked
   out, into out; false if too long */
static bool gjoin(const char *base, const char *rel, char *out, size_t n)
{
	char tmp[PATHMAX * 2];
	if (rel[0] == '/')
		snprintf(tmp, sizeof tmp, "%s", rel);
	else
		snprintf(tmp, sizeof tmp, "%s/%s", base, rel);
	char *parts[512];
	int np = 0;
	for (char *s = strtok(tmp, "/"); s; s = strtok(NULL, "/")) {
		if (!strcmp(s, "."))
			continue;
		if (!strcmp(s, "..")) {
			if (np)
				np--;
			continue;
		}
		if (np < 512)
			parts[np++] = s;
	}
	size_t used = 0;
	out[0] = 0;
	for (int i = 0; i < np; i++) {
		size_t l = strlen(parts[i]);
		if (used + l + 2 >= n)
			return false;
		out[used++] = '/';
		memcpy(out + used, parts[i], l);
		used += l;
		out[used] = 0;
	}
	if (!np)
		strcpy(out, "/");
	return true;
}

/* ---- file names: RISC OS's characters and Windows's Unicode ----
   As RoMac's (mac/syscall.c, docs/developer/app-internals.md "File names
   beyond ASCII"): RISC OS names are bytes in RISC OS's character set
   (Latin-1, with Acorn's characters at &80-&9F); Windows's are Unicode. Going
   to Windows, a name that isn't UTF-8 of characters outside RISC OS's set has
   its top-bit bytes made Unicode by RISC OS's table (Price£List, Café,
   [arrows]); coming back, a name whose characters all have RISC OS bytes gets
   them, so RISC OS finds it by the name it used. Others (emoji, Chinese)
   pass as their UTF-8 bytes. The five characters RISC OS allows in a name
   and Windows doesn't (" < > ? |, as in Reporter's logs) are Windows's
   private-use U+F000 + the character, as other systems' file sharing gives
   them: RISC OS sees its own name, the Explorer a box or a dot. */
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

static bool not_windows(uint32_t u)	/* a character Windows has no file names with */
{
	return u == '"' || u == '<' || u == '>' || u == '?' || u == '|';
}

/* a code point as UTF-16 at o; how many units */
static int u16_put(wchar_t *o, uint32_t u)
{
	if (not_windows(u))
		u += 0xF000;
	if (u < 0x10000) {
		o[0] = (wchar_t)u;
		return 1;
	}
	u -= 0x10000;
	o[0] = (wchar_t)(0xD800 | (u >> 10));
	o[1] = (wchar_t)(0xDC00 | (u & 0x3FF));
	return 2;
}

bool win_name_in(const char *g, wchar_t *out, size_t n)
{
	bool top = false, utf8 = true, outside = false;
	for (const unsigned char *s = (const unsigned char *)g; *s;) {
		top |= *s >= 0x80;
		long u = utf8_next(&s);
		if (u < 0) {
			utf8 = false;
			break;
		}
		outside |= ro_byte((uint32_t)u) < 0;
	}
	size_t o = 0;
	if (!top || (utf8 && outside)) {	/* ASCII, or UTF-8 beyond RISC OS's set */
		for (const unsigned char *s = (const unsigned char *)g; *s;) {
			long u = utf8_next(&s);
			if (u < 0 || o + 3 > n)
				return false;
			o += (size_t)u16_put(out + o, (uint32_t)u);
		}
	} else
		for (const unsigned char *s = (const unsigned char *)g; *s; s++) {
			if (o + 2 > n)
				return false;
			out[o++] = not_windows(*s) ? 0xF000 + *s : *s < 0x80 ? *s : *s < 0xA0 ? ro_hi[*s - 0x80] : *s;
		}
	out[o] = 0;
	return true;
}

size_t win_name_out(const wchar_t *w, char *out, size_t n)
{
	size_t o = 0;
	bool ok = true;
	for (const wchar_t *p = w; *p && ok; p++) {
		uint32_t u = *p;
		if (u >= 0xD800 && u < 0xDC00 && p[1] >= 0xDC00 && p[1] < 0xE000)
			u = 0x10000 + ((u - 0xD800) << 10) + (uint32_t)(*++p - 0xDC00);
		int b = u >= 0xF000 && not_windows(u - 0xF000) ? (int)(u - 0xF000) : ro_byte(u);
		if (b < 0 || o + 1 >= n)
			ok = false;
		else
			out[o++] = (char)b;
	}
	if (ok) {
		out[o] = 0;
		return o;
	}
	int m = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
	if (m <= 0) {
		out[0] = 0;
		return 0;
	}
	return (size_t)m - 1;
}

/* ---- IXFS:$: the PC's places, as RoMac's (mac/root.c) ----
   RoWin's own guest / is its data folder (riscos\HardDisc4, opt\riscos,
   etc, tmp, ...), which RISC OS uses but a person shouldn't need to see. So
   in the app (RUNWAY_DATA set; RUNWAY_PROTECT=off for the old view), / is
   listed as the PC's useful folders only:
     Home       the user's folder (%USERPROFILE%), the same name for everyone
     Public     Windows's Public folder (%PUBLIC%), by Windows's name for it
                (RoMac's is Shared, the Mac's; David, 24 November)
     OneDrive   OneDrive, where it's set up (%OneDrive%; a work one too, as
                "OneDrive_-_NAME")
     the other cloud drives Windows knows (Dropbox, GoogleDrive, iCloudDrive,
                Box...: each provider's sync root in Explorer's
                SyncRootManager for this user, or the usual folder in Home),
                by provider; a drive showing one folder only (Google Drive's
                My Drive) opens on it, and an empty one isn't listed
   The data folder's paths still work (/riscos/HardDisc4, /opt/riscos...),
   unlisted. Hidden files there follow Show Hidden Windows Files. */
struct place { char name[64]; wchar_t path[MAX_PATH]; };
static struct place places[16];
static int nplaces = -1;

/* v: a cloud drive's folder. If all it shows is one folder (Google Drive's
   My Drive with nothing beside it), that folder, so the drive opens on the
   files, as RoMac's one_level. Gives how many things it shows (0, 1, 2+). */
static int one_level(wchar_t *v)
{
	wchar_t pat[MAX_PATH + 4], only[MAX_PATH] = L"";
	_snwprintf(pat, MAX_PATH + 4, L"%ls\\*", v);
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileW(pat, &fd);
	int k = 0;
	bool dir = false;
	if (f != INVALID_HANDLE_VALUE) {
		do {
			if (fd.cFileName[0] == L'.' || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
				continue;
			wcsncpy(only, fd.cFileName, MAX_PATH - 1);
			dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			k++;
		} while (k < 2 && FindNextFileW(f, &fd));
		FindClose(f);
	}
	if (k == 1 && dir && wcslen(v) + wcslen(only) + 2 < MAX_PATH) {
		wcscat(v, L"\\");
		wcscat(v, only);
	}
	return k;
}

/* a cloud drive as a place named NAME (made RISC OS-safe), unless its folder
   is listed already or shows nothing */
static void add_cloud(const wchar_t *name, const wchar_t *path)
{
	if (nplaces >= (int)(sizeof places / sizeof *places))
		return;
	DWORD a = GetFileAttributesW(path);
	if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
		return;
	for (int j = 0; j < nplaces; j++)
		if (!_wcsicmp(places[j].path, path))
			return;
	wchar_t v[MAX_PATH];
	wcsncpy(v, path, MAX_PATH - 1);
	v[MAX_PATH - 1] = 0;
	if (!one_level(v)) {
		rw_log("IXFS: %ls (%ls) is empty, not listed", name, path);
		return;
	}
	char nm[64];
	win_name_out(name, nm, sizeof nm);
	for (char *c = nm; *c; c++)
		if (*c == ' ' || *c == '.' || *c == ':' || *c == '$' || *c == '&' || *c == '@' || *c == '^' ||
		    *c == '%' || *c == '\\' || *c == '#' || *c == '*' || *c == '"' || *c == '|')
			*c = '_';
	if (!nm[0])
		return;
	for (int j = 0; j < nplaces; j++)	/* two of a provider: the second by its folder's name */
		if (!_stricmp(places[j].name, nm)) {
			const wchar_t *leaf = wcsrchr(path, L'\\');
			add_cloud(leaf && _wcsicmp(leaf + 1, name) ? leaf + 1 : L"", path);
			return;
		}
	struct place *pl = &places[nplaces++];
	snprintf(pl->name, sizeof pl->name, "%s", nm);
	wcscpy(pl->path, v);
	rw_log("IXFS:$.%s is %ls", pl->name, v);
}

/* Explorer's cloud providers (HKLM\...\SyncRootManager\PROVIDER!SID!ACCOUNT,
   UserSyncRoots: this user's SID = the folder), then the usual folders of
   providers that don't register (older Dropbox, iCloud for Windows) */
static void cloud_places(void)
{
	wchar_t sid[256] = L"";
	HANDLE tok;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		BYTE buf[256];
		DWORD l;
		LPWSTR s = NULL;
		if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &l) &&
		    ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &s)) {
			wcsncpy(sid, s, 255);
			LocalFree(s);
		}
		CloseHandle(tok);
	}
	HKEY k;
	if (sid[0] && !RegOpenKeyExW(HKEY_LOCAL_MACHINE,
				     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SyncRootManager", 0,
				     KEY_READ, &k)) {
		wchar_t sub[512];
		for (DWORD i = 0;; i++) {
			DWORD sl = 512;
			if (RegEnumKeyExW(k, i, sub, &sl, NULL, NULL, NULL, NULL))
				break;
			wchar_t key[600], path[MAX_PATH];
			_snwprintf(key, 600, L"%ls\\UserSyncRoots", sub);
			DWORD pl = sizeof path, ty;
			if (RegGetValueW(k, key, sid, RRF_RT_REG_SZ, &ty, path, &pl))
				continue;
			wchar_t prov[128];
			_snwprintf(prov, 128, L"%.*ls", (int)wcscspn(sub, L"!"), sub);
			if (!_wcsnicmp(prov, L"OneDrive", 8))
				continue;	/* (from %OneDrive%, above) */
			if (!_wcsicmp(prov, L"DriveFS"))
				wcscpy(prov, L"GoogleDrive");
			add_cloud(prov, path);
		}
		RegCloseKey(k);
	}
	static const wchar_t *const usual[] = { L"Dropbox", L"iCloudDrive", L"Box", L"Google Drive" };
	wchar_t home[MAX_PATH];
	DWORD hl = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
	for (size_t i = 0; hl && hl < MAX_PATH - 20 && i < sizeof usual / sizeof *usual; i++) {
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\%ls", home, usual[i]);
		add_cloud(i == 3 ? L"GoogleDrive" : usual[i], p);
	}
}

static void places_init(void)
{
	nplaces = 0;
	const char *p = rw_getenv("RUNWAY_PROTECT");
	if (!rw_getenv("RUNWAY_DATA") || (p && !strcmp(p, "off")))
		return;
	static const struct { const char *name; const wchar_t *var; } want[] = {
		{ "Home", L"USERPROFILE" }, { "Public", L"PUBLIC" }, { "OneDrive", L"OneDriveConsumer" },
		{ NULL, L"OneDriveCommercial" } };
	for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
		wchar_t v[MAX_PATH];
		DWORD l = GetEnvironmentVariableW(want[i].var, v, MAX_PATH);
		if (!l && i == 2)	/* (older Windows: only %OneDrive%) */
			l = GetEnvironmentVariableW(L"OneDrive", v, MAX_PATH);
		if (!l || l >= MAX_PATH || !(GetFileAttributesW(v) & FILE_ATTRIBUTE_DIRECTORY) ||
		    GetFileAttributesW(v) == INVALID_FILE_ATTRIBUTES)
			continue;
		bool dup = false;
		for (int j = 0; j < nplaces; j++)
			dup |= !_wcsicmp(places[j].path, v);
		if (dup)
			continue;
		struct place *pl = &places[nplaces];
		if (want[i].name)
			snprintf(pl->name, sizeof pl->name, "%s", want[i].name);
		else {	/* "C:\Users\x\OneDrive - Firm": OneDrive_-_Firm */
			const wchar_t *leaf = wcsrchr(v, L'\\');
			win_name_out(leaf ? leaf + 1 : v, pl->name, sizeof pl->name);
			for (char *c = pl->name; *c; c++)
				if (*c == ' ')
					*c = '_';
		}
		wcscpy(pl->path, v);
		rw_log("IXFS:$.%s is %ls", pl->name, v);
		nplaces++;
	}
	cloud_places();
}

/* the place a guest path is in ("/Home/..."), and the rest of it, or NULL */
static const struct place *place_of(const char *g, const char **rest)
{
	if (nplaces < 0)
		places_init();
	for (int i = 0; i < nplaces; i++) {
		size_t l = strlen(places[i].name);
		if (g[0] == '/' && !strncmp(g + 1, places[i].name, l) && (!g[l + 1] || g[l + 1] == '/')) {
			*rest = g + 1 + l;
			return &places[i];
		}
	}
	return NULL;
}

/* the host's path (UTF-16) for a guest path */
/* (RUNWAY_OPEN_SAMPLE: what's done with directory descriptors) */
uint64_t dirst_open_path, dirst_open_rd, dirst_fstat, dirst_getdents, dirst_at, dirst_miss;
static bool hpath(const char *g, wchar_t *out, size_t n)
{
	if (win_media_path(g, out, n))	/* /riscos/media/NAME: a drive (win/media.c) */
		return true;
	const char *rest;
	const struct place *pl = place_of(g, &rest);
	if (pl) {
		size_t l = wcslen(pl->path);
		if (l + 2 > n)
			return false;
		wcscpy(out, pl->path);
		if (*rest && !win_name_in(rest, out + l, n - l))
			return false;
		for (wchar_t *p = out; *p; p++)
			if (*p == L'/')
				*p = L'\\';
		return true;
	}
	int w = MultiByteToWideChar(CP_UTF8, 0, root_u8, -1, out, (int)n);	/* (the root: Windows's own name) */
	if (w <= 0)
		return false;
	if (strcmp(g, "/") && !win_name_in(g, out + w - 1, n - (size_t)(w - 1)))
		return false;
	for (wchar_t *p = out; *p; p++)
		if (*p == L'/')
			*p = L'\\';
	return true;
}

/* for win/integ.c: a guest path's Windows path */
bool win_host_path(const char *g, wchar_t *out, size_t n)
{
	return hpath(g, out, n);
}

/* the guest's path argument a[i] relative to descriptor dirfd, in out */
static __thread const char *traced_path;
static __thread char tpath[PATHMAX];
static int path_arg(gaddr g, int dirfd, char *out)
{
	char rel[PATHMAX];
	if (!g || !mem_copy_str(rel, g, sizeof rel))
		return -EFAULT;
	if (!rel[0])
		return -ENOENT;
	const char *base = cwd_g;
	struct wobj *d = NULL;
	if (rel[0] != '/' && dirfd != L_AT_FDCWD) {
		d = obj_get(dirfd);
		if (!d)
			return -EBADF;
		if (d->kind != K_DIR) {
			obj_put(d);
			return -ENOTDIR;
		}
		base = d->gpath;
		dirst_at++;
	}
	bool ok = gjoin(base, rel, out, PATHMAX);
	obj_put(d);
	/* /proc/self/fd/N (and /proc/<pid>/fd/N, /dev/fd/N): the file N is open on */
	const char *num = NULL;
	char pfx[48];
	snprintf(pfx, sizeof pfx, "/proc/%d/fd/", (int)getpid());
	if (!strncmp(out, "/proc/self/fd/", 14))
		num = out + 14;
	else if (!strncmp(out, "/dev/fd/", 8))
		num = out + 8;
	else if (!strncmp(out, pfx, strlen(pfx)))
		num = out + strlen(pfx);
	if (ok && num) {
		char *end;
		long n = strtol(num, &end, 10);
		struct wobj *o = *end == 0 || *end == '/' ? obj_get((int)n) : NULL;
		if (!o || !o->gpath || o->gpath[0] != '/') {
			obj_put(o);
			return -ENOENT;
		}
		char rest[PATHMAX];
		snprintf(rest, sizeof rest, "%s", end);
		ok = gjoin(o->gpath, rest[0] ? rest + 1 : ".", out, PATHMAX);
		obj_put(o);
	}
	snprintf(tpath, sizeof tpath, "%s", out);
	traced_path = tpath;
	return ok ? 0 : -ENAMETOOLONG;
}

/* ---- file information ---- */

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

static void ft_unix(FILETIME f, uint32_t *sec, uint32_t *nsec)
{
	uint64_t t = (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime;
	if (t < 116444736000000000ull) {
		*sec = *nsec = 0;
		return;
	}
	t -= 116444736000000000ull;
	*sec = (uint32_t)(t / 10000000);
	*nsec = (uint32_t)(t % 10000000 * 100);
}

static void stat_from_handle_info(const BY_HANDLE_FILE_INFORMATION *bi, struct arm_stat64 *s)
{
	memset(s, 0, sizeof *s);
	bool dir = (bi->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	s->st_dev = bi->dwVolumeSerialNumber;
	s->st_ino = (uint64_t)bi->nFileIndexHigh << 32 | bi->nFileIndexLow;
	s->st_ino32 = (uint32_t)s->st_ino;
	s->st_mode = dir ? 040755 : (bi->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0100444 : 0100644;
	s->st_nlink = bi->nNumberOfLinks;
	s->st_uid = s->st_gid = 1000;
	s->st_size = dir ? 4096 : (int64_t)((uint64_t)bi->nFileSizeHigh << 32 | bi->nFileSizeLow);
	s->st_blksize = 4096;
	s->st_blocks = ((uint64_t)s->st_size + 511) / 512;
	ft_unix(bi->ftLastAccessTime, &s->atime, &s->atime_nsec);
	ft_unix(bi->ftLastWriteTime, &s->mtime, &s->mtime_nsec);
	ft_unix(bi->ftLastWriteTime, &s->ctime_, &s->ctime_nsec);
}

/* an inode number for a file with none to read (FNV-1a of its path) */
static uint32_t hash_path(const char *g)
{
	uint32_t h = 2166136261u;
	for (; *g; g++)
		h = (h ^ (uint8_t)*g) * 16777619u;
	return h | 1;
}

static int stat_path(const char *g, struct arm_stat64 *s, bool nofollow)
{
	if (!strcmp(g, "/dev/null") || !strcmp(g, "/dev/zero")) {
		memset(s, 0, sizeof *s);
		s->st_mode = 020666;
		s->st_nlink = 1;
		s->st_rdev = !strcmp(g, "/dev/null") ? 0x103 : 0x105;
		return 0;
	}
	wchar_t w[PATHMAX];
	if (!hpath(g, w, PATHMAX))
		return -ENOENT;
	/* First what the folder knows (about 2 us, where a handle costs over
	   20): a name that isn't there fails here, and a folder (not a link)
	   on a drive letter is answered from it, its inode the hash of its
	   path, as getdents64 makes up folders' (IXFS stats each folder it
	   looks a name up in). A file still gets a handle, for its file
	   index and links. */
	WIN32_FILE_ATTRIBUTE_DATA ad;
	if (!GetFileAttributesExW(w, GetFileExInfoStandard, &ad)) {
		DWORD e = GetLastError();
		if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME)
			return -werr(e);
	} else if ((ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(ad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
		   iswalpha(w[0]) && w[1] == L':' && w[2] == L'\\') {
		static DWORD serial[26];
		static bool have[26];
		int d = towupper(w[0]) - L'A';
		if (d >= 0 && d < 26 && !have[d]) {
			wchar_t root[4] = { w[0], L':', L'\\', 0 };
			if (GetVolumeInformationW(root, NULL, 0, &serial[d], NULL, NULL, NULL, 0))
				have[d] = true;
		}
		if (d >= 0 && d < 26 && have[d]) {
			BY_HANDLE_FILE_INFORMATION bi = { .dwFileAttributes = ad.dwFileAttributes,
							  .ftLastAccessTime = ad.ftLastAccessTime,
							  .ftLastWriteTime = ad.ftLastWriteTime,
							  .dwVolumeSerialNumber = serial[d],
							  .nNumberOfLinks = 1 };
			stat_from_handle_info(&bi, s);
			s->st_ino = s->st_ino32 = hash_path(g);
			return 0;
		}
	}
	HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (nofollow ? FILE_FLAG_OPEN_REPARSE_POINT : 0), NULL);
	if (h == INVALID_HANDLE_VALUE) {
		/* a file Windows won't open even to look at (pagefile.sys, a
		   locked system file): what its folder knows of it, as Linux
		   would stat it */
		DWORD e = GetLastError();
		WIN32_FIND_DATAW fa;
		HANDLE fh = e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_LOCK_VIOLATION
				    ? FindFirstFileW(w, &fa) : INVALID_HANDLE_VALUE;
		if (fh != INVALID_HANDLE_VALUE) {
			FindClose(fh);
			BY_HANDLE_FILE_INFORMATION bi = { .dwFileAttributes = fa.dwFileAttributes,
							  .ftLastAccessTime = fa.ftLastAccessTime,
							  .ftLastWriteTime = fa.ftLastWriteTime,
							  .nFileSizeHigh = fa.nFileSizeHigh,
							  .nFileSizeLow = fa.nFileSizeLow,
							  .nNumberOfLinks = 1 };
			stat_from_handle_info(&bi, s);
			s->st_ino = s->st_ino32 = hash_path(g);
			return 0;
		}
		static int logged;
		if (!strncmp(g, "/riscos/media/", 14) && logged++ < 20)
			rw_log("stat %s (%ls): Windows error %lu", g, w, (unsigned long)e);
		return -werr(e);
	}
	BY_HANDLE_FILE_INFORMATION bi;
	BOOL ok = GetFileInformationByHandle(h, &bi);
	CloseHandle(h);
	if (!ok)
		return -EIO;
	stat_from_handle_info(&bi, s);
	return 0;
}

static int stat_obj(struct wobj *o, struct arm_stat64 *s)
{
	memset(s, 0, sizeof *s);
	s->st_uid = s->st_gid = 1000;
	s->st_nlink = 1;
	s->st_blksize = 4096;
	switch (o->kind) {
	case K_CON:
		s->st_mode = 020620;
		s->st_rdev = 0x8800;
		return 0;
	case K_NULL:
		s->st_mode = 020666;
		s->st_rdev = 0x103;
		return 0;
	case K_PIPE:
	case K_SOUND:
		s->st_mode = 010600;
		return 0;
	case K_SOCK:
		s->st_mode = 0140777;
		return 0;
	case K_EPOLL:
		s->st_mode = 0600;
		return 0;
	case K_MAPS:
		s->st_mode = 0100444;	/* as Linux's /proc: a file of size 0 */
		return 0;
	case K_MEMFD:
		s->st_mode = 0100777;
		s->st_dev = 0xFFFF;
		s->st_ino = s->st_ino32 = (uint32_t)o->id;
		s->st_size = (int64_t)o->size;
		s->st_blocks = (o->size + 511) / 512;
		return 0;
	default: {
		if (o->kind == K_DIR)
			dirst_fstat++;
		if (o->h == INVALID_HANDLE_VALUE && o->gpath)
			return stat_path(o->gpath, s, false);	/* (an O_PATH file Windows won't open) */
		BY_HANDLE_FILE_INFORMATION bi;
		if (!GetFileInformationByHandle(o->h, &bi))
			return -werr(GetLastError());
		stat_from_handle_info(&bi, s);
		return 0;
	}
	}
}

static int64_t stat_out(int64_t r, const struct arm_stat64 *s, gaddr g)
{
	if (r < 0)
		return r;
	return put(g, s, sizeof *s) ? 0 : -EFAULT;
}

/* ---- memfds ---- */

static int memfd_resize(struct wobj *o, uint64_t size)
{
	if (size > MEMFD_RESERVE) {
		rw_log("memfd: %llu bytes asked for, more than RoWin reserves (%llu)", (unsigned long long)size,
		       (unsigned long long)MEMFD_RESERVE);
		return -EFBIG;
	}
	pthread_mutex_lock(&o->lk);
	/* committed to the end of a 64 KB step of the section, so that any of
	   its steps mem_packed.c maps holds no reserved-only pages */
	uint64_t want = ((size + o->pad + 0xFFFF) & ~0xFFFFull) - o->pad;
	if (want > o->committed) {
		if (!VirtualAlloc(o->view + o->committed, want - o->committed, MEM_COMMIT, PAGE_READWRITE)) {
			pthread_mutex_unlock(&o->lk);
			return -ENOMEM;
		}
		o->committed = want;
	}
	if (size < o->size)
		memset(o->view + size, 0, o->size - size);	/* reads as zero if it grows again */
	o->size = size;
	o->wgen++;
	pthread_mutex_unlock(&o->lk);
	return 0;
}

static int64_t do_memfd_create(void)
{
	static uint64_t next_id = 1;
	struct wobj *o = obj_new(K_MEMFD);
	const uint64_t secsize = MEMFD_RESERVE + 0x10000;
	o->sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, (DWORD)(secsize >> 32),
				    (DWORD)secsize, NULL);
	if (o->sec)
		o->view = MapViewOfFile(o->sec, FILE_MAP_ALL_ACCESS, 0, 0, secsize);
	/* the section's first 64 KB committed: the pad and the file's first
	   32 KB (memfd_resize carries on from there) */
	if (o->view && VirtualAlloc(o->view, 0x10000, MEM_COMMIT, PAGE_READWRITE)) {
		o->view += MEMFD_PAD;
		o->pad = MEMFD_PAD;
		o->own_section = true;
		o->committed = 0x10000 - MEMFD_PAD;
	} else {
		DWORD e = GetLastError();
		obj_put(o);
		return -werr(e);
	}
	o->id = __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
	o->oflags = L_O_RDWR;
	o->gpath = strdup("/memfd");
	return (int64_t)(intptr_t)o;	/* the caller installs it */
}

/* RISC3D's shared area: a memfd another process (RoWin's player,
   win/risc3d.c) made as do_memfd_create does, reserved MEMFD_RESERVE and
   size bytes committed, its section's handle given to this process. A
   descriptor for it, or -errno (the handle closed). */
int win_memfd_adopt(void *sec, uint32_t size, bool cloexec)
{
	struct wobj *o = obj_new(K_MEMFD);
	o->sec = sec;
	o->view = MapViewOfFile(o->sec, FILE_MAP_ALL_ACCESS, 0, 0, MEMFD_RESERVE);
	if (!o->view) {
		DWORD e = GetLastError();
		obj_put(o);
		return -werr(e);
	}
	static uint64_t next_id = 0x80000000u;	/* (apart from do_memfd_create's: stat's st_ino has 32 bits) */
	o->id = __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
	o->size = size;
	o->committed = ((uint64_t)size + 0xFFFF) & ~0xFFFFull;
	o->oflags = L_O_RDWR;
	o->gpath = strdup("/memfd:risc3d");
	return fd_install(o, 0, cloexec);
}

/* ver: changes when the file's contents may have (a memfd: written or
   resized; UINT64_MAX: its memory is written by host code, so never known) */
bool win_fd_ident(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size, uint64_t *ver)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return false;
	struct arm_stat64 s;
	int r = stat_obj(o, &s);
	uint64_t v = o->kind == K_MEMFD ? (o->host_view ? UINT64_MAX : __atomic_load_n(&o->wgen, __ATOMIC_RELAXED))
					: ((uint64_t)s.mtime * 1000000000u + s.mtime_nsec) * 31 + (uint64_t)s.st_size;
	obj_put(o);
	if (r)
		return false;
	*dev = s.st_dev;
	*ino = s.st_ino;
	*size = (uint64_t)s.st_size;
	if (ver)
		*ver = v;
	return true;
}

#define NKEEP 1024
static struct wobj *kept[NKEEP];
static int nkept;

int win_fd_keep(int fd)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return 0;
	if (o->kind != K_MEMFD) {
		rw_log("RoWin: a shared mapping of a file that isn't a memfd isn't built yet (%s)", o->gpath ? o->gpath : "?");
		obj_put(o);
		return 0;
	}
	AcquireSRWLockExclusive(&fd_lock);
	int k = 1;
	while (k <= nkept && kept[k - 1])
		k++;		/* (win_fd_unkeep's, used again) */
	if (k > NKEEP)
		k = 0;
	else if (k > nkept)
		nkept = k;
	if (k)
		kept[k - 1] = o;	/* the reference stays */
	ReleaseSRWLockExclusive(&fd_lock);
	if (!k)
		obj_put(o);
	return k;
}

/* nothing else has file `keep`: no descriptor of the guest's, no message on
   its way with it, nor the window's screen */
bool win_fd_keep_only(int keep)
{
	return keep > 0 && keep <= nkept && kept[keep - 1] && __atomic_load_n(&kept[keep - 1]->refs, __ATOMIC_ACQUIRE) == 1;
}

/* file `keep` let go, with its memory; nothing of it is mapped now */
void win_fd_unkeep(int keep)
{
	AcquireSRWLockExclusive(&fd_lock);
	struct wobj *o = keep > 0 && keep <= nkept ? kept[keep - 1] : NULL;
	if (o)
		kept[keep - 1] = NULL;
	ReleaseSRWLockExclusive(&fd_lock);
	obj_put(o);
}

void *win_fd_window(int keep, uint64_t size)
{
	if (keep <= 0 || keep > nkept || !kept[keep - 1])
		return NULL;
	struct wobj *o = kept[keep - 1];
	o->pad_fixed = true;
	return size <= MEMFD_RESERVE ? o->view : NULL;
}

/* At file `keep`'s first shared mapping, its byte o at guest address o + d:
   where nothing has been written to it and its view not given out, it is
   moved in its section so that the mapping meets the section on 64 KB
   boundaries (its pad d mod 64 KB). RISC OS on Linux maps a task's memfd at
   &8000 from 0, and the shared libraries' at a 64 KB boundary from 0. */
void win_fd_align(int keep, uint32_t d)
{
	if (keep <= 0 || keep > nkept || !kept[keep - 1])
		return;
	struct wobj *o = kept[keep - 1];
	uint32_t pad = d & 0xF000;
	pthread_mutex_lock(&o->lk);
	if (o->kind == K_MEMFD && o->own_section && !o->pad_fixed && pad != o->pad) {
		uint8_t *base = o->view - o->pad;
		uint64_t want = (o->size + pad + 0xFFFF) & ~0xFFFFull;
		if (want < 0x10000)
			want = 0x10000;
		/* all zero: nothing written; committed again from the start */
		if (VirtualAlloc(base, want, MEM_COMMIT, PAGE_READWRITE)) {
			o->view = base + pad;
			o->pad = pad;
			o->committed = want - pad;
		}
	}
	o->pad_fixed = true;
	pthread_mutex_unlock(&o->lk);
}

/* the section under file `keep` (a memfd), for mem_packed.c to map views of
   it into the guest's memory: the file's byte o is at the section's o + pad,
   and the section is secsize bytes */
bool win_fd_section(int keep, void **sec, uint32_t *pad, uint64_t *secsize)
{
	if (keep <= 0 || keep > nkept || !kept[keep - 1])
		return false;
	struct wobj *o = kept[keep - 1];
	*sec = o->sec;
	*pad = o->pad;
	*secsize = MEMFD_RESERVE + (o->own_section ? 0x10000 : 0);
	return true;
}

void win_fd_name(int fd, char *name, size_t n)
{
	struct wobj *o = obj_get(fd);
	snprintf(name, n, "%s", o && o->gpath ? o->gpath : "");
	obj_put(o);
}

/* a raw disc takes only whole, aligned sectors (as RoMac's disc_pio):
   others go through an aligned buffer, read, changed and written back */
static ssize_t disc_pio(struct wobj *o, void *buf, size_t n, uint64_t off, bool wr)
{
	uint64_t ss = o->secsize, start = off / ss * ss, end;
	if (off >= o->disc_bytes)
		return 0;
	if (n > o->disc_bytes - off)
		n = (size_t)(o->disc_bytes - off);
	if (n > 0x1000000)
		n = 0x1000000;	/* (16 MB at a time) */
	end = (off + n + ss - 1) / ss * ss;
	size_t len = (size_t)(end - start);
	uint8_t *a = VirtualAlloc(NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!a)
		return -ENOMEM;
	ssize_t r = (ssize_t)n;
	DWORD got = 0;
	OVERLAPPED ov = { .Offset = (DWORD)start, .OffsetHigh = (DWORD)(start >> 32) };
	bool whole = !wr || (start == off && end == off + n);
	if (!whole || !wr) {
		if (!ReadFile(o->h, a, (DWORD)len, &got, &ov) || got != len)
			r = -werr(GetLastError() ? GetLastError() : ERROR_READ_FAULT);
	}
	if (r >= 0 && !wr)
		memcpy(buf, a + (off - start), n);
	else if (r >= 0) {
		memcpy(a + (off - start), buf, n);
		OVERLAPPED ow = { .Offset = (DWORD)start, .OffsetHigh = (DWORD)(start >> 32) };
		if (!WriteFile(o->h, a, (DWORD)len, &got, &ow) || got != len)
			r = -werr(GetLastError() ? GetLastError() : ERROR_WRITE_FAULT);
	}
	VirtualFree(a, 0, MEM_RELEASE);
	return r;
}

/* read at an offset; memfds from their view */
static uint64_t obj_size(struct wobj *o);
static ssize_t obj_pread(struct wobj *o, void *buf, size_t n, uint64_t off)
{
	if (o->kind == K_FILE && o->secsize)
		return disc_pio(o, buf, n, off, false);
	switch (o->kind) {
	case K_MEMFD: {
		if (off >= o->size)
			return 0;
		size_t m = off + n > o->size ? (size_t)(o->size - off) : n;
		memcpy(buf, o->view + off, m);
		return (ssize_t)m;
	}
	case K_FILE: {
		OVERLAPPED ov = { 0 };
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		DWORD got = 0;
		if (!ReadFile(o->h, buf, n > 0x40000000 ? 0x40000000 : (DWORD)n, &got, &ov)) {
			DWORD e = GetLastError();
			return e == ERROR_HANDLE_EOF ? 0 : -werr(e);
		}
		if (!got && n && off < obj_size(o)) {
			/* nothing, before the end: a cloud drive's online-only file
			   its provider didn't give. Linux never reads nothing before
			   the end; an error, not an end of file a program trusts */
			static bool said;
			if (!said) {
				said = true;
				rw_log("file: %s read nothing at %llu of %llu bytes: given RISC OS as EIO (a cloud drive's "
				       "file that wasn't downloaded?)", o->gpath ? o->gpath : "a file",
				       (unsigned long long)off, (unsigned long long)obj_size(o));
			}
			return -EIO;
		}
		return (ssize_t)got;
	}
	case K_DIR: return -EISDIR;
	default: return -ESPIPE;
	}
}

static ssize_t obj_pwrite(struct wobj *o, const void *buf, size_t n, uint64_t off)
{
	if (o->kind == K_FILE && o->secsize)
		return disc_pio(o, (void *)buf, n, off, true);
	switch (o->kind) {
	case K_MEMFD: {
		if (off + n > o->size) {
			int r = memfd_resize(o, off + n);
			if (r)
				return r;
		}
		o->pad_fixed = true;
		o->wgen++;
		memcpy(o->view + off, buf, n);
		return (ssize_t)n;
	}
	case K_FILE: {
		OVERLAPPED ov = { 0 };
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		DWORD put_n = 0;
		if (!WriteFile(o->h, buf, n > 0x40000000 ? 0x40000000 : (DWORD)n, &put_n, &ov))
			return -werr(GetLastError());
		return (ssize_t)put_n;
	}
	case K_DIR: return -EISDIR;
	default: return -ESPIPE;
	}
}

ssize_t win_fd_pread(int fd, void *buf, size_t n, uint64_t off)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return -1;
	ssize_t r = obj_pread(o, buf, n, off);
	obj_put(o);
	return r < 0 ? -1 : r;
}

static uint64_t obj_size(struct wobj *o)
{
	if (o->kind == K_MEMFD)
		return o->size;
	if (o->secsize)
		return o->disc_bytes;
	LARGE_INTEGER sz;
	return o->kind == K_FILE && GetFileSizeEx(o->h, &sz) ? (uint64_t)sz.QuadPart : 0;
}

/* ---- in-process SOCK_SEQPACKET pairs ---- */

static struct seqend *peer_of(struct seqend *e) { return &e->pair->e[e == &e->pair->e[0] ? 1 : 0]; }

static void seq_close(struct seqend *e)
{
	struct seqpair *p = e->pair;
	pthread_mutex_lock(&p->m);
	e->closed = true;
	pthread_cond_broadcast(&peer_of(e)->cv);
	bool both = peer_of(e)->closed;
	pthread_mutex_unlock(&p->m);
	win_ready_changed();
	(void)both;	/* the pair lives as long as RoWin: the front end may still look */
}

/* a message from e to its peer */
static int seq_send(struct seqend *e, const void *d, size_t n, struct wobj **rights, int nrights)
{
	struct seqend *to = peer_of(e);
	struct seqmsg *m = malloc(sizeof *m + n);
	m->next = NULL;
	m->len = n;
	m->nrights = nrights;
	for (int i = 0; i < nrights; i++)
		m->rights[i] = rights[i];
	memcpy(m->data, d, n);
	pthread_mutex_lock(&e->pair->m);
	if (to->closed) {
		pthread_mutex_unlock(&e->pair->m);
		for (int i = 0; i < nrights; i++)
			obj_put(rights[i]);
		free(m);
		return -EPIPE;
	}
	if (to->tail)
		to->tail->next = m;
	else
		to->head = m;
	to->tail = m;
	pthread_cond_broadcast(&to->cv);
	int afd = to->async_fd;
	pthread_mutex_unlock(&e->pair->m);
	win_ready_changed();
	/* the guest's end with O_ASYNC: its signal (fcntl(2) F_SETSIG), as
	   Linux sends when data arrives */
	if (afd >= 0 && async_is_on(afd)) {
		struct siginfo32 info;
		int sig = (int)async_getsig(afd);
		if (sig > 0) {
			sig_init_info(&info, sig, 1 /* POLL_IN */);
			info.f[0] = 0x041;	/* POLLIN | POLLRDNORM */
			info.f[1] = (uint32_t)afd;
		} else
			sig_init_info(&info, 29 /* SIGIO */, 0x80 /* SI_KERNEL */);
		sig_send_process(&info, NULL);
	}
	return (int)n;
}

/* the next message to e, or NULL; with the pair locked */
static struct seqmsg *seq_take(struct seqend *e)
{
	struct seqmsg *m = e->head;
	if (m) {
		e->head = m->next;
		if (!e->head)
			e->tail = NULL;
	}
	return m;
}

static struct seqpair *seq_pair_new(void)
{
	struct seqpair *p = calloc(1, sizeof *p);
	pthread_mutex_init(&p->m, NULL);
	for (int i = 0; i < 2; i++) {
		p->e[i].pair = p;
		p->e[i].async_fd = -1;
		pthread_cond_init(&p->e[i].cv, NULL);
	}
	return p;
}

/* RoWin's front end (win/kvm.c): a pair whose guest end is descriptor fd
   (at least min); returns RoWin's end */
struct seqend *win_seq_pair(int min, int *fd)
{
	struct seqpair *p = seq_pair_new();
	struct wobj *o = obj_new(K_SEQ);
	o->seq = &p->e[0];
	o->oflags = L_O_RDWR;
	o->gpath = strdup("socket:[kvm]");
	*fd = fd_install(o, min, true);
	return &p->e[1];
}

int win_seq_send(struct seqend *e, const void *d, size_t n) { return seq_send(e, d, n, NULL, 0); }

/* a message with a descriptor for the guest: obj (win_file_obj's), whose
   reference goes with it */
int win_seq_send_obj(struct seqend *e, const void *d, size_t n, void *obj)
{
	struct wobj *o = obj;
	return seq_send(e, d, n, &o, 1);
}

void win_seq_close(struct seqend *e) { seq_close(e); }

/* an open Windows file as an object for the guest (a K_FILE descriptor once
   passed): the handle is the object's from now on */
void *win_file_obj(void *h, const char *gpath, bool ro, uint32_t secsize, uint64_t bytes)
{
	struct wobj *o = obj_new(K_FILE);
	o->h = h;
	o->secsize = secsize;
	o->disc_bytes = bytes;
	o->gpath = strdup(gpath);
	o->oflags = ro ? 0 : L_O_RDWR;
	return o;
}

/* The guest's Unix SOCK_SEQPACKET sockets, made as a pair at
   once (so no half-made socket reaches the rest); connecting to one of the
   disc services' abstract names (rol-usbd-discs, rol-discd-discs: SCSILinux
   asking for a FileCore disc) gives the other end to win/media.c. Any other
   name is refused. */
static int64_t unix_socket(uint32_t type)
{
	struct seqpair *p = seq_pair_new();
	struct wobj *o = obj_new(K_SEQ);
	o->seq = &p->e[0];
	o->oflags = L_O_RDWR | (type & L_O_NONBLOCK);
	o->gpath = strdup("socket:[unix]");
	return fd_install(o, 0, (type & L_O_CLOEXEC) != 0);
}

static int64_t unix_connect(struct wobj *o, gaddr addr, uint32_t len)
{
	char sa[110] = { 0 };
	if (len < 3 || len > sizeof sa || !get(sa, addr, len))
		return -EFAULT;
	if (sa[0] != 1 || sa[1] != 0)	/* AF_UNIX */
		return -EAFNOSUPPORT;
	if (sa[2] != 0)	/* a path, not an abstract name */
		return -ENOENT;
	const char *name = sa + 3;
	size_t nl = len - 3;
	if (!win_disc_connect(name, nl, peer_of(o->seq)))
		return -ECONNREFUSED;
	return 0;
}

/* the next message to e within timeout_ms: its length (-1: none yet, 0
   with *gone: the guest's end has closed); a descriptor passed with it in
   *obj (win_obj_view, win_obj_put) */
ssize_t win_seq_recv(struct seqend *e, void *d, size_t n, void **obj, int timeout_ms, bool *gone)
{
	*obj = NULL;
	*gone = false;
	pthread_mutex_lock(&e->pair->m);
	struct seqmsg *m = seq_take(e);
	if (!m && !peer_of(e)->closed && timeout_ms > 0) {
		struct timespec dl;
		clock_gettime(CLOCK_REALTIME, &dl);
		uint64_t ns = (uint64_t)dl.tv_nsec + (uint64_t)timeout_ms * 1000000ull;
		dl.tv_sec += (time_t)(ns / 1000000000ull);
		dl.tv_nsec = (long)(ns % 1000000000ull);
		pthread_cond_timedwait(&e->cv, &e->pair->m, &dl);
		m = seq_take(e);
	}
	if (!m)
		*gone = peer_of(e)->closed;
	pthread_mutex_unlock(&e->pair->m);
	if (!m)
		return *gone ? 0 : -1;
	size_t len = m->len < n ? m->len : n;
	memcpy(d, m->data, len);
	for (int i = 0; i < m->nrights; i++)
		if (!*obj)
			*obj = m->rights[i];
		else
			obj_put(m->rights[i]);
	free(m);
	return (ssize_t)len;
}

bool win_obj_view(void *obj, uint8_t **view, uint64_t *size)
{
	struct wobj *o = obj;
	if (!o || o->kind != K_MEMFD)
		return false;
	o->pad_fixed = true;
	o->host_view = true;
	*view = o->view;
	*size = o->size;
	return true;
}

void win_obj_put(void *obj) { obj_put(obj); }

/* ---- reading and writing, with the shared offset ---- */

/* a pipe or console: may block (the run lock is not held during calls) */
static ssize_t stream_read(struct wobj *o, void *buf, size_t n)
{
	DWORD got = 0;
	if ((o->oflags & L_O_NONBLOCK) && GetFileType(o->h) == FILE_TYPE_PIPE) {
		DWORD avail = 0;
		if (!PeekNamedPipe(o->h, NULL, 0, NULL, &avail, NULL)) {
			DWORD e = GetLastError();
			return e == ERROR_BROKEN_PIPE ? 0 : -werr(e);
		}
		if (!avail)
			return -EAGAIN;
		if (n > avail)
			n = avail;
	}
	if (!ReadFile(o->h, buf, (DWORD)(n > 0x40000000 ? 0x40000000 : n), &got, NULL)) {
		DWORD e = GetLastError();
		return e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF ? 0 : -werr(e);
	}
	return (ssize_t)got;
}

static ssize_t obj_read(struct wobj *o, void *buf, size_t n)
{
	switch (o->kind) {
	case K_NULL:
		if (o->zero) {
			memset(buf, 0, n);
			return (ssize_t)n;
		}
		return 0;
	case K_CON:
	case K_PIPE:
		return stream_read(o, buf, n);
	case K_MAPS: {
		/* as many bytes as asked for, as Linux gives (NativeSupport reads
		   the map in 1 KB blocks and looks only at what each read gives) */
		pthread_mutex_lock(&o->lk);
		size_t got = 0;
		while (got < n) {
			if (o->moff == o->mlen) {
				if (o->mcursor == UINT32_MAX)
					break;
				/* the next chunk (mem_maps_text keeps the first while the
				   map hasn't changed, at the size first asked) */
				size_t sz = n < 1024 ? 1024 : n > 65536 ? 65536 : n;
				char *b = realloc(o->mbuf, sz);
				if (!b)
					break;
				o->mbuf = b;
				o->mlen = mem_maps_text(&o->mcursor, b, sz);
				o->moff = 0;
				if (!o->mlen) {
					o->mcursor = UINT32_MAX;
					break;
				}
			}
			size_t m = o->mlen - o->moff < n - got ? o->mlen - o->moff : n - got;
			memcpy((char *)buf + got, o->mbuf + o->moff, m);
			o->moff += m;
			got += m;
		}
		o->pos += got;
		pthread_mutex_unlock(&o->lk);
		return (ssize_t)got;
	}
	case K_SEQ: return -ENOTSUP;	/* read through do_recv */
	case K_SOUND: return -EBADF;
	case K_EPOLL: return -EINVAL;
	default: {
		pthread_mutex_lock(&o->lk);
		ssize_t r = obj_pread(o, buf, n, o->pos);
		if (r > 0)
			o->pos += (uint64_t)r;
		pthread_mutex_unlock(&o->lk);
		return r;
	}
	}
}

static ssize_t obj_write(struct wobj *o, const void *buf, size_t n)
{
	switch (o->kind) {
	case K_NULL: return (ssize_t)n;
	case K_CON:
	case K_PIPE: {
		DWORD put_n = 0;
		if (!WriteFile(o->h, buf, (DWORD)(n > 0x40000000 ? 0x40000000 : n), &put_n, NULL))
			return -werr(GetLastError());
		return (ssize_t)put_n;
	}
	case K_SEQ: return seq_send(o->seq, buf, n, NULL, 0);
	case K_SOUND: {
		ssize_t r = win_sound_write(buf, n);
		return r == 0 && n ? -EAGAIN : r;
	}
	case K_EPOLL: return -EINVAL;
	default: {
		pthread_mutex_lock(&o->lk);
		if (o->oflags & L_O_APPEND)
			o->pos = obj_size(o);
		ssize_t r = obj_pwrite(o, buf, n, o->pos);
		if (r > 0)
			o->pos += (uint64_t)r;
		pthread_mutex_unlock(&o->lk);
		return r;
	}
	}
}

/* ---- opening ---- */

static int64_t do_open(const char *g, uint32_t fl, uint32_t mode)
{
	(void)mode;
	if (!strcmp(g, "/run/riscos-sound")) {
		/* RISC OS's sound FIFO: played by RoWin (win/sound.c) */
		if ((fl & L_O_ACCMODE) != 1)
			return -ENXIO;
		int e = win_sound_open();
		if (e)
			return e;
		struct wobj *o = obj_new(K_SOUND);
		o->gpath = strdup(g);
		o->oflags = fl;
		return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
	}
	if (!strcmp(g, "/dev/null") || !strcmp(g, "/dev/zero") || !strcmp(g, "/dev/urandom") || !strcmp(g, "/dev/random")) {
		struct wobj *o = obj_new(K_NULL);
		o->zero = strcmp(g, "/dev/null") != 0;
		o->gpath = strdup(g);
		o->oflags = fl;
		return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
	}
	/* /proc/self/maps: the guest's mappings (mem_maps_text), which
	   NativeSupport reads at every task switch */
	if (!strcmp(g, "/proc/self/maps") || !strcmp(g, "/proc/thread-self/maps")) {
		struct wobj *o = obj_new(K_MAPS);
		o->gpath = strdup(g);
		o->oflags = fl;
		return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
	}
	/* (/dev/bus: the game controllers' usbfs nodes, real files in the root) */
	if (!strncmp(g, "/proc/", 6) || (!strncmp(g, "/dev/", 5) && strcmp(g, "/dev/bus") && strncmp(g, "/dev/bus/", 9)) ||
	    !strncmp(g, "/sys/", 5))
		return -ENOENT;	/* not built yet */
	wchar_t w[PATHMAX];
	if (!hpath(g, w, PATHMAX))
		return -ENOENT;
	DWORD at = GetFileAttributesW(w);
	if (at == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_SHARING_VIOLATION) {
		/* (pagefile.sys and the like: its folder still lists it) */
		WIN32_FIND_DATAW fa;
		HANDLE fh = FindFirstFileW(w, &fa);
		if (fh != INVALID_HANDLE_VALUE) {
			FindClose(fh);
			at = fa.dwFileAttributes;
		}
	}
	bool exists = at != INVALID_FILE_ATTRIBUTES;
	bool isdir = exists && (at & FILE_ATTRIBUTE_DIRECTORY);
	uint32_t acc = fl & L_O_ACCMODE;
	if (exists && (fl & L_O_CREAT) && (fl & L_O_EXCL))
		return -EEXIST;
	if ((fl & L_O_DIRECTORY) && exists && !isdir)
		return -ENOTDIR;
	if (isdir) {
		if (acc != 0 && !(fl & L_O_PATH))
			return -EISDIR;
		if (fl & L_O_PATH)
			dirst_open_path++;
		else
			dirst_open_rd++;
		/* A directory's descriptor is its path, with no Windows handle:
		   everything done with one goes by the path (getdents64 lists it
		   with FindFirstFileEx, fstat stats the path, openat joins it).
		   IXFS opens each directory on a path to look a name up in it, about
		   9,000 a second while Quake 3 plays, and few are listed; a handle
		   for each (CreateFile and CloseHandle) cost about 45 us. So a
		   folder Windows won't let the user read (C:\PerfLogs for a user
		   who isn't an administrator) opens, as O_PATH always does on
		   Linux, and its getdents64 fails with EACCES. */
		struct wobj *o = obj_new(K_DIR);
		o->gpath = strdup(g);
		o->oflags = fl;
		return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
	}
	if (!exists && !(fl & L_O_CREAT)) {
		dirst_miss++;
		return -ENOENT;
	}
	if (fl & L_O_DIRECTORY)
		return -ENOENT;
	DWORD access = acc == L_O_WRONLY ? GENERIC_WRITE : acc == L_O_RDWR ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
	DWORD disp = (fl & L_O_CREAT) ? ((fl & L_O_EXCL) ? CREATE_NEW : (fl & L_O_TRUNC) ? CREATE_ALWAYS : OPEN_ALWAYS)
				     : (fl & L_O_TRUNC) && acc ? TRUNCATE_EXISTING : OPEN_EXISTING;
	HANDLE h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disp,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE && (fl & L_O_PATH))
		h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE && (fl & L_O_PATH) && exists) {
		/* O_PATH always opens on Linux: here, for a file Windows won't
		   open at all, a descriptor with no handle, stat'ed by its path */
		struct wobj *o = obj_new(K_FILE);
		o->gpath = strdup(g);
		o->oflags = fl;
		return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
	}
	if (h == INVALID_HANDLE_VALUE)
		return -werr(GetLastError());
	struct wobj *o = obj_new(K_FILE);
	o->h = h;
	o->gpath = strdup(g);
	o->oflags = fl;
	return fd_install(o, 0, (fl & L_O_CLOEXEC) != 0);
}

/* ---- directories ---- */

static int dent_cmp(const void *x, const void *y)
{
	return strcmp(((const struct dent *)x)->name, ((const struct dent *)y)->name);
}

static void dent_add(struct wobj *o, int *cap, const char *name, int type)
{
	if (o->nents == *cap)
		o->ents = realloc(o->ents, (size_t)(*cap *= 2) * sizeof *o->ents);
	struct dent *e = &o->ents[o->nents++];
	e->name = strdup(name);
	e->type = type;
	uint64_t hsh = 1469598103934665603ull;
	for (const char *p = name; *p; p++)
		hsh = (hsh ^ (uint8_t)*p) * 1099511628211ull;
	e->ino = hsh | 1;
}

static int list_dir(struct wobj *o)
{
	const char *rest;
	if (nplaces < 0)
		place_of("/", &rest);
	if (nplaces > 0 && !strcmp(o->gpath, "/")) {	/* IXFS:$: the places */
		int cap = 8;
		o->ents = malloc((size_t)cap * sizeof *o->ents);
		dent_add(o, &cap, ".", 4);
		dent_add(o, &cap, "..", 4);
		for (int i = 0; i < nplaces; i++)
			dent_add(o, &cap, places[i].name, 4);
		qsort(o->ents, (size_t)o->nents, sizeof *o->ents, dent_cmp);
		o->listed = true;
		return 0;
	}
	wchar_t w[PATHMAX];
	if (!hpath(o->gpath, w, PATHMAX - 3))
		return -ENOENT;
	size_t wl = wcslen(w);
	wcscat(w, wl && w[wl - 1] == L'\\' ? L"*" : L"\\*");	/* (a drive's root ends in \\) */
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
	if (f == INVALID_HANDLE_VALUE)
		return -werr(GetLastError());
	int cap = 64;
	o->ents = malloc(cap * sizeof *o->ents);
	/* hidden files on the PC's drives are left out unless Show Hidden
	   Windows Files is on, as the Explorer does; and always, Windows's own
	   files (hidden and system:
	   pagefile.sys, DumpStack.log.tmp, System Volume Information) are left
	   out, as the Explorer leaves them out: some come and go, and one gone
	   between the listing and RISC OS looking at it stops the Filer */
	bool drive = !strncmp(o->gpath, "/riscos/media/", 14) || place_of(o->gpath, &rest);
	do {
		char name[1024];
		DWORD hs = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
		if (drive && ((fd.dwFileAttributes & hs) == hs ||
			      (!win_show_hidden && (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN))))
			continue;
		if (!win_name_out(fd.cFileName, name, sizeof name))
			continue;
		if (o->nents == cap)
			o->ents = realloc(o->ents, (cap *= 2) * sizeof *o->ents);
		struct dent *e = &o->ents[o->nents++];
		e->name = strdup(name);
		e->type = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 4 : 8;
		uint64_t hsh = 1469598103934665603ull;
		for (const char *p = name; *p; p++)
			hsh = (hsh ^ (uint8_t)*p) * 1099511628211ull;
		e->ino = hsh | 1;
	} while (FindNextFileW(f, &fd));
	FindClose(f);
	qsort(o->ents, (size_t)o->nents, sizeof *o->ents, dent_cmp);
	o->listed = true;
	return 0;
}

static int64_t do_getdents64(int fd, gaddr g, uint32_t size)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return -EBADF;
	if (o->kind != K_DIR) {
		obj_put(o);
		return -ENOTDIR;
	}
	dirst_getdents++;
	pthread_mutex_lock(&o->lk);
	int64_t r = 0;
	if (!o->listed)
		r = list_dir(o);
	struct gbuf b;
	if (!r && !buf_get(&b, g, size, true))
		r = -EFAULT;
	if (!r) {
		uint8_t *out = b.p;
		uint32_t used = 0;
		while (o->di < o->nents) {
			struct dent *e = &o->ents[o->di];
			uint32_t nl = (uint32_t)strlen(e->name);
			uint32_t reclen = (19 + nl + 1 + 7) & ~7u;
			if (used + reclen > size) {
				if (!used)
					r = -EINVAL;
				break;
			}
			int64_t off = o->di + 1;
			uint16_t rl = (uint16_t)reclen;
			memset(out + used, 0, reclen);
			memcpy(out + used, &e->ino, 8);
			memcpy(out + used + 8, &off, 8);
			memcpy(out + used + 16, &rl, 2);
			out[used + 18] = e->type;
			memcpy(out + used + 19, e->name, nl);
			used += reclen;
			o->di++;
		}
		buf_done(&b, r ? 0 : used);
		if (!r)
			r = used;
	}
	pthread_mutex_unlock(&o->lk);
	obj_put(o);
	return r;
}

/* ---- waiting: a guest signal ends it ---- */

/* threads in wait_for with a ready(): what they may be waiting on changing
   (a message on a seqpacket pair, a socket's event, room for sound, the
   epoll set) wakes them (win_ready_changed), so they sleep until then or
   their deadline. Only a pipe's reader (Windows doesn't say when a pipe
   fills) still looks every millisecond. RISC OS's idle epoll_wait of 10 ms
   was 10 wakes, each 150,000 cycles or more (a profile on a test PC); it's
   1 now. */
static SRWLOCK pollers_lk = SRWLOCK_INIT;
static struct gthread *pollers[64];
static volatile LONG npollers;
static __thread bool must_look;	/* set by fd_ready: a pipe was looked at */

void win_ready_changed(void)
{
	if (!__atomic_load_n(&npollers, __ATOMIC_ACQUIRE))
		return;
	AcquireSRWLockShared(&pollers_lk);
	for (int i = 0; i < 64; i++)
		if (pollers[i]) {
			HANDLE h = win_thread_event(pollers[i]);
			if (h)
				SetEvent(h);
		}
	ReleaseSRWLockShared(&pollers_lk);
}

static int poller_add(struct gthread *t)
{
	int slot = -1;
	AcquireSRWLockExclusive(&pollers_lk);
	for (int i = 0; i < 64 && slot < 0; i++)
		if (!pollers[i])
			pollers[i] = t, slot = i;
	if (slot >= 0)
		InterlockedIncrement(&npollers);
	ReleaseSRWLockExclusive(&pollers_lk);
	return slot;
}

static void poller_remove(int slot)
{
	if (slot < 0)
		return;
	AcquireSRWLockExclusive(&pollers_lk);
	pollers[slot] = NULL;
	InterlockedDecrement(&npollers);
	ReleaseSRWLockExclusive(&pollers_lk);
}

/* wait until ready(arg) gives > 0, the deadline (monotonic ns, 0: none)
   passes, or a guest signal is deliverable (-EINTR). With a ready(), woken
   by win_ready_changed; it looks every millisecond only when a pipe is in
   what it waits on (else every 10 ms at most, in case a change goes
   unsaid). */
static int64_t wait_for(struct gthread *t, uint64_t deadline, int64_t (*ready)(void *), void *arg)
{
	int slot = ready ? poller_add(t) : -1;	/* (before the first look: no change is missed) */
	int64_t r;
	for (;;) {
		must_look = false;
		if (ready && (r = ready(arg)) != 0)
			break;
		if (sig_deliverable(t)) {
			r = -EINTR;
			break;
		}
		int64_t ms = -1;
		if (deadline) {
			uint64_t n = win_clock_ns(1);
			if (n >= deadline) {
				r = 0;
				break;
			}
			ms = (int64_t)((deadline - n + 999999) / 1000000);
		}
		int64_t most = slot < 0 || must_look ? 1 : 10;
		if (ready && (ms < 0 || ms > most))
			ms = most;
		__atomic_store_n(&t->in_block, 1, __ATOMIC_SEQ_CST);
		if (!sig_deliverable(t))
			win_wait(t, ms);
		__atomic_store_n(&t->in_block, 0, __ATOMIC_SEQ_CST);
	}
	poller_remove(slot);
	return r;
}

#define L_POLLIN 0x001
#define L_POLLOUT 0x004
#define L_POLLERR 0x008
#define L_POLLHUP 0x010
#define L_POLLNVAL 0x020

/* what fd is ready for, as poll's bits */
static uint32_t fd_ready(int fd, uint32_t want)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return L_POLLNVAL;
	uint32_t r = 0;
	switch (o->kind) {
	case K_PIPE:
	case K_CON:
		if (GetFileType(o->h) == FILE_TYPE_PIPE) {
			DWORD avail = 0;
			if ((o->oflags & L_O_ACCMODE) == 0) {
				must_look = true;	/* (no word when it fills) */
				if (!PeekNamedPipe(o->h, NULL, 0, NULL, &avail, NULL))
					r |= L_POLLHUP | L_POLLIN;
				else if (avail)
					r |= L_POLLIN;
			} else
				r |= L_POLLOUT;
		} else if ((o->oflags & L_O_ACCMODE) != 0)
			r |= L_POLLOUT;
		break;
	case K_SOUND:
		if (win_sound_room())
			r |= L_POLLOUT;
		break;
	case K_SOCK:
		r = net_ready(o->sk, want);
		break;
	case K_SEQ:
		pthread_mutex_lock(&o->seq->pair->m);
		if (o->seq->head)
			r |= L_POLLIN;
		if (peer_of(o->seq)->closed)
			r |= L_POLLHUP | L_POLLIN;
		else
			r |= L_POLLOUT;
		pthread_mutex_unlock(&o->seq->pair->m);
		break;
	default:
		r = L_POLLIN | L_POLLOUT;	/* files are always ready */
	}
	obj_put(o);
	return r & (want | L_POLLERR | L_POLLHUP | L_POLLNVAL);
}

struct pollwork {
	uint8_t *fds;	/* struct pollfd: int fd; short events, revents */
	unsigned n;
};
static int64_t poll_ready(void *arg)
{
	struct pollwork *p = arg;
	int64_t count = 0;
	for (unsigned i = 0; i < p->n; i++) {
		int32_t fd;
		uint16_t ev, rev = 0;
		memcpy(&fd, p->fds + i * 8, 4);
		memcpy(&ev, p->fds + i * 8 + 4, 2);
		if (fd >= 0)
			rev = (uint16_t)fd_ready(fd, ev);
		memcpy(p->fds + i * 8 + 6, &rev, 2);
		if (rev)
			count++;
	}
	return count;
}

struct epwork {
	struct wobj *ep;
	uint8_t *out;	/* struct epoll_event: u32 events, then u64 data (packed on ARM EABI: 16 bytes) */
	int max;
};
static int64_t epoll_ready(void *arg)
{
	struct epwork *w = arg;
	int64_t n = 0;
	pthread_mutex_lock(&w->ep->lk);
	for (int i = 0; i < w->ep->nepi && n < w->max; i++) {
		struct epi *e = &w->ep->epi[i];
		uint32_t r = fd_ready(e->fd, e->events & 0xFFFF);
		if (!r)
			continue;
		uint32_t pad = 0;
		memcpy(w->out + n * 16, &r, 4);
		memcpy(w->out + n * 16 + 4, &pad, 4);
		memcpy(w->out + n * 16 + 8, &e->data, 8);
		n++;
	}
	pthread_mutex_unlock(&w->ep->lk);
	return n;
}

static int64_t do_epoll_ctl(int epfd, int op, int fd, gaddr gev)
{
	struct wobj *ep = obj_get(epfd);
	if (!ep)
		return -EBADF;
	if (ep->kind != K_EPOLL) {
		obj_put(ep);
		return -EINVAL;
	}
	struct wobj *o = obj_get(fd);
	if (!o) {
		obj_put(ep);
		return -EBADF;
	}
	int kind = o->kind;
	obj_put(o);
	if (kind == K_FILE || kind == K_DIR || kind == K_MEMFD || kind == K_NULL) {
		obj_put(ep);
		return -EPERM;	/* epoll(7): regular files can't be waited on */
	}
	uint32_t ev[4] = { 0 };
	if (op != 2 && !get(ev, gev, 16)) {
		obj_put(ep);
		return -EFAULT;
	}
	pthread_mutex_lock(&ep->lk);
	int i;
	for (i = 0; i < ep->nepi && ep->epi[i].fd != fd; i++)
		;
	int64_t r = 0;
	if (op == 1) {			/* EPOLL_CTL_ADD */
		if (i < ep->nepi)
			r = -EEXIST;
		else {
			ep->epi = realloc(ep->epi, (size_t)(ep->nepi + 1) * sizeof *ep->epi);
			ep->epi[ep->nepi++] = (struct epi){ fd, ev[0], (uint64_t)ev[2] | (uint64_t)ev[3] << 32 };
		}
	} else if (i == ep->nepi)
		r = -ENOENT;
	else if (op == 2)		/* EPOLL_CTL_DEL */
		ep->epi[i] = ep->epi[--ep->nepi];
	else if (op == 3)		/* EPOLL_CTL_MOD */
		ep->epi[i] = (struct epi){ fd, ev[0], (uint64_t)ev[2] | (uint64_t)ev[3] << 32 };
	else
		r = -EINVAL;
	pthread_mutex_unlock(&ep->lk);
	obj_put(ep);
	return r;
}

/* ---- futexes: condition variables per waiter (as mac/syscall.c) ---- */

struct fwaiter {
	gaddr addr;
	uint32_t bitset;
	bool woken;
	pthread_cond_t cv;
	struct fwaiter *next;
};
static pthread_mutex_t fut_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fwaiter *fwaiters;

static int64_t futex_wait(struct gthread *t, gaddr addr, uint32_t val, uint64_t rel_ns, bool has_timeout,
			  uint32_t bitset)
{
	if (!mem_ok(addr, 4, false))
		return -EFAULT;
	struct timespec deadline;
	if (has_timeout) {
		clock_gettime(CLOCK_REALTIME, &deadline);
		uint64_t ns = (uint64_t)deadline.tv_nsec + rel_ns;
		deadline.tv_sec += (time_t)(ns / 1000000000ull);
		deadline.tv_nsec = (long)(ns % 1000000000ull);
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
		int e = has_timeout ? pthread_cond_timedwait(&w.cv, &fut_lock, &deadline) : pthread_cond_wait(&w.cv, &fut_lock);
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

static int64_t do_prctl(struct gthread *t, const uint32_t *a)
{
	switch (a[0]) {
	case 22:	/* PR_SET_SECCOMP */
		return a[1] == 2 ? seccomp_install(t, a[2]) : -EINVAL;
	case 21:	/* PR_GET_SECCOMP */
		return t->filters ? 2 : 0;
	case 38:	/* PR_SET_NO_NEW_PRIVS */
		if (a[1] != 1 || a[2] || a[3] || a[4])
			return -EINVAL;
		t->no_new_privs = true;
		return 0;
	case 39:	/* PR_GET_NO_NEW_PRIVS */
		return t->no_new_privs;
	case 15: {	/* PR_SET_NAME */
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
	case 16:	/* PR_GET_NAME */
		return put(a[1], t->name, 16) ? 0 : -EFAULT;
	case 1:		/* PR_SET_PDEATHSIG */
	case 4:		/* PR_SET_DUMPABLE */
		return 0;
	case 3:		/* PR_GET_DUMPABLE */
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

static bool ts_in(gaddr g, uint64_t *ns)
{
	int32_t v[2];
	if (!get(v, g, 8) || v[0] < 0 || v[1] < 0 || v[1] >= 1000000000)
		return false;
	*ns = (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1];
	return true;
}

static bool ts64_in(gaddr g, uint64_t *ns)
{
	int64_t v[2];
	if (!get(v, g, 16) || v[0] < 0 || v[1] < 0 || v[1] >= 1000000000)
		return false;
	*ns = (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1];
	return true;
}

static int64_t do_fcntl(int fd, uint32_t cmd, uint32_t arg)
{
	struct wobj *o = obj_get(fd);
	if (!o)
		return -EBADF;
	int64_t r = 0;
	switch (cmd) {
	case 0:		/* F_DUPFD */
	case 1030:	/* F_DUPFD_CLOEXEC */
		__atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
		r = fd_install(o, (int)arg, cmd == 1030);
		break;
	case 1: r = fd_cloexec[fd] ? 1 : 0; break;		/* F_GETFD */
	case 1031:	/* F_SETPIPE_SZ: Windows's pipes keep their size; say Linux's default */
	case 1032:	/* F_GETPIPE_SZ */
		r = 65536;
		break;
	case 2: fd_cloexec[fd] = (arg & 1) != 0; break;		/* F_SETFD */
	case 3: r = o->oflags | L_O_LARGEFILE; break;		/* F_GETFL */
	case 4:							/* F_SETFL */
		o->oflags = (o->oflags & ~(uint32_t)(L_O_APPEND | L_O_NONBLOCK | 0x2000)) |
			    (arg & (L_O_APPEND | L_O_NONBLOCK | 0x2000));
		r = async_set(fd, (arg & 0x2000) != 0);	/* O_ASYNC */
		if (o->seq) {
			pthread_mutex_lock(&o->seq->pair->m);
			o->seq->async_fd = (arg & 0x2000) ? fd : -1;
			pthread_mutex_unlock(&o->seq->pair->m);
		}
		if (o->kind == K_SOCK)
			net_set_async(o->sk, (arg & 0x2000) ? fd : -1);
		break;
	case 5: case 12: case 36: {	/* F_GETLK, F_GETLK64, F_OFD_GETLK: no other locker */
		uint16_t unl = 2;	/* F_UNLCK */
		r = put(arg, &unl, 2) ? 0 : -EFAULT;
		break;
	}
	case 6: case 7: case 13: case 14: case 37: case 38:	/* the set-lock calls: granted */
		break;
	case 8: r = async_setown(fd, (int32_t)arg); break;	/* F_SETOWN */
	case 9: r = async_getown(fd); break;			/* F_GETOWN */
	case 10: r = async_setsig(fd, (int32_t)arg); break;	/* F_SETSIG */
	case 11: r = async_getsig(fd); break;			/* F_GETSIG */
	default:
		rw_log("fcntl %u: not built", cmd);
		r = -EINVAL;
	}
	obj_put(o);
	return r;
}

static int64_t do_unlink(const char *g, bool dir)
{
	wchar_t w[PATHMAX];
	if (!hpath(g, w, PATHMAX))
		return -ENOENT;
	DWORD at = GetFileAttributesW(w);
	if (at == INVALID_FILE_ATTRIBUTES)
		return -werr(GetLastError());
	bool isdir = (at & FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (dir != isdir)
		return dir ? -ENOTDIR : -EISDIR;
	if (!(dir ? RemoveDirectoryW(w) : DeleteFileW(w)))
		return -werr(GetLastError());
	return 0;
}

static int64_t do_rename(const char *from, const char *to)
{
	wchar_t wf[PATHMAX], wt[PATHMAX];
	if (!hpath(from, wf, PATHMAX) || !hpath(to, wt, PATHMAX))
		return -ENOENT;
	if (!MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING))
		return -werr(GetLastError());
	return 0;
}

/* ---- sockets: the in-process pairs (networking comes later) ---- */

struct rdwork {
	struct seqend *e;
};
static int64_t seq_ready(void *arg)
{
	struct rdwork *w = arg;
	pthread_mutex_lock(&w->e->pair->m);
	bool r = w->e->head || peer_of(w->e)->closed;
	pthread_mutex_unlock(&w->e->pair->m);
	return r;
}

/* recvmsg on a K_SEQ end: iov (n entries) and control; flags MSG_DONTWAIT
   (0x40), MSG_PEEK isn't used by RISC OS here */
static int64_t do_recv(struct gthread *t, struct wobj *o, gaddr iov, uint32_t niov, gaddr ctl, uint32_t *ctllen,
		       uint32_t flags, uint32_t *mflags)
{
	struct seqend *e = o->seq;
	struct rdwork w = { e };
	if (!seq_ready(&w)) {
		if ((o->oflags & L_O_NONBLOCK) || (flags & 0x40))
			return -EAGAIN;
		int64_t r = wait_for(t, 0, seq_ready, &w);
		if (r < 0)
			return r;
	}
	pthread_mutex_lock(&e->pair->m);
	struct seqmsg *m = seq_take(e);
	pthread_mutex_unlock(&e->pair->m);
	if (!m)
		return 0;	/* the other end has closed */
	size_t done = 0;
	for (uint32_t i = 0; i < niov && done < m->len; i++) {
		uint32_t v[2];
		if (!get(v, iov + i * 8, 8))
			break;
		uint32_t k = m->len - done < v[1] ? (uint32_t)(m->len - done) : v[1];
		if (k && !put(v[0], m->data + done, k))
			break;
		done += k;
	}
	*mflags = done < m->len ? 0x20 : 0;	/* MSG_TRUNC */
	uint32_t used = 0;
	if (m->nrights && ctl && *ctllen >= 12 + 4u * (uint32_t)m->nrights) {
		uint32_t hdr[3] = { 12 + 4u * (uint32_t)m->nrights, 1, 1 };	/* SOL_SOCKET, SCM_RIGHTS */
		put(ctl, hdr, 12);
		for (int i = 0; i < m->nrights; i++) {
			int fd = fd_install(m->rights[i], 0, false);
			put(ctl + 12 + 4u * (uint32_t)i, &fd, 4);
		}
		used = hdr[0];
	} else {
		for (int i = 0; i < m->nrights; i++)
			obj_put(m->rights[i]);
		if (m->nrights)
			*mflags |= 0x08;	/* MSG_CTRUNC */
	}
	*ctllen = used;
	size_t len = (flags & 0x20) ? m->len : done;	/* MSG_TRUNC asked: the real length */
	free(m);
	return (int64_t)len;
}

static int64_t do_send(struct wobj *o, gaddr iov, uint32_t niov, gaddr ctl, uint32_t ctllen)
{
	size_t total = 0;
	uint32_t v[64][2];
	if (niov > 64)
		return -EMSGSIZE;
	for (uint32_t i = 0; i < niov; i++) {
		if (!get(v[i], iov + i * 8, 8))
			return -EFAULT;
		total += v[i][1];
	}
	uint8_t *d = malloc(total ? total : 1);
	size_t at = 0;
	for (uint32_t i = 0; i < niov; i++) {
		if (v[i][1] && !get(d + at, v[i][0], v[i][1])) {
			free(d);
			return -EFAULT;
		}
		at += v[i][1];
	}
	struct wobj *rights[4];
	int nr = 0;
	for (uint32_t off = 0; ctl && off + 12 <= ctllen;) {
		uint32_t hdr[3];
		if (!get(hdr, ctl + off, 12) || hdr[0] < 12)
			break;
		if (hdr[1] == 1 && hdr[2] == 1)
			for (uint32_t k = 12; k + 4 <= hdr[0] && nr < 4; k += 4) {
				int fd;
				get(&fd, ctl + off + k, 4);
				struct wobj *r = obj_get(fd);
				if (r)
					rights[nr++] = r;
			}
		off += (hdr[0] + 3) & ~3u;
	}
	int64_t r = seq_send(o->seq, d, total, rights, nr);
	free(d);
	return r;
}

/* a write to the sound FIFO: all of it, as a blocking write to a Linux FIFO
   takes it all, waiting for room (O_NONBLOCK: what fits, or -EAGAIN) */
static int64_t sound_ready(void *arg) { (void)arg; return win_sound_room(); }
static int64_t sound_write(struct gthread *t, struct wobj *o, const uint8_t *p, size_t n)
{
	size_t done = 0;
	while (done < n) {
		ssize_t r = win_sound_write(p + done, n - done);
		if (r < 0)
			return done ? (int64_t)done : r;
		done += (size_t)r;
		if (done == n)
			break;
		if (o->oflags & L_O_NONBLOCK)
			return done ? (int64_t)done : -EAGAIN;
		int64_t w = wait_for(t, 0, sound_ready, NULL);
		if (w < 0)
			return done ? (int64_t)done : w;
	}
	return (int64_t)done;
}

/* ---- for win/net.c ---- */

int win_fd_new_sock(void *sk, bool cloexec, bool nonblock)
{
	struct wobj *o = obj_new(K_SOCK);
	o->sk = sk;
	o->oflags = L_O_RDWR | (nonblock ? L_O_NONBLOCK : 0);
	o->gpath = strdup("socket:[net]");
	return fd_install(o, 0, cloexec);
}

int64_t win_wait_for(struct gthread *t, uint64_t deadline, int64_t (*ready)(void *), void *arg)
{
	return wait_for(t, deadline, ready, arg);
}

const char *win_root(void) { return root_u8; }

/* the calls win/net.c takes for a K_SOCK descriptor */
static bool sock_call(uint32_t nr)
{
	switch (nr) {
	case ARM_NR_read: case ARM_NR_write: case ARM_NR_readv: case ARM_NR_writev:
	case ARM_NR_bind: case ARM_NR_connect: case ARM_NR_listen: case ARM_NR_accept: case ARM_NR_accept4:
	case ARM_NR_getsockname: case ARM_NR_getpeername: case ARM_NR_send: case ARM_NR_sendto:
	case ARM_NR_recv: case ARM_NR_recvfrom: case ARM_NR_sendmsg: case ARM_NR_recvmsg:
	case ARM_NR_shutdown: case ARM_NR_setsockopt: case ARM_NR_getsockopt:
		return true;
	default:
		return false;
	}
}

/* The run: one system call. */
void do_syscall(struct gthread *t, tarmac_user_state *s)
{
	const uint32_t *a = s->r;
	uint32_t nr = s->r[7];
	gaddr pc = s->r[15] - 4;
	int64_t r;
	struct gbuf b;
	struct arm_stat64 st;
	char p0[PATHMAX], p1[PATHMAX];
	traced_path = NULL;
	win_fds_init();

	if (sock_call(nr)) {
		struct wobj *o = obj_get(I(0));
		if (o && o->kind == K_SOCK) {
			r = net_call(t, nr, a, o->sk, o->oflags);
			obj_put(o);
			goto done;
		}
		obj_put(o);
	}

	switch (nr) {
	case ARM_NR_exit:
		thread_exit(t, I(0));
	case ARM_NR_exit_group:
		exit_profile_write(t->cpu);
		host_exit_group(I(0));
	case ARM_NR_clone: r = thread_clone(t, s, a[0], a[1], a[2], a[3], a[4]); break;
	case ARM_NR_getpid: r = getpid(); break;
	case ARM_NR_getppid: r = 1; break;
	case ARM_NR_gettid: r = t->tid; break;
	case ARM_NR_set_tid_address:
		t->clear_child_tid = a[0];
		r = t->tid;
		break;
	case ARM_NR_set_robust_list: r = 0; break;
	case ARM_NR_getuid32: case ARM_NR_geteuid32: case ARM_NR_getgid32: case ARM_NR_getegid32: r = 1000; break;
	case ARM_NR_getgroups32: r = 0; break;
	case ARM_NR_umask: { static uint32_t um = 022; r = um; um = a[0] & 0777; break; }
	case ARM_NR_prctl: r = do_prctl(t, a); break;
	case ARM_NR_seccomp: r = a[0] == 1 && a[1] == 0 ? seccomp_install(t, a[2]) : -EINVAL; break;
	case ARM_NR_uname: {
		char u[6][65];
		memset(u, 0, sizeof u);
		DWORD n = 64;
		strcpy(u[0], "Linux");
		if (!GetComputerNameA(u[1], &n))
			strcpy(u[1], "rowin");
		strcpy(u[2], "6.1.0-rowin");
		strcpy(u[3], "#1 SMP");
		strcpy(u[4], "armv8l");
		strcpy(u[5], "(none)");
		r = put(a[0], u, sizeof u) ? 0 : -EFAULT;
		break;
	}
	case ARM_NR_sched_yield: SwitchToThread(); r = 0; break;
	case ARM_NR_sched_getaffinity: {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		uint8_t mask[128] = { 0 };
		for (DWORD i = 0; i < si.dwNumberOfProcessors && i < 1024; i++)
			mask[i / 8] |= (uint8_t)(1 << (i % 8));
		uint32_t sz = a[1] < sizeof mask ? a[1] : (uint32_t)sizeof mask;
		r = put(a[2], mask, sz) ? (int64_t)sz : -EFAULT;
		break;
	}
	case ARM_NR_sched_setaffinity: case ARM_NR_setpriority: r = 0; break;
	case ARM_NR_getpriority: r = 20; break;
	case ARM_NR_prlimit64:
	case ARM_NR_ugetrlimit: {
		bool p64 = nr == ARM_NR_prlimit64;
		r = 0;
		gaddr out = p64 ? a[3] : a[1];
		int res = p64 ? I(1) : I(0);
		uint64_t cur = res == 7 ? NFDS : res == 3 ? 8u << 20 : ~0ull;	/* NOFILE, STACK */
		if (out) {
			if (p64) {
				uint64_t l[2] = { cur, cur };
				r = put(out, l, 16) ? 0 : -EFAULT;
			} else {
				uint32_t l[2] = { (uint32_t)(cur > 0xFFFFFFFFull ? 0xFFFFFFFFu : cur),
						  (uint32_t)(cur > 0xFFFFFFFFull ? 0xFFFFFFFFu : cur) };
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
		for (uint32_t off = 0; off < a[1]; off += 256)
			getentropy((uint8_t *)b.p + off, a[1] - off < 256 ? a[1] - off : 256);
		buf_done(&b, a[1]);
		r = a[1];
		break;

	case ARM_NR_set_tls: s->tpidruro = a[0]; r = 0; break;
	case ARM_NR_get_tls: r = s->tpidruro; break;
	case ARM_NR_runway_stricthw: r = stricthw_call(a[0], a[1], a[2]); break;
	case ARM_NR_runway_sharefs: r = sharefs_call(a[0], a[1], a[2]); break;
	case ARM_NR_cacheflush:
		if (a[1] > a[0])
			threads_invalidate_code(a[0], a[1] - a[0]);
		else
			threads_invalidate_code(0, 0xFFFFF000u);
		/* strict hardware mode: Tarmac waits for this, so code read from
		   a file's window (indirect pages) goes as well (mem_packed.c) */
		if (stricthw_on())
			mem_invalidate_views(a[1] > a[0] ? a[0] : 0, a[1] > a[0] ? a[1] - a[0] : 0xFFFFF000u);
		r = 0;
		break;

	case ARM_NR_mmap2: {
		/* a private mapping of a file is filled by reading it: a file
		   that can't be read (an online-only OneDrive file OneDrive won't
		   give: error 362) fails the mmap, not a mapping of zeros
		   (PrivateEye ran into them: "abort on instruction fetch at 0",
		   David, 24 November) */
		if (!(a[3] & 0x20) && !(a[3] & 0x01) && I(4) >= 0) {	/* not MAP_ANONYMOUS, not MAP_SHARED */
			struct wobj *o = obj_get(I(4));
			if (o && o->kind == K_FILE && !o->secsize && a[1]) {
				uint8_t b;
				ssize_t got = obj_pread(o, &b, 1, (uint64_t)a[5] << 12);
				if (got < 0) {
					rw_log("mmap: %s can't be read: %s", o->gpath ? o->gpath : "a file",
					       got == -EIO ? "EIO" : "an error");
					obj_put(o);
					r = got;
					break;
				}
			}
			obj_put(o);
		}
		r = mem_mmap(a[0], a[1], a[2], a[3], I(4), (uint64_t)a[5] << 12);
		break;
	}
	case ARM_NR_munmap:
		r = mem_munmap(a[0], a[1]);
		if (r == 0)
			stricthw_unmapped(a[0], a[1]);
		break;
	case ARM_NR_mprotect: r = mem_mprotect(a[0], a[1], a[2]); break;
	case ARM_NR_brk: r = mem_brk(a[0]); break;
	case ARM_NR_madvise: r = 0; break;
	case ARM_NR_mremap: r = mem_mremap(a[0], a[1], a[2], a[3], a[4]); break;
	case ARM_NR_mincore: {
		uint32_t n = (uint32_t)(((uint64_t)a[1] + GPAGE - 1) >> GPAGE_SHIFT);
		uint8_t *v = n ? malloc(n) : NULL;
		r = mem_mincore(a[0], a[1], v);
		if (!r && n && !put(a[2], v, n))
			r = -EFAULT;
		free(v);
		break;
	}

	/* signals */
	case ARM_NR_rt_sigaction: r = sys_rt_sigaction(I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigprocmask: r = sys_rt_sigprocmask(t, I(0), a[1], a[2], a[3]); break;
	case ARM_NR_rt_sigreturn:
		sys_rt_sigreturn(t, s);
		if (opt.strace)
			rw_log("[%d] rt_sigreturn() to pc %08x", (int)t->tid, s->r[15]);
		return;
	case ARM_NR_rt_sigpending: r = sys_rt_sigpending(t, a[0], a[1]); break;
	case ARM_NR_rt_sigsuspend:
		if (a[1] != 8)
			r = -EINVAL;
		else if (!sig_temp_mask(t, a[0]))
			r = -EFAULT;
		else
			while ((r = wait_for(t, 0, NULL, NULL)) != -EINTR)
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

	/* time */
	case ARM_NR_clock_gettime:
	case ARM_NR_clock_gettime64:
	case ARM_NR_clock_getres:
	case ARM_NR_clock_getres_time64: {
		bool res = nr == ARM_NR_clock_getres || nr == ARM_NR_clock_getres_time64;
		bool t64 = nr == ARM_NR_clock_gettime64 || nr == ARM_NR_clock_getres_time64;
		uint64_t ns = res ? 1 : win_clock_ns(I(0) == 0 || I(0) == 5 ? 0 : 1);
		r = 0;
		if (a[1]) {
			if (t64) {
				int64_t w[2] = { (int64_t)(ns / 1000000000ull), (int64_t)(ns % 1000000000ull) };
				r = put(a[1], w, 16) ? 0 : -EFAULT;
			} else {
				int32_t w[2] = { (int32_t)(ns / 1000000000ull), (int32_t)(ns % 1000000000ull) };
				r = put(a[1], w, 8) ? 0 : -EFAULT;
			}
		}
		break;
	}
	case ARM_NR_gettimeofday: {
		uint64_t ns = win_clock_ns(0);
		r = 0;
		if (a[0]) {
			int32_t tv[2] = { (int32_t)(ns / 1000000000ull), (int32_t)(ns % 1000000000ull / 1000) };
			r = put(a[0], tv, 8) ? 0 : -EFAULT;
		}
		if (!r && a[1]) {
			int32_t tz[2] = { 0, 0 };
			r = put(a[1], tz, 8) ? 0 : -EFAULT;
		}
		break;
	}
	case ARM_NR_nanosleep:
	case ARM_NR_clock_nanosleep:
	case ARM_NR_clock_nanosleep_time64: {
		bool cn = nr != ARM_NR_nanosleep;
		gaddr req = cn ? a[2] : a[0], rem = cn ? a[3] : a[1];
		uint64_t ns;
		if (!(nr == ARM_NR_clock_nanosleep_time64 ? ts64_in(req, &ns) : ts_in(req, &ns))) {
			r = -EFAULT;
			break;
		}
		int clk = cn ? I(0) : 1;
		uint64_t start = win_clock_ns(1);
		uint64_t deadline = start + ns;
		if (cn && (a[1] & 1)) {		/* TIMER_ABSTIME */
			uint64_t c = win_clock_ns(clk == 0 ? 0 : 1);
			deadline = start + (ns > c ? ns - c : 0);
		}
		r = wait_for(t, deadline ? deadline : 1, NULL, NULL);
		if (r == -EINTR && rem && !(cn && (a[1] & 1))) {
			uint64_t n = win_clock_ns(1), left = deadline > n ? deadline - n : 0;
			if (nr == ARM_NR_clock_nanosleep_time64) {
				int64_t w[2] = { (int64_t)(left / 1000000000ull), (int64_t)(left % 1000000000ull) };
				put(rem, w, 16);
			} else {
				int32_t w[2] = { (int32_t)(left / 1000000000ull), (int32_t)(left % 1000000000ull) };
				put(rem, w, 8);
			}
		}
		break;
	}

	/* descriptors */
	case ARM_NR_read:
	case ARM_NR_pread64: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		if (!buf_get(&b, a[1], a[2], true)) {
			obj_put(o);
			r = -EFAULT;
			break;
		}
		r = nr == ARM_NR_read ? obj_read(o, b.p, a[2]) : obj_pread(o, b.p, a[2], (uint64_t)PAIR(4, 5));
		buf_done(&b, r);
		obj_put(o);
		break;
	}
	case ARM_NR_write:
	case ARM_NR_pwrite64: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		if (!buf_get(&b, a[1], a[2], false)) {
			obj_put(o);
			r = -EFAULT;
			break;
		}
		if (o->kind == K_SOUND)
			r = nr == ARM_NR_write ? sound_write(t, o, b.p, a[2]) : -ESPIPE;
		else if (nr == ARM_NR_write && I(0) == 1 && o->kind == K_CON && guest_stdout(b.p, a[2]))
			r = (int64_t)a[2];
		else
			r = nr == ARM_NR_write ? obj_write(o, b.p, a[2]) : obj_pwrite(o, b.p, a[2], (uint64_t)PAIR(4, 5));
		buf_done(&b, 0);
		if (o->kind == K_MEMFD && r > 0) {
			mem_file_resized(I(0));
			if (nr == ARM_NR_pwrite64)
				mem_file_written(I(0), (uint64_t)PAIR(4, 5), (uint64_t)r);
		}
		obj_put(o);
		break;
	}
	case ARM_NR_readv:
	case ARM_NR_writev: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		uint32_t n = a[2];
		r = 0;
		if (o->kind == K_SEQ) {
			/* a packet socket: the whole vector is one message */
			uint32_t mf = 0, cl = 0;
			r = nr == ARM_NR_writev ? do_send(o, a[1], n, 0, 0) : do_recv(t, o, a[1], n, 0, &cl, 0, &mf);
			obj_put(o);
			break;
		}
		for (uint32_t i = 0; i < n; i++) {
			uint32_t iov[2];
			if (!get(iov, a[1] + i * 8, 8)) {
				r = -EFAULT;
				break;
			}
			if (!iov[1])
				continue;
			bool rd = nr == ARM_NR_readv;
			if (!buf_get(&b, iov[0], iov[1], rd)) {
				r = r ? r : -EFAULT;
				break;
			}
			ssize_t k = rd ? obj_read(o, b.p, iov[1])
				   : o->kind == K_SOUND ? sound_write(t, o, b.p, iov[1]) : obj_write(o, b.p, iov[1]);
			buf_done(&b, rd ? k : 0);
			if (k < 0) {
				r = r ? r : k;
				break;
			}
			r += k;
			if ((uint32_t)k < iov[1])
				break;
		}
		obj_put(o);
		break;
	}
	case ARM_NR_open:
	case ARM_NR_openat: {
		bool at = nr == ARM_NR_openat;
		r = path_arg(a[at ? 1 : 0], at ? I(0) : L_AT_FDCWD, p0);
		if (!r)
			r = do_open(p0, a[at ? 2 : 1], a[at ? 3 : 2]);
		{	/* RUNWAY_OPEN_SAMPLE=N: every Nth open's path and result, in the log */
			static int every = -1;
			static unsigned long cnt;
			if (every < 0) {
				const char *e = getenv("RUNWAY_OPEN_SAMPLE");
				every = e ? atoi(e) : 0;
			}
			if (every > 0 && ++cnt % (unsigned)every == 0)
				rw_log("open sample: %s (%s, flags %x) -> %lld", p0, at ? "openat" : "open", a[at ? 2 : 1], (long long)r);
			static time_t last;
			time_t now = time(NULL);
			if (every > 0 && now - last >= 10) {
				last = now;
				rw_log("dirs: opened O_PATH %llu, to read %llu; fstat %llu, getdents %llu, used as dirfd %llu; opens of missing names %llu",
				       (unsigned long long)dirst_open_path, (unsigned long long)dirst_open_rd, (unsigned long long)dirst_fstat,
				       (unsigned long long)dirst_getdents, (unsigned long long)dirst_at, (unsigned long long)dirst_miss);
			}
		}
		break;
	}
	case ARM_NR_creat:
		r = path_arg(a[0], L_AT_FDCWD, p0);
		if (!r)
			r = do_open(p0, L_O_CREAT | L_O_WRONLY | L_O_TRUNC, a[1]);
		break;
	case ARM_NR_close:
		usbfs_closed(I(0));	/* (a game controller's node: its URBs go) */
		r = fd_close(I(0));
		break;
	case ARM_NR_close_range:
		for (uint32_t fd = a[0]; fd <= a[1] && fd < NFDS; fd++) {
			if (a[2] & 4)	/* CLOSE_RANGE_CLOEXEC */
				fd_cloexec[fd] = true;
			else
				fd_close((int)fd);
		}
		r = 0;
		break;
	case ARM_NR_dup: {
		struct wobj *o = obj_get(I(0));
		r = o ? fd_install(o, 0, false) : -EBADF;
		break;
	}
	case ARM_NR_dup2:
	case ARM_NR_dup3: {
		struct wobj *o = obj_get(I(0));
		if (!o || I(1) < 0 || I(1) >= NFDS) {
			obj_put(o);
			r = o ? -EBADF : -EBADF;
			break;
		}
		if (a[0] == a[1]) {
			obj_put(o);
			r = nr == ARM_NR_dup3 ? -EINVAL : I(1);
			break;
		}
		AcquireSRWLockExclusive(&fd_lock);
		struct wobj *old = fds[I(1)];
		fds[I(1)] = o;
		fd_cloexec[I(1)] = nr == ARM_NR_dup3 && (a[2] & L_O_CLOEXEC);
		ReleaseSRWLockExclusive(&fd_lock);
		obj_put(old);
		r = I(1);
		break;
	}
	case ARM_NR_pipe:
	case ARM_NR_pipe2: {
		HANDLE rd, wr;
		if (!CreatePipe(&rd, &wr, NULL, 65536)) {
			r = -werr(GetLastError());
			break;
		}
		uint32_t fl = nr == ARM_NR_pipe2 ? a[1] : 0;
		struct wobj *ro = obj_new(K_PIPE), *wo = obj_new(K_PIPE);
		ro->h = rd;
		wo->h = wr;
		ro->oflags = fl & L_O_NONBLOCK;
		wo->oflags = L_O_WRONLY | (fl & L_O_NONBLOCK);
		ro->gpath = strdup("pipe:");
		wo->gpath = strdup("pipe:");
		int p[2];
		p[0] = fd_install(ro, 0, (fl & L_O_CLOEXEC) != 0);
		p[1] = p[0] < 0 ? -EMFILE : fd_install(wo, 0, (fl & L_O_CLOEXEC) != 0);
		if (p[1] < 0) {
			fd_close(p[0]);
			r = -EMFILE;
			break;
		}
		if (!put(a[0], p, 8)) {
			fd_close(p[0]);
			fd_close(p[1]);
			r = -EFAULT;
			break;
		}
		r = 0;
		break;
	}
	case ARM_NR_memfd_create: {
		int64_t o = do_memfd_create();
		if (o < 0) {
			r = o;
			break;
		}
		char nm[64] = "memfd";
		mem_copy_str(nm, a[0], sizeof nm);
		struct wobj *m = (struct wobj *)(intptr_t)o;
		free(m->gpath);
		char gp[96];
		snprintf(gp, sizeof gp, "/memfd:%s", nm);
		m->gpath = strdup(gp);
		r = fd_install(m, 0, (a[1] & 1) != 0);	/* MFD_CLOEXEC */
		break;
	}
	case ARM_NR_ftruncate:
	case ARM_NR_ftruncate64: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		int64_t len = nr == ARM_NR_ftruncate64 ? PAIR(2, 3) : (int64_t)a[1];
		if (len < 0)
			r = -EINVAL;
		else if (o->kind == K_MEMFD)
			r = memfd_resize(o, (uint64_t)len);
		else if (o->kind == K_FILE) {
			FILE_END_OF_FILE_INFO e;
			e.EndOfFile.QuadPart = len;
			r = SetFileInformationByHandle(o->h, FileEndOfFileInfo, &e, sizeof e) ? 0 : -werr(GetLastError());
		} else
			r = -EINVAL;
		obj_put(o);
		if (r == 0)
			mem_file_resized(I(0));
		break;
	}
	case ARM_NR_fallocate: {
		/* mode 0: the file at least off + len long; 1 (KEEP_SIZE): nothing
		   to do; 3 (PUNCH_HOLE | KEEP_SIZE): the range reads as zero */
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		int mode = I(1);
		int64_t off = PAIR(2, 3), len = PAIR(4, 5);
		if (off < 0 || len <= 0)
			r = -EINVAL;
		else if (o->kind != K_FILE && o->kind != K_MEMFD)
			r = -ENODEV;
		else if (mode == 3) {
			static const uint8_t zero[65536];
			r = 0;
			while (len > 0 && r == 0) {
				size_t n = len < (int64_t)sizeof zero ? (size_t)len : sizeof zero;
				ssize_t w = obj_pwrite(o, zero, n, (uint64_t)off);
				if (w <= 0)
					r = w < 0 ? w : -EIO;
				off += w;
				len -= w;
			}
		} else if (mode == 0 || mode == 1) {
			r = 0;
			if (mode == 0 && obj_size(o) < (uint64_t)(off + len)) {
				if (o->kind == K_MEMFD)
					r = memfd_resize(o, (uint64_t)(off + len));
				else {
					FILE_END_OF_FILE_INFO e;
					e.EndOfFile.QuadPart = off + len;
					r = SetFileInformationByHandle(o->h, FileEndOfFileInfo, &e, sizeof e) ? 0 : -werr(GetLastError());
				}
			}
		} else
			r = -EOPNOTSUPP;
		obj_put(o);
		if (r == 0)
			mem_file_resized(I(0));
		break;
	}
	case ARM_NR_lseek:
	case ARM_NR__llseek: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		bool ll = nr == ARM_NR__llseek;
		int64_t off = ll ? (int64_t)((uint64_t)a[1] << 32 | a[2]) : I(1);
		int whence = ll ? I(4) : I(2);
		if (o->kind == K_CON || o->kind == K_PIPE) {
			obj_put(o);
			r = -ESPIPE;
			break;
		}
		pthread_mutex_lock(&o->lk);
		int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)o->pos : whence == 2 ? (int64_t)obj_size(o) : -1;
		if (base < 0 || base + off < 0)
			r = -EINVAL;
		else {
			o->pos = (uint64_t)(base + off);
			if (o->kind == K_DIR && o->pos == 0) {
				o->di = 0;
				o->listed = false;
				for (int i = 0; i < o->nents; i++)
					free(o->ents[i].name);
				free(o->ents);
				o->ents = NULL;
				o->nents = 0;
			}
			r = 0;
		}
		uint64_t np = o->pos;
		pthread_mutex_unlock(&o->lk);
		obj_put(o);
		if (r == 0) {
			if (ll)
				r = put(a[3], &np, 8) ? 0 : -EFAULT;
			else
				r = np > 0x7fffffff ? -EOVERFLOW : (int64_t)np;
		}
		break;
	}
	case ARM_NR_fcntl:
	case ARM_NR_fcntl64: r = do_fcntl(I(0), a[1], a[2]); break;
	case ARM_NR_flock: case ARM_NR_fsync: case ARM_NR_fdatasync: {
		struct wobj *o = obj_get(I(0));
		if (o && o->kind == K_FILE && nr != ARM_NR_flock)
			FlushFileBuffers(o->h);
		r = o ? 0 : -EBADF;
		obj_put(o);
		break;
	}
	case ARM_NR_ioctl: {
		struct wobj *o = obj_get(I(0));
		if (!o) {
			r = -EBADF;
			break;
		}
		/* usbfs (include/uapi/linux/usbdevice_fs.h): type 'U', on the game
		   controllers' nodes (usbfs.c) */
		if (((a[1] >> 8) & 0xFF) == 'U' && o->kind == K_FILE) {
			int64_t ur;
			if (usbfs_ioctl(I(0), a[1], a[2], &ur)) {
				r = ur;
				obj_put(o);
				break;
			}
		}
		switch (a[1]) {
		case 0x1268:		/* BLKSSZGET: a raw disc's sector size */
		case 0x1260:		/* BLKGETSIZE: its 512-byte sectors */
		case 0x80041272: {	/* BLKGETSIZE64: its bytes */
			if (o->kind != K_FILE || !o->secsize) {
				r = -ENOTTY;
				break;
			}
			int v = (int)o->secsize;
			uint32_t secs = (uint32_t)(o->disc_bytes >> 9);
			uint64_t by = o->disc_bytes;
			r = (a[1] == 0x1268 ? put(a[2], &v, 4) : a[1] == 0x1260 ? put(a[2], &secs, 4) : put(a[2], &by, 8)) ? 0 : -EFAULT;
			break;
		}
		case 0x541B: {	/* FIONREAD */
			DWORD avail = 0;
			int v = 0;
			if (o->kind == K_PIPE && PeekNamedPipe(o->h, NULL, 0, NULL, &avail, NULL))
				v = (int)avail;
			else if (o->kind == K_SOUND)
				v = win_sound_queued();
			else if (o->kind == K_SOCK)
				v = net_fionread(o->sk);
			else if (o->kind == K_FILE || o->kind == K_MEMFD)
				v = (int)(obj_size(o) > o->pos ? obj_size(o) - o->pos : 0);
			r = put(a[2], &v, 4) ? 0 : -EFAULT;
			break;
		}
		case 0x5421: {	/* FIONBIO */
			int on = 0;
			if (!get(&on, a[2], 4)) {
				r = -EFAULT;
				break;
			}
			o->oflags = on ? o->oflags | L_O_NONBLOCK : o->oflags & ~(uint32_t)L_O_NONBLOCK;
			r = 0;
			break;
		}
		case 0x8912: {	/* SIOCGIFCONF: struct ifconf is int ifc_len, then the buffer */
			uint32_t ifc[2];
			if (!get(ifc, a[2], 8)) {
				r = -EFAULT;
				break;
			}
			int max = (int)(ifc[0] / 32), n = net_ifconf(NULL, 0);
			if (ifc[1] && n > max)
				n = max;
			uint8_t *b = ifc[1] && n ? malloc(32 * (size_t)n) : NULL;
			if (b)
				net_ifconf(b, n);
			r = 0;
			if (b && !put(ifc[1], b, 32 * (uint32_t)n))
				r = -EFAULT;
			free(b);
			ifc[0] = 32 * (uint32_t)n;
			if (!r && !put(a[2], ifc, 4))
				r = -EFAULT;
			break;
		}
		case 0x8910: case 0x8913: case 0x8915: case 0x8917: case 0x8919:
		case 0x891b: case 0x8921: case 0x8927: case 0x8933: {	/* SIOCGIF*: see win/net.c */
			uint8_t q[32];
			if (!get(q, a[2], 32)) {
				r = -EFAULT;
				break;
			}
			r = net_ifreq(a[1], q);
			if (!r && !put(a[2], q, 32))
				r = -EFAULT;
			break;
		}
		case 0x5450: fd_cloexec[I(0)] = false; r = 0; break;	/* FIONCLEX */
		case 0x5451: fd_cloexec[I(0)] = true; r = 0; break;	/* FIOCLEX */
		default: r = -ENOTTY;
		}
		obj_put(o);
		break;
	}

	/* files by path */
	case ARM_NR_stat64:
	case ARM_NR_lstat64:
		r = path_arg(a[0], L_AT_FDCWD, p0);
		if (!r)
			r = stat_out(stat_path(p0, &st, nr == ARM_NR_lstat64), &st, a[1]);
		break;
	case ARM_NR_fstat64: {
		struct wobj *o = obj_get(I(0));
		r = o ? stat_obj(o, &st) : -EBADF;
		obj_put(o);
		r = stat_out(r, &st, a[1]);
		break;
	}
	case ARM_NR_fstatat64: {
		char rel[8];
		if (a[3] & 0x1000 && mem_copy_str(rel, a[1], sizeof rel) && !rel[0]) {	/* AT_EMPTY_PATH */
			struct wobj *o = obj_get(I(0));
			r = o ? stat_obj(o, &st) : -EBADF;
			obj_put(o);
		} else {
			r = path_arg(a[1], I(0), p0);
			if (!r)
				r = stat_path(p0, &st, (a[3] & 0x100) != 0);	/* AT_SYMLINK_NOFOLLOW */
		}
		r = stat_out(r, &st, a[2]);
		break;
	}
	case ARM_NR_statfs64:
	case ARM_NR_fstatfs64: {
		/* the disc's size and free space (DiscIcon's Free): Linux's
		   struct statfs64 for ARM, 84 bytes (asm/statfs.h, packed) */
		if (a[1] != 84) {
			r = -EINVAL;
			break;
		}
		wchar_t w[PATHMAX];
		if (nr == ARM_NR_statfs64) {
			r = path_arg(a[0], L_AT_FDCWD, p0);
			if (r)
				break;
			if (!hpath(p0, w, PATHMAX)) {
				r = -ENOENT;
				break;
			}
		} else {
			struct wobj *o = obj_get(I(0));
			if (!o) {
				r = -EBADF;
				break;
			}
			bool ok = o->gpath && hpath(o->gpath, w, PATHMAX);
			obj_put(o);
			if (!ok) {
				w[0] = 0;
				GetCurrentDirectoryW(PATHMAX, w);
			}
		}
		ULARGE_INTEGER avail, total, freeb;
		if (!GetDiskFreeSpaceExW(w, &avail, &total, &freeb)) {
			r = -werr(GetLastError());
			break;
		}
		uint8_t b[84] = { 0 };
		uint32_t bsize = 4096;
		uint64_t v[5] = { total.QuadPart / bsize, freeb.QuadPart / bsize, avail.QuadPart / bsize, 1000000, 1000000 };
		/* IXFS asks with fstatfs64 for OS_FSControl 49 and 55, and keeps only
		   the low 32 bits of the bytes: capped at 4 GB - 1 for it, as on the
		   Mac (mac/syscall.c). !DiscIcon's Free (statfs64) gets the lot. */
		if (nr == ARM_NR_fstatfs64)
			for (int i = 0; i < 3; i++)
				if (v[i] > 0xFFFFFFFFull / bsize)
					v[i] = 0xFFFFFFFFull / bsize;
		uint32_t type = 0x5346544E;	/* NTFS's magic number (as Linux's ntfs3) */
		memcpy(b + 0, &type, 4);
		memcpy(b + 4, &bsize, 4);
		memcpy(b + 8, v, sizeof v);	/* blocks, bfree, bavail, files, ffree */
		uint32_t namelen = 255;
		memcpy(b + 56, &namelen, 4);
		memcpy(b + 60, &bsize, 4);	/* frsize */
		mem_copy_out(a[2], b, sizeof b);
		r = 0;
		break;
	}
	case ARM_NR_access:
	case ARM_NR_faccessat:
	case ARM_NR_faccessat2: {
		bool at = nr != ARM_NR_access;
		r = path_arg(a[at ? 1 : 0], at ? I(0) : L_AT_FDCWD, p0);
		if (r)
			break;
		uint32_t mode = a[at ? 2 : 1];
		if (!strcmp(p0, "/dev/null") || !strcmp(p0, "/dev/zero")) {
			r = 0;
			break;
		}
		wchar_t w[PATHMAX];
		DWORD at_ = hpath(p0, w, PATHMAX) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
		if (at_ == INVALID_FILE_ATTRIBUTES)
			r = -werr(GetLastError());
		else if ((mode & 2) && (at_ & FILE_ATTRIBUTE_READONLY) && !(at_ & FILE_ATTRIBUTE_DIRECTORY))
			r = -EACCES;
		else
			r = 0;
		break;
	}
	case ARM_NR_getdents64: r = do_getdents64(I(0), a[1], a[2]); break;
	case ARM_NR_mkdir:
	case ARM_NR_mkdirat: {
		bool at = nr == ARM_NR_mkdirat;
		r = path_arg(a[at ? 1 : 0], at ? I(0) : L_AT_FDCWD, p0);
		if (r)
			break;
		wchar_t w[PATHMAX];
		r = hpath(p0, w, PATHMAX) ? (CreateDirectoryW(w, NULL) ? 0 : -werr(GetLastError())) : -ENOENT;
		break;
	}
	case ARM_NR_unlink: r = path_arg(a[0], L_AT_FDCWD, p0); if (!r) r = do_unlink(p0, false); break;
	case ARM_NR_rmdir: r = path_arg(a[0], L_AT_FDCWD, p0); if (!r) r = do_unlink(p0, true); break;
	case ARM_NR_unlinkat: r = path_arg(a[1], I(0), p0); if (!r) r = do_unlink(p0, (a[2] & 0x200) != 0); break;
	case ARM_NR_rename:
		r = path_arg(a[0], L_AT_FDCWD, p0);
		if (!r)
			r = path_arg(a[1], L_AT_FDCWD, p1);
		if (!r)
			r = do_rename(p0, p1);
		break;
	case ARM_NR_renameat:
	case ARM_NR_renameat2:
		r = path_arg(a[1], I(0), p0);
		if (!r)
			r = path_arg(a[3], I(2), p1);
		if (!r)
			r = do_rename(p0, p1);
		break;
	case ARM_NR_chmod: case ARM_NR_fchmod: case ARM_NR_fchmodat:
	case ARM_NR_chown32: case ARM_NR_fchown32: case ARM_NR_lchown32: case ARM_NR_fchownat:
	case ARM_NR_utimensat: case ARM_NR_utimensat_time64:
		r = 0;	/* not kept on Windows yet */
		break;
	case ARM_NR_readlink:
	case ARM_NR_readlinkat:
		r = -EINVAL;	/* no symbolic links */
		break;
	case ARM_NR_getcwd: {
		uint32_t n = (uint32_t)strlen(cwd_g) + 1;
		r = n > a[1] ? -ERANGE : put(a[0], cwd_g, n) ? (int64_t)n : -EFAULT;
		break;
	}
	case ARM_NR_chdir: {
		r = path_arg(a[0], L_AT_FDCWD, p0);
		if (r)
			break;
		if (stat_path(p0, &st, false) == 0 && (st.st_mode & 0170000) == 040000) {
			snprintf(cwd_g, sizeof cwd_g, "%s", p0);
			r = 0;
		} else
			r = -ENOENT;
		break;
	}
	case ARM_NR_fchdir: {
		struct wobj *o = obj_get(I(0));
		if (!o)
			r = -EBADF;
		else if (o->kind != K_DIR)
			r = -ENOTDIR;
		else {
			snprintf(cwd_g, sizeof cwd_g, "%s", o->gpath);
			r = 0;
		}
		obj_put(o);
		break;
	}
	case ARM_NR_getxattr: case ARM_NR_lgetxattr: case ARM_NR_fgetxattr:
		r = -ENODATA;	/* file types are ,xxx suffixes on Windows for now */
		break;
	case ARM_NR_setxattr: case ARM_NR_lsetxattr: case ARM_NR_fsetxattr:
	case ARM_NR_removexattr: case ARM_NR_lremovexattr: case ARM_NR_fremovexattr:
		r = -ENOTSUP;
		break;
	case ARM_NR_listxattr: case ARM_NR_llistxattr: case ARM_NR_flistxattr: r = 0; break;

	/* sockets */
	case ARM_NR_sendmsg:
	case ARM_NR_recvmsg: {
		struct wobj *o = obj_get(I(0));
		uint32_t mh[7];
		if (!o)
			r = -EBADF;
		else if (o->kind != K_SEQ)
			r = -ENOTSOCK;
		else if (!get(mh, a[1], 28))
			r = -EFAULT;
		else if (nr == ARM_NR_sendmsg)
			r = do_send(o, mh[2], mh[3], mh[4], mh[5]);
		else {
			uint32_t cl = mh[5], mf = 0;
			r = do_recv(t, o, mh[2], mh[3], mh[4], &cl, a[2], &mf);
			if (r >= 0) {
				put(a[1] + 20, &cl, 4);
				put(a[1] + 24, &mf, 4);
			}
		}
		obj_put(o);
		break;
	}
	case ARM_NR_send:
	case ARM_NR_sendto:
	case ARM_NR_recv:
	case ARM_NR_recvfrom: {
		struct wobj *o = obj_get(I(0));
		if (!o)
			r = -EBADF;
		else if (o->kind != K_SEQ)
			r = -ENOTSOCK;
		else {
			/* one buffer, as an iov in guest memory isn't to hand: copy through */
			bool snd = nr == ARM_NR_send || nr == ARM_NR_sendto;
			if (snd) {
				uint8_t *d = malloc(a[2] ? a[2] : 1);
				r = get(d, a[1], a[2]) ? seq_send(o->seq, d, a[2], NULL, 0) : -EFAULT;
				free(d);
			} else {
				struct rdwork w = { o->seq };
				r = 0;
				if (!seq_ready(&w)) {
					if ((o->oflags & L_O_NONBLOCK) || (a[3] & 0x40))
						r = -EAGAIN;
					else
						r = wait_for(t, 0, seq_ready, &w);
				}
				if (r >= 0) {
					pthread_mutex_lock(&o->seq->pair->m);
					struct seqmsg *m = seq_take(o->seq);
					pthread_mutex_unlock(&o->seq->pair->m);
					if (!m)
						r = 0;
					else {
						uint32_t k = m->len < a[2] ? (uint32_t)m->len : a[2];
						r = put(a[1], m->data, k) ? k : -EFAULT;
						for (int i = 0; i < m->nrights; i++)
							obj_put(m->rights[i]);
						free(m);
					}
				}
			}
		}
		obj_put(o);
		break;
	}
	case ARM_NR_connect: {	/* (a K_SOCK's went to win/net.c) */
		struct wobj *o = obj_get(I(0));
		r = !o ? -EBADF : o->kind != K_SEQ ? -ENOTSOCK : unix_connect(o, a[1], a[2]);
		obj_put(o);
		break;
	}
	case ARM_NR_shutdown: r = 0; break;
	case ARM_NR_getsockopt: {
		int v = a[2] == 3 ? 5 : 0;	/* SO_TYPE: SOCK_SEQPACKET; SO_ERROR and the rest: 0 */
		uint32_t len = 4;
		r = put(a[3], &v, 4) && put(a[4], &len, 4) ? 0 : -EFAULT;
		break;
	}
	case ARM_NR_setsockopt: r = 0; break;
	case ARM_NR_socket:	/* (AF_UNIX seqpacket: ours; others, win/net.c's) */
		r = a[0] == 1 && (a[1] & 0xf) == 5 ? unix_socket(a[1]) : net_socket(a[0], a[1], a[2]);
		break;

	/* waiting */
	case ARM_NR_epoll_create:
	case ARM_NR_epoll_create1: {
		struct wobj *o = obj_new(K_EPOLL);
		o->gpath = strdup("anon_inode:[eventpoll]");
		r = fd_install(o, 0, nr == ARM_NR_epoll_create1 && (a[0] & L_O_CLOEXEC));
		break;
	}
	case ARM_NR_epoll_ctl:
		r = do_epoll_ctl(I(0), I(1), I(2), a[3]);
		win_ready_changed();	/* (another thread may be waiting on the set) */
		break;
	case ARM_NR_epoll_wait:
	case ARM_NR_epoll_pwait: {
		if (I(2) <= 0) {
			r = -EINVAL;
			break;
		}
		struct wobj *ep = obj_get(I(0));
		if (!ep || ep->kind != K_EPOLL) {
			obj_put(ep);
			r = ep ? -EINVAL : -EBADF;
			break;
		}
		if (!buf_get(&b, a[1], (uint32_t)I(2) * 16u, true)) {
			obj_put(ep);
			r = -EFAULT;
			break;
		}
		bool masked = nr == ARM_NR_epoll_pwait && a[4];
		if (masked && !sig_temp_mask(t, a[4])) {
			buf_done(&b, 0);
			obj_put(ep);
			r = -EFAULT;
			break;
		}
		struct epwork w = { ep, b.p, I(2) };
		int timeout = I(3);
		/* (a timeout of 0 looks once: deadline 1, long past. It was "now +
		   1 ns", which the 100 ns clock often hadn't reached on the second
		   look, so the call slept a millisecond or a timer tick: RISC OS's
		   boot polls this 30,000 times, and took 7.5 s, not 1.5, on
		   a test PC) */
		r = wait_for(t, timeout < 0 ? 0 : timeout == 0 ? 1 : win_clock_ns(1) + (uint64_t)timeout * 1000000ull,
			     epoll_ready, &w);
		buf_done(&b, r > 0 ? r * 16 : 0);
		if (masked && r != -EINTR)
			sig_restore_temp_mask(t);
		obj_put(ep);
		break;
	}
	case ARM_NR_ppoll:
	case ARM_NR_ppoll_time64:
	case ARM_NR_poll: {
		uint64_t ns = 0;
		bool has = false;
		if (nr == ARM_NR_poll) {
			has = I(2) >= 0;
			ns = has ? (uint64_t)I(2) * 1000000ull : 0;
		} else if (a[2]) {
			has = true;
			if (!(nr == ARM_NR_ppoll ? ts_in(a[2], &ns) : ts64_in(a[2], &ns))) {
				r = -EFAULT;
				break;
			}
		}
		uint32_t n = a[1];
		if (n > NFDS) {
			r = -EINVAL;
			break;
		}
		if (n && !buf_get(&b, a[0], n * 8, true)) {
			r = -EFAULT;
			break;
		}
		bool masked = nr != ARM_NR_poll && a[3];
		if (masked && !sig_temp_mask(t, a[3])) {
			if (n)
				buf_done(&b, 0);
			r = -EFAULT;
			break;
		}
		struct pollwork w = { n ? b.p : NULL, n };
		r = wait_for(t, has ? (ns ? win_clock_ns(1) + ns : 1) : 0, n ? poll_ready : NULL, &w);	/* (0: once, as epoll_wait) */
		if (n)
			buf_done(&b, n * 8);
		if (masked && r != -EINTR)
			sig_restore_temp_mask(t);
		break;
	}

	case ARM_NR_futex:
	case ARM_NR_futex_time64: {
		uint32_t op = a[1] & 127;
		switch (op) {
		case 0:		/* FUTEX_WAIT */
		case 9: {	/* FUTEX_WAIT_BITSET */
			uint64_t ns = 0;
			bool has = a[3] != 0;
			if (has && !(nr == ARM_NR_futex ? ts_in(a[3], &ns) : ts64_in(a[3], &ns))) {
				r = -EFAULT;
				break;
			}
			if (has && op == 9) {	/* absolute, on the clock asked for */
				uint64_t c = win_clock_ns((a[1] & 256) ? 0 : 1);
				ns = ns > c ? ns - c : 0;
			}
			uint32_t bits = op == 9 ? a[5] : ~0u;
			r = bits ? futex_wait(t, a[0], a[2], ns, has, bits) : -EINVAL;
			break;
		}
		case 1: r = futex_wake(a[0], a[2], ~0u); break;		/* FUTEX_WAKE */
		case 10: r = a[5] ? futex_wake(a[0], a[2], a[5]) : -EINVAL; break;	/* FUTEX_WAKE_BITSET */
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
	if (r < 0 && r >= -4095)
		r = -linux_errno((int)-r);
	if (opt.strace)
		rw_log("[%d] %s(%x, %x, %x, %x, %x, %x) = %lld%s%s", (int)t->tid, nr_name(nr), a[0], a[1], a[2], a[3], a[4],
		       a[5], (long long)r, traced_path ? "  " : "", traced_path ? traced_path : "");
	s->r[0] = (uint32_t)r;
}
