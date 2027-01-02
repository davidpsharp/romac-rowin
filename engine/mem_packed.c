/*
 * mem_packed.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's memory where the host's pages are bigger than the guest's
 * 4 KB: macOS's 16 KB, and Linux kernels with 16 KB or
 * 64 KB pages (a Pi 5's), whose page size is read at start-up. On Linux
 * linux/mem.c uses this back end (as pk_*) when the pages aren't 4 KB.
 *
 * The guest's 4 GB are one block of host memory, guest address a at
 * g_base + a, as on Linux, but Runway's own map of 4 KB guest pages is what
 * Tarmac sees: its page tables say what each guest page reads and writes,
 * so the block itself stays readable and writable and protection is the
 * tables'. Each 16 KB host page of the block holds either:
 *
 *   - anonymous memory, for the guest's private pages (and pages with
 *     nothing mapped); or
 *   - four consecutive 4 KB pages of one shared file (a memfd), mapped
 *     straight into the block, when the guest maps them that way, as RISC
 *     OS almost always does (16 KB aligned, in 16 KB multiples).
 *
 * A guest page of a shared file in a host page that also holds anything
 * else is "indirect": Tarmac's tables point into a window onto the file
 * elsewhere, and the block's copy of that page is unused. System calls copy
 * through for those pages (mem_copy_in, mem_copy_out).
 *
 * On macOS the block has two views of the same memory. Tarmac's (blk) is its flat
 * map: native code loads and stores there directly, so each host page of
 * it allows only what all four guest pages in it allow (nothing, if any
 * is unmapped or indirect), and an access it refuses faults and goes
 * through the page tables instead (tarmac_host_fault). Runway's own view
 * (g_base, for G()) is a mirror of it, always readable and writable, made
 * with mach_vm_remap after each change to blk's mappings.
 *
 * On Linux there is one view (blk is g_base) and no flat map, as with 4 KB
 * pages: Tarmac goes through the page tables, which give each 4 KB guest
 * page its own protection, so the block stays readable and writable. (The
 * host kernel then doesn't refuse a guest buffer the guest hasn't mapped.)
 *
 * On Windows (RoWin) the host pages are taken as 4 KB, the guest's own,
 * and there are two views as on macOS (Tarmac's its flat map on x86-64),
 * each of a 4 GB section of anonymous memory. Views of a file can only
 * start at 64 KB boundaries, so a file comes into the block 64 KB at a
 * time: each view is made of pieces (placeholders, then views), and a 64 KB
 * step whose guest pages are all one memfd's, in order, at the matching
 * place (win/syscall.c starts a memfd 32 KB into its section, so RISC OS's
 * application space, the task's memfd from &8000, matches) is a view of
 * that memfd's section in both (wg_*). Elsewhere a file's pages are
 * indirect (through the window, a view of the whole file). The guest's
 * descriptors are Runway's own there (win/syscall.c): win_fd_* say what
 * each is.
 */
#if !defined(__APPLE__) && !defined(_WIN32)
/* the Linux build has both back ends: this one's entry points are pk_* */
#define mem_init pk_mem_init
#define mem_attach pk_mem_attach
#define mem_mmap pk_mem_mmap
#define mem_munmap pk_mem_munmap
#define mem_mremap pk_mem_mremap
#define mem_mincore pk_mem_mincore
#define mem_mprotect pk_mem_mprotect
#define mem_brk pk_mem_brk
#define mem_set_brk_start pk_mem_set_brk_start
#define mem_ok pk_mem_ok
#define mem_map_kuser_page pk_mem_map_kuser_page
#define mem_code_ptr pk_mem_code_ptr
#define mem_direct pk_mem_direct
#define mem_copy_in pk_mem_copy_in
#define mem_copy_out pk_mem_copy_out
#define mem_copy_str pk_mem_copy_str
#define mem_file_resized pk_mem_file_resized
#define mem_file_written pk_mem_file_written
#define mem_invalidate_views pk_mem_invalidate_views
#define mem_abort_recheck pk_mem_abort_recheck
#define mem_note_file pk_mem_note_file
#define mem_maps_text pk_mem_maps_text
#define mem_host_ptr pk_mem_host_ptr
#define mem_stack_top pk_mem_stack_top
#endif
#include "host.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#ifdef _WIN32
#include "win.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>	/* the flat map: views, protections, the fault handler */
/* the faulting instruction's address in a fault's CONTEXT */
#if defined(_M_ARM64) || defined(__aarch64__)
#define WIN_CTX_PC(c) ((c)->Pc)
#else
#define WIN_CTX_PC(c) ((c)->Rip)
#endif
/* the protections this file keeps per host page, as numbers. The block's
   mappings never change on Windows (bmap clears; files stay indirect); its
   protections are kept only with the flat map (win_flat), on Tarmac's view */
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANON 0x20
#define MAP_FAILED ((void *)-1)
static inline void *mmap(void *a, size_t l, int p, int f, int fd, off_t o)
{
	(void)a, (void)l, (void)p, (void)f, (void)fd, (void)o;
	return MAP_FAILED;
}
static bool win_flat;		/* Tarmac's view is its flat map: its protections kept */
/* a memfd 64 KB at a time in both views (the comment at the top): */
#define WG_PAGES 16u			/* guest pages in a 64 KB step */
#define NWG (1u << 16)			/* steps in 4 GB */
static bool wg_on;			/* the views are pieces: steps can be a file's */
static uint32_t wg_desc[NWG];		/* each step's: 0 the anonymous section at the same
					   offset, else keep << 16 | the file's section's step + 1 */
static uint8_t wg_start[NWG + 1];	/* a piece (a view in each of blk and g_base) starts */
static volatile LONG wg_busy;		/* pieces being changed: a fault in either view waits */
static uint8_t *g_anon;			/* a third view, of the anonymous section alone: where a
					   private page in a file's step lives (indirect) */
#define ANON_MEM(p) (g_anon ? g_anon + ((uint64_t)(p) << 12) : G((uint64_t)(p) << 12))
/* pages place() has put in place since the section was made: the rest of
   the anonymous section is still as made, all zeros, and is left alone
   rather than cleared (RISC OS's 512 MB at &88000 at start-up was 120 ms
   of memset, and 512 MB of RAM touched) */
static uint8_t anon_used[1u << 20];
static uint64_t win_block_faults;
uint64_t mem_flat_faults(void) { return __atomic_load_n(&win_block_faults, __ATOMIC_RELAXED); }
static uint64_t wg_views_changed, wg_steps_changed;
/* the host pages (64 KB) native code faulted on, for RUNWAY_FLAT_STATS */
static uint32_t win_fault_hp[1u << 16];
static uint32_t win_fault_gp[1u << 20];	/* and each 4 KB guest page's */
/* the host instructions faulting, a small table (RUNWAY_FLAT_STATS) */
#define WFPC 4096
static uintptr_t wfpc_pc[WFPC];
static uint32_t wfpc_n[WFPC], wfpc_other;
static void win_fault_pc(uintptr_t pc)
{
	unsigned h = (unsigned)((pc >> 2) * 2654435761u) % WFPC;
	for (int k = 0; k < 16; k++, h = (h + 1) % WFPC) {
		if (wfpc_pc[h] == pc) {
			wfpc_n[h]++;
			return;
		}
		if (!wfpc_pc[h]) {
			wfpc_pc[h] = pc;
			wfpc_n[h] = 1;
			return;
		}
	}
	wfpc_other++;
}
static void win_fault_pages_log(void);
/* RUNWAY_FLAT_STATS: every 5 s, the protection changes and flat-map faults */
static void win_flat_stats(uint64_t ticks, size_t len)
{
	static int on = -1;
	static uint64_t calls, bytes, spent, faults0;
	static LARGE_INTEGER t0, f;
	if (on < 0) {
		on = getenv("RUNWAY_FLAT_STATS") != NULL;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&t0);
	}
	if (!on)
		return;
	if (len)
		calls++, bytes += len, spent += ticks;
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	if (t.QuadPart - t0.QuadPart >= 5 * f.QuadPart) {
		rw_log("flat map, 5 s: %llu protection changes (%llu MB, %.1f ms), %llu faults; "
		       "file steps: %llu views made, %llu steps changed in all",
		       (unsigned long long)calls, (unsigned long long)(bytes >> 20), spent * 1000.0 / f.QuadPart,
		       (unsigned long long)(win_block_faults - faults0), (unsigned long long)wg_views_changed,
		       (unsigned long long)wg_steps_changed);
		calls = bytes = spent = 0, faults0 = win_block_faults, t0 = t;
		win_fault_pages_log();
	}
}
static BOOL wg_protect(uint8_t *a, size_t l, DWORD np);
static inline int mprotect(void *a, size_t l, int p)
{
	if (!win_flat)
		return 0;
	DWORD np = p == (PROT_READ | PROT_WRITE) ? PAGE_READWRITE : p == PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter(&t0);
	BOOL ok = wg_protect(a, l, np);
	QueryPerformanceCounter(&t1);
	win_flat_stats((uint64_t)(t1.QuadPart - t0.QuadPart), l);
	return ok ? 0 : -1;
}
#define sysconf(x) 65536L
#define _SC_PAGESIZE 0
#define major(d) ((unsigned)((d) >> 8) & 0xfff)
#define minor(d) ((unsigned)(d) & 0xff)
#else
#include <sys/mman.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif !defined(_WIN32)
#include <sys/sysmacros.h>
#endif

#include "kuser_page.h"

#if defined(__APPLE__) || defined(_WIN32)
uint8_t *g_base;		/* Runway's view (Linux: linux/mem.c's) */
#endif
static uint8_t *blk;		/* Tarmac's view (Linux: g_base) */
#define B(a) (blk + (a))

#define NPAGES (1u << 20)		/* 4 KB guest pages in 4 GB */
/* the host's pages, read at start-up: 16 KB or 64 KB */
static unsigned hp_shift = 14;
#define HPAGE (1u << hp_shift)
#define HPAGE_SHIFT hp_shift
#define NHPAGES (1u << (32 - hp_shift))
#define PER_HPAGE (1u << (hp_shift - GPAGE_SHIFT))
#ifdef _WIN32
#define MAX_HPAGES (1u << 20)		/* Windows: 4 KB, the guest's own */
#else
#define MAX_HPAGES (1u << 18)		/* with the smallest, 16 KB */
#endif

static uint8_t prot[NPAGES];		/* GP_* for each guest page; 0: unmapped */

static inline uint64_t rd64(const void *a)
{
	uint64_t v;
	memcpy(&v, a, 8);
	return v;
}
/* changed whenever anything /proc/self/maps shows may have: the pages'
   protections, backings and offsets (wherever run_cont is), the backings */
static uint32_t map_gen;
static uint8_t hp_prot[MAX_HPAGES];	/* blk's protection of each host page */
/* Pages whose memory in the block may not be zero although they are (or
   will be, when made accessible) new anonymous memory: unmapped or
   PROT_NONE pages aren't zeroed until something makes them accessible
   (RISC OS reserves and frees gigabytes this way). */
static uint8_t stale[NPAGES];
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

static uint8_t *rd_pages[4096][256], *wr_pages[4096][256];
/* per host page: 1 when all its guest pages' entries in both tables are
   NULL (set by set_entries, cleared by set_entry when it writes one that
   isn't). 0 is always safe. */
static uint8_t hp_null[1u << 20];

static uint8_t *const *rd_top[4096], *const *wr_top[4096];
static const tarmac_physical_map phys_map = { rd_top, wr_top };

#define MMAP_MIN 0x1000u
#define STACK_TOP 0xFFFE0000u
#define STACK_SIZE (8u << 20)
#define MMAP_BASE (STACK_TOP - (128u << 20))
#define UNMAPPED_BASE 0x40000000u
#define KUSER_PAGE 0xFFFF0000u

gaddr mem_stack_top = STACK_TOP;
static gaddr brk_start, brk_cur, stack_lo;

#define A_PROT_READ 1
#define A_PROT_WRITE 2
#define A_PROT_EXEC 4
#define A_MAP_SHARED 0x01
#define A_MAP_PRIVATE 0x02
#define A_MAP_TYPE 0x0F
#define A_MAP_FIXED 0x10
#define A_MAP_ANONYMOUS 0x20
#define A_MAP_FIXED_NOREPLACE 0x100000

#define GP_SHARED 16
#define GP_INDIRECT 32		/* Tarmac's tables point outside the block */

/* ---- shared files: each is a backing, with a window onto it ---- */

struct backing {
	uint64_t dev, ino;
	char name[120];
	uint8_t *window;	/* the file mapped shared, for indirect pages */
	int fd_keep;		/* a descriptor for it (0: none yet) */
	uint64_t window_size;
	uint64_t size;		/* the file's length when last seen */
	/* code identity (code_id below): code_ver goes up whenever the file
	   may have changed other than through its mapping at home, the one
	   place it has been mapped (guest address less file offset) */
	uint64_t seen_ver;	/* file_ident's version when last mapped */
	uint8_t *seen_window;
	uint32_t code_ver;
	int64_t home;
	bool home_set, aliased;
	/* files no longer used (files_collect) */
	bool gone;		/* a free entry */
	bool idle;		/* nothing used it at the last look */
	struct oldwin { struct oldwin *next; void *at; uint64_t size; } *old;	/* smaller windows before this one */
};
#define NBACKINGS 4096
static struct backing backings[NBACKINGS];	/* [0]: anonymous */
static unsigned nbackings = 1;
static unsigned files_new;		/* entries made since files_collect last looked */
static uint16_t page_backing[NPAGES];
static uint32_t page_fpage[NPAGES];
static uint8_t *page_ptr[NPAGES];		/* indirect pages: where they are */
static uint32_t hp_file[MAX_HPAGES];		/* host page mapped from a file: backing << 20 | first file
						   page / 4 + 1 (so 0 is anonymous) */

/* a file's identity and length: what fstat gives (Windows: Runway's own
   descriptors, win/syscall.c) */
static bool file_ident_ver(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size, uint64_t *ver)
{
#ifdef _WIN32
	return win_fd_ident(fd, dev, ino, size, ver);
#else
	struct stat st;
	if (fstat(fd, &st))
		return false;
	*dev = (uint64_t)st.st_dev;
	*ino = (uint64_t)st.st_ino;
	*size = (uint64_t)st.st_size;
#ifdef __APPLE__
	struct timespec m = st.st_mtimespec;
#else
	struct timespec m = st.st_mtim;
#endif
	if (ver)
		*ver = ((uint64_t)m.tv_sec * 1000000000u + (uint64_t)m.tv_nsec) * 31 + (uint64_t)st.st_size;
	return true;
#endif
}
static bool file_ident(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size)
{
	return file_ident_ver(fd, dev, ino, size, NULL);
}

/* Per guest page, what Tarmac's code for it may have been translated from,
   so that mapping the same thing there again needn't invalidate it: RISC
   OS on Linux empties the application slot (anonymous PROT_NONE, which
   invalidates nothing) at every task switch and maps the next task's file
   over it, and in Quake 3 a task with no application memory polls ten times
   a second, so all of Quake's code was discarded and revived (checked word
   by word) ten times a second, about 5% of Tarmac's time.
   bit 63: the page is indirect (Tarmac's code is keyed by the window's
   addresses); 62-48: the backing; 47-24: its code_ver; 23-0: the file
   page. 0: not known, so a mapping over the page invalidates it. */
static uint64_t *code_id;
static void code_id_forget(uint32_t first, uint32_t n)
{
	if (code_id)
		memset(code_id + first, 0, (size_t)n * sizeof *code_id);
}

static unsigned backing_of(uint64_t dev, uint64_t ino, const char *name)
{
	__atomic_add_fetch(&map_gen, 1, __ATOMIC_RELAXED);
	for (unsigned i = 1; i < nbackings; i++)
		if (backings[i].dev == dev && backings[i].ino == ino)
			return i;
	unsigned n = 1;
	while (n < nbackings && !backings[n].gone)
		n++;
	if (n == NBACKINGS) {
		static bool said;
		if (!said)
			rw_log("more than %d files mapped at once: no room for %s", NBACKINGS - 1, name);
		said = true;
		return 0;
	}
	files_new++;
	struct backing *b = &backings[n];
	/* (code_ver carries on from the entry's last file: code_id has it) */
	*b = (struct backing){ .code_ver = b->code_ver + 1 };
	b->dev = dev;
	b->ino = ino;
	b->size = UINT64_MAX;
	snprintf(b->name, sizeof b->name, "%s", name);
	if (n == nbackings)
		nbackings++;
	return n;
}

/* A descriptor for backing b's file, kept so windows can be made later. */
static void keep_fd(unsigned b, int fd)
{
	if (b && backings[b].fd_keep <= 0 && fd >= 0)
#ifdef _WIN32
		backings[b].fd_keep = win_fd_keep(fd);
#else
		backings[b].fd_keep = fcntl(fd, F_DUPFD_CLOEXEC, 512);
#endif
}

/* The window onto backing b, at least `need` bytes long. */
static uint8_t *window(unsigned b, uint64_t need)
{
	struct backing *k = &backings[b];
	if (k->window && k->window_size >= need)
		return k->window;
	if (k->fd_keep <= 0)
		return NULL;
	uint64_t size = need < (64u << 20) ? (64u << 20) : (need + (64u << 20) - 1) & ~(uint64_t)((64u << 20) - 1);
#ifdef _WIN32
	void *w = win_fd_window(k->fd_keep, size);
	if (!w)
		return NULL;
#else
	void *w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, k->fd_keep, 0);
	if (w == MAP_FAILED)
		return NULL;
#endif
	/* the old window stays mapped until the file goes: Tarmac's tables may
	   still point there, and both see the same file */
	struct oldwin *o = k->window && k->window != w ? malloc(sizeof *o) : NULL;
	if (o) {
		*o = (struct oldwin){ k->old, k->window, k->window_size };
		k->old = o;
	}
	k->window = w;
	k->window_size = size;
	return w;
}

/* A page of a shared file wholly past the file's end. Linux gives the guest
   SIGBUS for a touch there; on the host the touch is SIGBUS for Runway
   itself (a file page past the end can't be paged in), and can't be passed
   back when Tarmac's interpreter makes it through the page tables. So such
   pages are kept out of the tables and the flat map: the guest's access is
   a data abort, the guest's SIGBUS. RISC OS on Linux maps 512 MB of
   application space over a file as long as the task's slot. */
static inline bool past_end(uint32_t p)
{
	unsigned b = page_backing[p];
	return (prot[p] & GP_SHARED) && b && ((uint64_t)page_fpage[p] << GPAGE_SHIFT) >= backings[b].size;
}

/* For /proc/self/maps, read at every task switch: per block of RUN_BLK
   guest pages, 1 when every page in it carries on the run of the page
   before (same protection, backing and, for a file, the next page of it),
   so the scan can step over the block. Set for the inside of a new mapping
   or unmapped range; cleared wherever pages change otherwise. 0 is always
   safe. */
#define RUN_BLK 512u
static uint8_t run_cont[NPAGES / RUN_BLK];

/* pages [first, first + n) changed: their blocks, and the next page's */
static void runs_touch(uint32_t first, uint32_t n)
{
	__atomic_add_fetch(&map_gen, 1, __ATOMIC_RELAXED);
	uint32_t last = first + n < NPAGES ? first + n : NPAGES - 1;
	for (uint32_t g = first / RUN_BLK; g <= last / RUN_BLK; g++)
		run_cont[g] = 0;
}

/* pages [first, first + n) changed (already written): their blocks', and
   the next page's, flags worked out again from the pages */
static void runs_rescan(uint32_t first, uint32_t n)
{
	__atomic_add_fetch(&map_gen, 1, __ATOMIC_RELAXED);
	uint32_t last = first + n < NPAGES ? first + n : NPAGES - 1;
	for (uint32_t g = first / RUN_BLK; g <= last / RUN_BLK; g++) {
		uint8_t c = g > 0;
		for (uint32_t p = g * RUN_BLK; c && p < (g + 1) * RUN_BLK; p++) {
			unsigned b = page_backing[p];
			c = (prot[p] & ~GP_INDIRECT) == (prot[p - 1] & ~GP_INDIRECT) && b == page_backing[p - 1] &&
			    (!b || page_fpage[p] == page_fpage[p - 1] + 1);
		}
		run_cont[g] = c;
	}
}

/* pages [first, first + n) were just given one mapping (or none) in order:
   the blocks wholly inside, after the first page, carry on */
static void runs_uniform(uint32_t first, uint32_t n)
{
	runs_touch(first, n);
	for (uint32_t g = (first + RUN_BLK) / RUN_BLK; (uint64_t)(g + 1) * RUN_BLK <= first + n; g++)
		run_cont[g] = 1;
}

/* ---- the tables ---- */

/* A page's table entries: into blk where blk allows the access (as the flat
   map requires), otherwise into Runway's view, which always does. */
/* A page's read and write entries as they should be now. */
static inline void entry_for(uint32_t page, uint8_t **r, uint8_t **w)
{
	unsigned gp = prot[page], hpp = hp_prot[page / PER_HPAGE];
	gaddr a = page << GPAGE_SHIFT;
	uint8_t *rd = (gp & GP_INDIRECT) ? page_ptr[page] : (hpp & PROT_READ) ? B(a) : G(a);
	uint8_t *wr = (gp & GP_INDIRECT) ? page_ptr[page] : (hpp & PROT_WRITE) ? B(a) : G(a);
	bool past = past_end(page);
	*r = (gp & (GP_R | GP_X)) && !past ? rd : NULL;
	*w = (gp & GP_W) && !past ? wr : NULL;
}

/* per megabyte: 1 when its 256 entries are all B(a) for reading and
   writing (set by unpark when it finds them so, cleared by put_entry when
   it puts anything else). 0 is always safe. */
static uint8_t mb_flat[4096];

/* Into the tables, writing only what changes (a task switch puts back
   mostly the entries that were there). */
static inline void put_entry(uint32_t page, uint8_t *r, uint8_t *w)
{
	if (mb_flat[page >> 8] && (r != B(page << GPAGE_SHIFT) || w != r))
		mb_flat[page >> 8] = 0;
	uint8_t **pr = &rd_pages[page >> 8][page & 255], **pw = &wr_pages[page >> 8][page & 255];
	if (*pr != r)
		*pr = r;
	if (*pw != w)
		*pw = w;
	if (r || w)
		hp_null[page / PER_HPAGE] = 0;
}

/* Parked megabytes. Emptying the application slot (RISC OS on Linux maps
   anonymous PROT_NONE over it at every task switch, then the next task's
   file) would NULL every entry of the outgoing task's pages, and mapping
   the next task would fill them again, mostly with the same pointers. So
   a megabyte whose pages all lose their access is parked instead: its top
   entries are NULL (Tarmac keeps the pointers and walks them at each
   access, so its pages go to the callbacks, which refuse: an abort), and
   its own tables are left as they were. Parked means every page in it has
   no access; giving any of them access unparks it first: its 256 entries
   are worked out again, writing only those that differ, and the top
   entries put back. */
static uint8_t parked[4096];

/* Whether no page of megabyte mb gives any access, by a quick look: none
   has R, W or X, or a shared file's run (run_cont) whose first page is
   past the file's end. false when unsure. */
static bool mb_no_access(uint32_t mb)
{
	uint32_t p0 = mb << 8;
	const uint64_t bits = 0x0101010101010101ull * (GP_R | GP_W | GP_X);
	uint64_t any = 0;
	for (uint32_t p = p0; p < p0 + 256; p += 8)
		any |= rd64(prot + p) & bits;
	if (!any)
		return true;
	/* run_cont: every page of the 2 MB block carries on from the one
	   before, so all after p0 are past the end too */
	return run_cont[p0 / RUN_BLK] && past_end(p0);
}

static void park_range(uint32_t first, uint32_t n)
{
	for (uint32_t mb = (first + 255) >> 8; ((uint64_t)mb + 1) << 8 <= (uint64_t)first + n; mb++)
		if (!parked[mb]) {
			parked[mb] = 1;
			rd_top[mb] = NULL;
			wr_top[mb] = NULL;
		}
}

/* Whether megabyte mb's entries should all be B(a), read and write, by a
   quick look: one protection with R or X, and W, on every page, not
   indirect; every host page readable and writable in blk; a shared file's
   pages one run (run_cont) whose last page is inside the file. false when
   unsure. */
static bool mb_would_be_flat(uint32_t mb)
{
	uint32_t p0 = mb << 8;
	unsigned g = prot[p0];
	if (!(g & GP_W) || !(g & (GP_R | GP_X)) || (g & GP_INDIRECT))
		return false;
	uint64_t rep = 0x0101010101010101ull * g;
	for (uint32_t p = p0; p < p0 + 256; p += 8)
		if (rd64(prot + p) != rep)
			return false;
	for (uint32_t hp = p0 / PER_HPAGE; hp < (p0 + 256) / PER_HPAGE; hp++)
		if (hp_prot[hp] != (PROT_READ | PROT_WRITE))
			return false;
	if (g & GP_SHARED) {
		/* the megabyte inside one run: its block carries on (2 MB), and
		   if it is the block's second half, so does its first page */
		if (!run_cont[p0 / RUN_BLK] || !page_backing[p0])
			return false;
		if (past_end(p0 + 255))
			return false;
	}
	return true;
}

static void unpark(uint32_t mb)
{
	parked[mb] = 0;
	if (mb_flat[mb] && mb_would_be_flat(mb)) {
		/* as it was: the top entries back, nothing else */
		rd_top[mb] = rd_pages[mb];
		wr_top[mb] = wr_pages[mb];
		return;
	}
	bool flat = true;
	for (uint32_t p = mb << 8; p < (mb + 1) << 8; p += PER_HPAGE) {
		bool none = true;
		for (unsigned i = 0; i < PER_HPAGE; i++) {
			uint8_t *r, *w;
			entry_for(p + i, &r, &w);
			put_entry(p + i, r, w);
			none &= !r && !w;
			flat &= r == B((p + i) << GPAGE_SHIFT) && w == r;
		}
		if (none)
			hp_null[p / PER_HPAGE] = 1;
	}
	mb_flat[mb] = flat;
	rd_top[mb] = rd_pages[mb];
	wr_top[mb] = wr_pages[mb];
}

static void set_entry(uint32_t page)
{
	uint8_t *r, *w;
	entry_for(page, &r, &w);
	if (parked[page >> 8]) {
		if (r || w)
			unpark(page >> 8);	/* this page with the rest */
		return;
	}
	put_entry(page, r, w);
}

/* Whether host page hp's guest pages give no access at all, by a quick
   look: none has R, W or X, or they are one shared file's pages in order,
   all past its end. false when unsure. */
static inline bool hp_no_access(uint32_t hp)
{
	if (PER_HPAGE == 1) {
		unsigned v = prot[hp], b = page_backing[hp];
		return !(v & (GP_R | GP_W | GP_X)) ||
		       ((v & GP_SHARED) && b && ((uint64_t)page_fpage[hp] << GPAGE_SHIFT) >= backings[b].size);
	}
	if (PER_HPAGE != 4)
		return false;
	uint32_t g = hp * 4, v;
	memcpy(&v, prot + g, 4);
	if (!(v & ((GP_R | GP_W | GP_X) * 0x01010101u)))
		return true;
	unsigned b = page_backing[g], f = page_fpage[g];
	return v == (v & 0xFF) * 0x01010101u && (v & GP_SHARED) && b && page_backing[g + 1] == b &&
	       page_backing[g + 2] == b && page_backing[g + 3] == b && page_fpage[g + 1] == f + 1 &&
	       page_fpage[g + 2] == f + 2 && page_fpage[g + 3] == f + 3 &&
	       ((uint64_t)f << GPAGE_SHIFT) >= backings[b].size;
}

/* set_entry for guest pages [first, first + n): whole host pages with no
   access whose entries are all NULL already are left alone. A task switch
   remaps the 512 MB application slot twice, and most of it is past the
   end of the task's file. */
static void set_entries(uint32_t first, uint32_t n)
{
	uint32_t end = first + n;
	for (uint32_t p = first; p < end;) {
		if ((p & 255) == 0 && p + 256 <= end && parked[p >> 8] && mb_no_access(p >> 8)) {
			p += 256;	/* parked, and stays so */
			continue;
		}
		if (p % PER_HPAGE == 0 && p + PER_HPAGE <= end) {
			uint32_t hp = p / PER_HPAGE;
			if (hp_no_access(hp)) {
				if (parked[p >> 8]) {
					p += PER_HPAGE;	/* parked: left as it is */
					continue;
				}
				if (!hp_null[hp]) {
					mb_flat[p >> 8] = 0;	/* (unpark would put the NULLs back as they are) */
					for (unsigned i = 0; i < PER_HPAGE; i++) {
						rd_pages[(p + i) >> 8][(p + i) & 255] = NULL;
						wr_pages[(p + i) >> 8][(p + i) & 255] = NULL;
					}
					hp_null[hp] = 1;
				}
				p += PER_HPAGE;
				continue;
			}
		}
		if (parked[p >> 8]) {
			uint8_t *r, *w;
			entry_for(p, &r, &w);
			if (r || w) {
				/* the whole megabyte worked out: on past it */
				unpark(p >> 8);
				uint32_t next = ((p >> 8) + 1) << 8;
				p = next < end ? next : end;
			} else
				p++;
			continue;
		}
		set_entry(p++);
	}
}

/* Map host pages [hp, hp + n) of blk: anonymous (fd < 0) or the file at
   off, then mirror them in Runway's view. */
static bool bmap(uint32_t hp, uint32_t n, int fd, off_t off)
{
	uint8_t *at = blk + ((uint64_t)hp << HPAGE_SHIFT);
	size_t len = (size_t)n << HPAGE_SHIFT;
#ifdef _WIN32
	/* the views are changed only by wg_place, before: a file's host pages
	   are the block's if their 64 KB step is that file's view, at the
	   matching place; anonymous ones are cleared, through Runway's view
	   (Tarmac's may refuse access), unless their step is a file's (whose
	   pages are then all unused: anything else made it anonymous) */
	(void)at;
	if (fd >= 0) {
		void *sec;
		uint32_t pad;
		uint64_t ss;
		if (!wg_on || !win_fd_section(fd, &sec, &pad, &ss))
			return false;
		for (uint32_t h = hp; h < hp + n; h++) {
			uint64_t so = (uint64_t)off + ((uint64_t)(h - hp) << 12) + pad;
			uint64_t step = so - ((uint64_t)(h % WG_PAGES) << 12);
			if (so < ((uint64_t)(h % WG_PAGES) << 12) || step & 0xFFFF ||
			    wg_desc[h / WG_PAGES] != ((uint32_t)fd << 16 | ((uint32_t)(step >> 16) + 1)))
				return false;
		}
		return true;
	}
	for (uint32_t h = hp; h < hp + n; h++) {
		if (!anon_used[h])
			continue;	/* still zero, as the section was made */
		if (g_anon) {
			/* the anonymous memory, in either kind of step; a run at once */
			uint32_t e = h + 1;
			while (e < hp + n && anon_used[e])
				e++;
			memset(g_anon + ((uint64_t)h << 12), 0, (size_t)(e - h) << 12);
			h = e - 1;
		} else if (!wg_desc[h / WG_PAGES])
			memset(g_base + ((uint64_t)h << 12), 0, 4096);
	}
	(void)len;
	(void)off;
	return true;
#endif
	if (mmap(at, len, PROT_READ | PROT_WRITE, fd < 0 ? MAP_PRIVATE | MAP_ANON | MAP_FIXED : MAP_SHARED | MAP_FIXED,
		 fd, fd < 0 ? 0 : off) == MAP_FAILED)
		return false;
#ifdef __APPLE__
	mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)(g_base + ((uint64_t)hp << HPAGE_SHIFT));
	vm_prot_t cur_p, max_p;
	kern_return_t k = mach_vm_remap(mach_task_self(), &dst, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
					mach_task_self(), (mach_vm_address_t)(uintptr_t)at, FALSE, &cur_p, &max_p,
					VM_INHERIT_NONE);
	if (k != KERN_SUCCESS)
		rw_fatal("mach_vm_remap of the guest's memory failed: %d", k);
#endif
	memset(hp_prot + hp, PROT_READ | PROT_WRITE, n);
	return true;
}

/* blk's protections for host pages [lo, hi): what all the guest pages in
   each allow. (Linux: one view, always readable and writable.) */
/* What host page hp of blk may allow: what all its guest pages allow. The
   usual cases (all PER_HPAGE pages the same and not a shared file's, or
   one file's pages in order, wholly inside it or wholly past its end)
   without looking at each page: refresh runs over the 512 MB slot at every
   task switch. */
static inline unsigned hp_want(uint32_t hp)
{
	uint32_t g = hp * PER_HPAGE;
	if (PER_HPAGE == 4) {
		uint32_t v;
		memcpy(&v, prot + g, 4);
		unsigned b0 = v & 0xFF;
		if (v == b0 * 0x01010101u && !(b0 & GP_INDIRECT)) {
			if (!(b0 & GP_R))
				return PROT_NONE;
			unsigned b = page_backing[g];
			if ((b0 & GP_SHARED) && b) {
				uint32_t f = page_fpage[g];
				if (page_backing[g + 3] != b || page_backing[g + 1] != b || page_backing[g + 2] != b ||
				    page_fpage[g + 1] != f + 1 || page_fpage[g + 2] != f + 2 || page_fpage[g + 3] != f + 3)
					goto slow;
				uint64_t size = backings[b].size;
				if (((uint64_t)f << GPAGE_SHIFT) >= size)
					return PROT_NONE;	/* all past the end */
				if (((uint64_t)(f + 3) << GPAGE_SHIFT) >= size)
					goto slow;
			}
			return (b0 & GP_W) ? (PROT_READ | PROT_WRITE) : PROT_READ;
		}
	}
slow:;
	unsigned want = PROT_READ | PROT_WRITE;
	for (unsigned i = 0; i < PER_HPAGE; i++) {
		unsigned gp = prot[g + i];
		if (!(gp & GP_R) || (gp & GP_INDIRECT) || past_end(g + i))
			want = PROT_NONE;
		else if (!(gp & GP_W))
			want &= ~(unsigned)PROT_WRITE;
	}
	return want;
}

/* blk's protections for host pages [lo, hi): what all the guest pages in
   each allow. (Linux: one view, always readable and writable.) */
static void refresh(uint32_t lo, uint32_t hi)
{
#ifndef __APPLE__
#ifdef _WIN32
	if (!win_flat)
#endif
	{
		(void)lo, (void)hi;
		return;
	}
#endif
	for (uint32_t hp = lo; hp < hi;) {
		unsigned want = hp_want(hp);
		uint32_t e = hp + 1;
		if (hp_prot[hp] == want) {
			hp = e;
			continue;
		}
		while (e < hi && hp_prot[e] != want && hp_want(e) == want)
			e++;
		mprotect(blk + ((uint64_t)hp << HPAGE_SHIFT), (size_t)(e - hp) << HPAGE_SHIFT, (int)want);
		memset(hp_prot + hp, (int)want, e - hp);
		set_entries(hp * PER_HPAGE, (e - hp) * PER_HPAGE);
		hp = e;
	}
}

static void refresh_range(gaddr a, uint64_t len)
{
	uint32_t lo = a >> HPAGE_SHIFT;
	uint64_t hi = (a + len + HPAGE - 1) >> HPAGE_SHIFT;
	refresh(lo, (uint32_t)(hi > NHPAGES ? NHPAGES : hi));
}

/* refresh for host pages [lo, hi) known to give no access now (hp_want
   PROT_NONE for each): those already PROT_NONE in blk, most of them at a
   task switch, are stepped over 8 at a time. */
static void refresh_none(uint32_t lo, uint32_t hi)
{
#ifndef __APPLE__
#ifdef _WIN32
	if (!win_flat)
#endif
	{
		(void)lo, (void)hi;
		return;
	}
#endif
	uint32_t hp = lo;
	while (hp < hi) {
		if (hp % 8 == 0 && hp + 8 <= hi && !rd64(hp_prot + hp)) {
			hp += 8;
			continue;
		}
		if (hp_prot[hp] == PROT_NONE) {
			hp++;
			continue;
		}
		uint32_t e = hp + 1;
		while (e < hi && hp_prot[e] != PROT_NONE)
			e++;
		mprotect(blk + ((uint64_t)hp << HPAGE_SHIFT), (size_t)(e - hp) << HPAGE_SHIFT, PROT_NONE);
		memset(hp_prot + hp, PROT_NONE, e - hp);
		set_entries(hp * PER_HPAGE, (e - hp) * PER_HPAGE);
		hp = e;
	}
}

/* refresh_range for a mapping just made over guest pages [first, first +
   n): the host pages wholly inside it whose guest pages all give no access
   (all of them for anonymous PROT_NONE, the file's pages past its end for a
   shared file: RISC OS on Linux maps the task's file over the whole 512 MB
   slot at each task switch, and the files are a few megabytes) by
   refresh_none, the rest by refresh. */
static void refresh_mapped(uint32_t first, uint32_t n, bool none, uint32_t first_past)
{
	uint32_t lo = first / PER_HPAGE, hi = (first + n + PER_HPAGE - 1) / PER_HPAGE;
	uint32_t in_lo = (first + PER_HPAGE - 1) / PER_HPAGE, in_hi = (first + n) / PER_HPAGE;
	/* the host pages from here on (wholly inside) give no access */
	uint32_t from = none ? in_lo : (first_past + PER_HPAGE - 1) / PER_HPAGE;
	if (from < in_lo)
		from = in_lo;
	if (from >= in_hi) {
		refresh(lo, hi);
		return;
	}
	refresh(lo, from);
	refresh_none(from, in_hi);
	refresh(in_hi, hi);
}

static unsigned indirect_logged;

/* Make host page hp right for the guest pages in it, after they changed. It
   is mapped from a file when every guest page mapped in it is a shared
   mapping of that file at the matching place (pages with nothing mapped
   don't matter: RISC OS maps application space a page at a time, as it is
   touched). Otherwise it is anonymous memory, and any shared pages in it
   are indirect. Returns true if the page was freshly made anonymous (so
   reads as zero). */
static bool settle(uint32_t hp)
{
	uint32_t first = hp * PER_HPAGE;
	unsigned b = 0;
	int64_t base = -1;		/* the file page at the host page's start */
	bool uniform = true, any = false;
	for (unsigned i = 0; i < PER_HPAGE && uniform; i++) {
		uint32_t p = first + i;
		if (!prot[p] || (!(prot[p] & (GP_R | GP_W | GP_X)) && !(prot[p] & GP_SHARED)))
			continue;	/* nothing to see in it: any memory will do */
		any = true;
		if (!(prot[p] & GP_SHARED) || !page_backing[p] || (int64_t)page_fpage[p] < i) {
			uniform = false;
			break;
		}
		int64_t f = (int64_t)page_fpage[p] - i;
		if (base < 0) {
			b = page_backing[p];
			base = f;
		} else if (page_backing[p] != b || f != base)
			uniform = false;
	}
	uniform = uniform && any && base % PER_HPAGE == 0;
	bool fresh = false;
	if (uniform) {
		uint32_t want = b << 20 | (uint32_t)(base / PER_HPAGE + 1);
		if (hp_file[hp] != want) {
			if (backings[b].fd_keep > 0 && bmap(hp, 1, backings[b].fd_keep, (off_t)base << GPAGE_SHIFT))
				hp_file[hp] = want;
			else
				uniform = false;
		}
	}
	if (!uniform && hp_file[hp]) {
		/* back to anonymous memory: the file's pages here become indirect */
		bmap(hp, 1, -1, 0);
		hp_file[hp] = 0;
		fresh = true;
	}
	for (unsigned i = 0; i < PER_HPAGE; i++) {
		uint32_t p = first + i;
		prot[p] &= ~GP_INDIRECT;
		if (!uniform && prot[p] && page_backing[p] && (prot[p] & GP_SHARED)) {
			uint64_t off = (uint64_t)page_fpage[p] << GPAGE_SHIFT;
			uint8_t *w = window(page_backing[p], off + GPAGE);
			page_ptr[p] = w ? w + off : NULL;
			if (w) {
				prot[p] |= GP_INDIRECT;
				if (indirect_logged++ < 5)
					rw_log("guest page %08x is indirect (file page %x)", p << GPAGE_SHIFT,
					       page_fpage[p]);
			} else
				rw_log("can't make a window onto %s", backings[page_backing[p]].name);
		}
		set_entry(p);
	}
	return fresh;
}

#ifdef __APPLE__
/* A fault in blk: Tarmac's, from native code, if it was a flat-map access
   (it then goes through the page tables); otherwise a real crash. */
uint64_t block_faults;
uint64_t mem_flat_faults(void) { return __atomic_load_n(&block_faults, __ATOMIC_RELAXED); }
uint32_t fault_count[1u << 18];
/* the host instructions faulting, for the slow-path log: a small table */
#define FPC 1024
static uintptr_t fpc_pc[FPC];
static uint32_t fpc_n[FPC], fpc_other;
static void fpc_note(uintptr_t pc)
{
	unsigned h = (unsigned)((pc >> 2) * 2654435761u) % FPC;
	for (int k = 0; k < 8; k++, h = (h + 1) % FPC) {
		if (fpc_pc[h] == pc) {
			fpc_n[h]++;
			return;
		}
		if (!fpc_pc[h]) {
			fpc_pc[h] = pc;
			fpc_n[h] = 1;
			return;
		}
	}
	fpc_other++;
}
void mem_fault_report(void)
{
	unsigned distinct = 0;
	uint64_t total = fpc_other;
	for (int i = 0; i < FPC; i++)
		if (fpc_pc[i])
			distinct++, total += fpc_n[i];
	rw_log("faulting host instructions: %u distinct (+%u not tracked), %llu faults", distinct, fpc_other,
	       (unsigned long long)total);
	for (int k = 0; k < 6; k++) {
		uint32_t best = 0;
		int bi = -1;
		for (int i = 0; i < FPC; i++)
			if (fpc_pc[i] && fpc_n[i] > best)
				best = fpc_n[i], bi = i;
		if (bi < 0)
			break;
		rw_log("  host pc %#lx: %u faults (insn %08x)", (unsigned long)fpc_pc[bi], best, *(uint32_t *)fpc_pc[bi]);
		fpc_n[bi] = 0;
	}
	memset(fpc_pc, 0, sizeof fpc_pc);
	memset(fpc_n, 0, sizeof fpc_n);
	fpc_other = 0;
	for (int k = 0; k < 12; k++) {
		uint32_t best = 0, bi = 0;
		for (uint32_t h = 0; h < (1u << 18); h++)
			if (fault_count[h] > best)
				best = fault_count[h], bi = h;
		if (!best)
			break;
		uint32_t g = bi * 4;
		rw_log("flat faults %u at %08x: prot %x %x %x %x fpage %x %x %x %x", best, bi << 14, prot[g], prot[g + 1], prot[g + 2], prot[g + 3], page_fpage[g], page_fpage[g + 1], page_fpage[g + 2], page_fpage[g + 3]);
		fault_count[bi] = 0;
	}
}
static void block_fault(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	uintptr_t resume;
	block_faults++;
	uintptr_t ga = (uintptr_t)si->si_addr - (uintptr_t)blk;
	if (ga < (1ull << 32))
		fault_count[ga >> 14]++;
	fpc_note((uintptr_t)uc->uc_mcontext->__ss.__pc);
	if (cur && tarmac_host_fault(cur->cpu, (uintptr_t)uc->uc_mcontext->__ss.__pc, &resume)) {
		uc->uc_mcontext->__ss.__pc = resume;
		return;
	}
	(void)si;
	signal(sig, SIG_DFL);	/* returns to the fault, which now ends the process */
}

#endif

#ifdef _WIN32
/* placeholders (VirtualAlloc2, MapViewOfFile3: Windows 10 1803 on), looked
   up at run time */
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif
typedef PVOID(WINAPI *va2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *mv3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *uv2_fn)(HANDLE, PVOID, ULONG);
static mv3_fn wg_mv3;
static uv2_fn wg_uv2;
static HANDLE wg_sec;			/* the guest's anonymous memory */

#define WG_PIECE 512u			/* steps in each of a view's first pieces (32 MB) */

/* a 4 GB view of section s, with the 64 KB after it reserved and never
   mapped: pieces of WG_PIECE steps, each a view of its own, so that steps
   can later be views of something else (wg_set) */
static uint8_t *win_view(HANDLE s, va2_fn va2, mv3_fn mv3)
{
	uint8_t *p = va2(NULL, NULL, (1ull << 32) + (64u << 10), MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
			 NULL, 0);
	if (!p)
		return NULL;
	const uint64_t piece = (uint64_t)WG_PIECE << 16;
	bool ok = true;
	/* each split takes a piece off the front of what is left, the last
	   split leaving the 64 KB guard */
	for (uint64_t o = 0; ok && o < (1ull << 32); o += piece)
		ok = VirtualFree(p + o, piece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
		     mv3(s, GetCurrentProcess(), p + o, o, piece, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
	if (!ok) {
		rw_log("guest memory: Windows refused a view's piece (error %lu)", GetLastError());
		for (uint64_t o = 0; o < (1ull << 32); o += piece)
			if (!wg_uv2 || !wg_uv2(GetCurrentProcess(), p + o, 0))
				VirtualFree(p + o, 0, MEM_RELEASE);
		VirtualFree(p + (1ull << 32), 0, MEM_RELEASE);
		return NULL;
	}
	return p;
}

static bool win_two_views(uint8_t **tarmac_view, uint8_t **runway_view)
{
	HMODULE k = GetModuleHandleW(L"kernelbase.dll");
	va2_fn va2 = k ? (va2_fn)(void *)GetProcAddress(k, "VirtualAlloc2") : NULL;
	mv3_fn mv3 = k ? (mv3_fn)(void *)GetProcAddress(k, "MapViewOfFile3") : NULL;
	wg_uv2 = k ? (uv2_fn)(void *)GetProcAddress(k, "UnmapViewOfFile2") : NULL;
	if (!va2 || !mv3 || !wg_uv2)
		return false;
	wg_mv3 = mv3;
	/* the guest's 4 GB, committed as the single view was */
	HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 1, 0, NULL);
	if (!s)
		return false;
	uint8_t *t = win_view(s, va2, mv3), *r = t ? win_view(s, va2, mv3) : NULL;
	if (!r) {
		if (t)
			UnmapViewOfFile(t);
		CloseHandle(s);
		return false;
	}
	*tarmac_view = t;
	*runway_view = r;
	wg_sec = s;	/* kept, for the pieces made again */
	g_anon = MapViewOfFile(s, FILE_MAP_ALL_ACCESS, 0, 0, 1ull << 32);
	for (uint32_t g = 0; g <= NWG; g += WG_PIECE)
		wg_start[g] = 1;
	const char *e = getenv("RUNWAY_WIN_FILE_VIEWS");
	wg_on = !(e && !strcmp(e, "0"));
	return true;
}

/* VirtualProtect for [a, a + l) of Tarmac's view, a piece at a time (a
   call can't cross from one view to the next); where a piece refuses
   (reserved pages of a memfd's section, never accessed), a page at a time */
static BOOL wg_protect(uint8_t *a, size_t l, DWORD np)
{
	DWORD old;
	uint64_t off = (uint64_t)(a - blk), end = off + l;
	if (blk == g_base || off >= (1ull << 32))
		return VirtualProtect(a, l, np, &old);
	BOOL all = TRUE;
	while (off < end) {
		uint32_t q = (uint32_t)(off >> 16) + 1;
		while (q < NWG && !wg_start[q])
			q++;
		uint64_t pe = (uint64_t)q << 16;
		if (pe > end)
			pe = end;
		if (!VirtualProtect(blk + off, pe - off, np, &old))
			for (uint64_t o = off; o < pe; o += 4096)
				if (!VirtualProtect(blk + o, 4096, np, &old))
					all = FALSE;
		off = pe;
	}
	return all;
}

/* steps [s, e) of both views, now placeholders, as the views wg_desc says
   (a run of the same kind: anonymous, or one file's steps in order) */
static void wg_map(uint32_t s, uint32_t e)
{
	if (s >= e)
		return;
	uint32_t d = wg_desc[s];
	HANDLE sec = wg_sec;
	uint64_t off = (uint64_t)s << 16;
	if (d) {
		void *fs;
		uint32_t pad;
		uint64_t ss;
		if (!win_fd_section((int)(d >> 16), &fs, &pad, &ss))
			rw_fatal("guest memory: file %u's section has gone", d >> 16);
		sec = fs;
		off = (uint64_t)((d & 0xFFFF) - 1) << 16;
	}
	for (int v = 0; v < 2; v++) {
		uint8_t *base = v ? g_base : blk;
		if (!wg_mv3(sec, GetCurrentProcess(), base + ((uint64_t)s << 16), off, (size_t)(e - s) << 16,
			    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0))
			rw_fatal("guest memory: Windows refused a view at %08x+%x (%s, error %lu)", s << 16, (e - s) << 16,
				 d ? "a file's" : "anonymous", GetLastError());
	}
}

/* Steps [g0, g1) of both views made desc0's (0 anonymous, else that file's
   steps from desc0 on): the pieces over them unmapped, the steps between
   their start s and end e made one placeholder, split at g0 and g1, and
   mapped again. [*ps, *pe) are the steps remapped (all of them read and
   write in Tarmac's view now). A fault in either view meanwhile waits
   (win_block_fault). */
static void wg_set(uint32_t g0, uint32_t g1, uint32_t desc0, uint32_t *ps, uint32_t *pe)
{
	uint32_t s = g0, e = g1;
	while (!wg_start[s])
		s--;
	while (!wg_start[e])
		e++;
	InterlockedIncrement(&wg_busy);
	unsigned pieces = 0;
	for (uint32_t p = s; p < e; pieces++) {
		uint32_t q = p + 1;
		while (!wg_start[q])
			q++;
		for (int v = 0; v < 2; v++)
			if (!wg_uv2(GetCurrentProcess(), (v ? g_base : blk) + ((uint64_t)p << 16), MEM_PRESERVE_PLACEHOLDER))
				rw_fatal("guest memory: Windows refused to unmap a piece at %08x (error %lu)", p << 16,
					 GetLastError());
		p = q;
	}
	for (int v = 0; v < 2; v++) {
		uint8_t *base = v ? g_base : blk;
		if (pieces > 1 && !VirtualFree(base + ((uint64_t)s << 16), (size_t)(e - s) << 16,
					       MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
			rw_fatal("guest memory: placeholders not joined (error %lu)", GetLastError());
		if (s < g0 && !VirtualFree(base + ((uint64_t)s << 16), (size_t)(g0 - s) << 16,
					   MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
			rw_fatal("guest memory: placeholder not split (error %lu)", GetLastError());
		if (g1 < e && !VirtualFree(base + ((uint64_t)g0 << 16), (size_t)(g1 - g0) << 16,
					   MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
			rw_fatal("guest memory: placeholder not split (error %lu)", GetLastError());
	}
	memset(wg_start + s, 0, e - s);
	wg_start[s] = wg_start[g0] = wg_start[g1] = 1;
	for (uint32_t g = g0; g < g1; g++)
		wg_desc[g] = desc0 ? desc0 + (g - g0) : 0;
	wg_map(s, g0);
	wg_map(g0, g1);
	wg_map(g1, e);
	InterlockedDecrement(&wg_busy);
	wg_views_changed += 1 + (s < g0) + (g1 < e);
	wg_steps_changed += g1 - g0;
	if (win_flat)
		memset(hp_prot + (uint64_t)s * WG_PAGES, PROT_READ | PROT_WRITE, (size_t)(e - s) * WG_PAGES);
	*ps = s;
	*pe = e;
}

/* What step g should be for its guest pages: one memfd's view (keep << 16 |
   its section's step + 1) when every page in use in it is that file's, at
   the place the step gives it, and some page is inside the file; as it is,
   if no page is in use, or none inside a file that it already is; else
   anonymous (0). */
static uint32_t wg_want(uint32_t g)
{
	uint32_t p0 = g * WG_PAGES;
	int keep = 0;
	uint32_t pad = 0;
	uint64_t ss = 0, step = 0;
	bool live = false, any = false;
	unsigned nfile = 0, nprivate = 0;
	for (unsigned i = 0; i < WG_PAGES; i++) {
		uint32_t p = p0 + i;
		unsigned v = prot[p], b = page_backing[p];
		if (!v)
			continue;
		if (!(v & GP_SHARED)) {
			/* private: indirect in a file's step (from g_anon) */
			if (!g_anon)
				return 0;
			nprivate++;
			continue;
		}
		if (!b || backings[b].fd_keep <= 0)
			return 0;
		nfile++;
		if (backings[b].fd_keep != keep) {
			void *sec;
			if (keep || !win_fd_section(backings[b].fd_keep, &sec, &pad, &ss))
				return 0;
			keep = backings[b].fd_keep;
		}
		uint64_t so = ((uint64_t)page_fpage[p] << GPAGE_SHIFT) + pad;
		if (so < ((uint64_t)i << 12))
			return 0;
		so -= (uint64_t)i << 12;
		if (any && so != step)
			return 0;
		step = so;
		any = true;
		live |= ((uint64_t)page_fpage[p] << GPAGE_SHIFT) < backings[b].size;
	}
	if (!any)
		return nprivate ? 0 : wg_desc[g];
	/* more of the file's pages than private ones: the file's (RISC OS on
	   Linux's shared libraries put a library's data, from their memfd, a
	   page at a time, beside private pages: Quake 3's faults were all on
	   the file's) */
	if (nprivate >= nfile)
		return 0;
	if ((step & 0xFFFF) || step + 0x10000 > ss || keep > 0xFFFF)
		return 0;
	uint32_t d = (uint32_t)keep << 16 | ((uint32_t)(step >> 16) + 1);
	/* none of its pages inside the file: left as it is (another task's
	   file's view, or anonymous). Its pages are refused anyway; a task
	   switch maps the new task's file over the 512 MB slot, and changing
	   the old task's steps there, then back, cost Quake 3 in a window
	   tens of GB of VirtualProtect in 5 s. A file growing into it changes
	   it then (mem_file_resized). */
	return live ? d : wg_desc[g];
}

/* Private pages in a file's step, [lo, hi): indirect, their memory the
   anonymous section's, through g_anon (the step's views show the file) */
static void wg_fix_private(uint32_t lo, uint32_t hi)
{
	for (uint32_t p = lo; p < hi; p++)
		if (wg_desc[p / WG_PAGES] && prot[p] && !(prot[p] & GP_SHARED)) {
			prot[p] |= GP_INDIRECT;
			page_ptr[p] = g_anon + ((uint64_t)p << 12);
			hp_file[p] = 0;
			set_entry(p);
		}
}

/* The 64 KB steps over guest pages [first, end) made what their pages want
   (wg_want), in runs; the pages of changed steps outside [keep_lo, keep_hi)
   settled again (direct in a file's step, else indirect): place() passes
   the pages it puts itself. Returns the steps remapped, [*lo, *hi), for a
   refresh after, or *lo == *hi. */
static void wg_place(uint32_t first, uint32_t end, uint32_t keep_lo, uint32_t keep_hi, uint32_t *lo, uint32_t *hi)
{
	uint32_t g0 = first / WG_PAGES, g1 = (end + WG_PAGES - 1) / WG_PAGES;
	*lo = *hi = 0;
	uint32_t rs = 0, rd = 0, prev = 0;
	bool in = false;
	for (uint32_t g = g0; g <= g1; g++) {
		uint32_t w = g < g1 ? wg_want(g) : 0;
		bool change = g < g1 && w != wg_desc[g];
		/* runs end at each WG_PIECE boundary too, so that no piece is ever
		   bigger than the first ones (32 MB): wg_set maps a whole piece
		   again, and Tarmac's view's protections over it, for any step of
		   it that changes (a task switch's 512 MB came to tens of GB of
		   VirtualProtect in 5 s) */
		if (in && (!change || g % WG_PIECE == 0 || (rd ? w != prev + 1 : w != 0))) {
			uint32_t s, e;
			wg_set(rs, g, rd, &s, &e);
			if (*lo == *hi)
				*lo = s, *hi = e;
			else {
				if (s < *lo)
					*lo = s;
				if (e > *hi)
					*hi = e;
			}
			/* the changed steps' pages: settled again where place won't */
			for (uint32_t h = rs * WG_PAGES; h < g * WG_PAGES; h++) {
				hp_file[h] = 0;
				if (h < keep_lo || h >= keep_hi)
					settle(h);
			}
			wg_fix_private(rs * WG_PAGES, g * WG_PAGES);
			in = false;
		}
		if (change && !in)
			in = true, rs = g, rd = w;
		prev = w;
	}
}


/* A fault in Tarmac's view: native code's flat-map access, which Tarmac
   sends the page tables' way; anything else goes on to the next handler. */
static LONG CALLBACK win_block_fault(EXCEPTION_POINTERS *e)
{
	uintptr_t resume;
	if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && wg_on) {
		/* in a view while wg_set changes its pieces: again once it has */
		uintptr_t fa = (uintptr_t)e->ExceptionRecord->ExceptionInformation[1];
		bool in_r = fa - (uintptr_t)g_base < (1ull << 32), in_t = fa - (uintptr_t)blk < (1ull << 32);
		if (in_r || in_t) {
			if (wg_busy) {
				while (wg_busy)
					SwitchToThread();
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			/* Runway's view is always readable and writable where
			   mapped: a fault there came just before wg_set ended */
			MEMORY_BASIC_INFORMATION mi;
			if (in_r && VirtualQuery((void *)fa, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
			    mi.Protect == PAGE_READWRITE)
				return EXCEPTION_CONTINUE_EXECUTION;
		}
	}
	if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !cur ||
	    !tarmac_host_fault(cur->cpu, (uintptr_t)WIN_CTX_PC(e->ContextRecord), &resume))
		return EXCEPTION_CONTINUE_SEARCH;
	win_block_faults++;
	uintptr_t ga = (uintptr_t)e->ExceptionRecord->ExceptionInformation[1] - (uintptr_t)blk;
	if (ga < (1ull << 32))
		win_fault_hp[ga >> 16]++, win_fault_gp[ga >> 12]++;
	win_fault_pc((uintptr_t)WIN_CTX_PC(e->ContextRecord));
	if ((win_block_faults & 4095) == 0)
		win_flat_stats(0, 0);
	WIN_CTX_PC(e->ContextRecord) = resume;
	return EXCEPTION_CONTINUE_EXECUTION;
}

/* the 6 host pages with most faults since the last time, with their guest
   pages' protections (GP_*; an I where indirect) */
static void win_fault_pages_log(void)
{
	for (int k = 0; k < 6; k++) {
		uint32_t best = 0, bi = 0;
		for (uint32_t h = 0; h < (1u << 16); h++)
			if (win_fault_hp[h] > best)
				best = win_fault_hp[h], bi = h;
		if (!best)
			break;
		char ps[16 * 3 + 1], *q = ps;
		for (unsigned i = 0; i < 16; i++)
			q += sprintf(q, "%x%s", prot[bi * 16 + i] & 0xF, (prot[bi * 16 + i] & GP_INDIRECT) ? "I " : " ");
		rw_log("  faults %u at %08x (want %u, have %u): %s", best, bi << 16, hp_want(bi), hp_prot[bi], ps);
		char cs[16 * 11 + 1];
		q = cs;
		for (unsigned i = 0; i < 16; i++)
			q += sprintf(q, "%u ", win_fault_gp[bi * 16 + i]);
		rw_log("    by page: %s", cs);
		win_fault_hp[bi] = 0;
	}
	memset(win_fault_hp, 0, sizeof win_fault_hp);
	memset(win_fault_gp, 0, sizeof win_fault_gp);
	unsigned distinct = 0, over2 = 0;
	uint32_t top = 0;
	for (int i = 0; i < WFPC; i++)
		if (wfpc_pc[i]) {
			distinct++;
			over2 += wfpc_n[i] > 2;
			if (wfpc_n[i] > top)
				top = wfpc_n[i];
		}
	rw_log("  faulting host instructions: %u distinct (%u faulted more than twice, the most %u times; %u not tracked)",
	       distinct, over2, top, wfpc_other);
	memset(wfpc_pc, 0, sizeof wfpc_pc);
	memset(wfpc_n, 0, sizeof wfpc_n);
	wfpc_other = 0;
}
#endif

void mem_init(void)
{
	size_t size = (1ull << 32) + (64u << 10);
#ifdef _WIN32
	/* protections per 4 KB page, the guest's own size (Tarmac's view is the
	   flat map's: a 64 KB page refused for one unmapped or shared 4 KB page in
	   it cost Quake 3 a fault for each of 100,000 instructions); files are
	   never mapped into the block on Windows (views start at 64 KB) */
	hp_shift = 12;
#else
	hp_shift = (unsigned)__builtin_ctzl((unsigned long)sysconf(_SC_PAGESIZE));
#endif
#ifdef _WIN32
	if (hp_shift != 12)
#else
	if (hp_shift < 14 || hp_shift > 16)
#endif
		rw_fatal("the host's pages are %ld bytes: this back end takes 16 KB to 64 KB", sysconf(_SC_PAGESIZE));
	for (int mb = 0; mb < 4096; mb++) {
		rd_top[mb] = rd_pages[mb];
		wr_top[mb] = wr_pages[mb];
	}
#ifdef _WIN32
	/* With the flat map asked for (the native engine), two views of one
	   section, as macOS has: Tarmac's (blk), whose protections follow the
	   guest's once Tarmac takes it as its flat map, and Runway's (g_base),
	   always readable and writable; each with 64 KB never mapped after it.
	   Otherwise, or where Windows lacks placeholders (before 10 1803), one
	   view, readable and writable. */
	if (opt.flat_map && opt.engine == TARMAC_ENGINE_NATIVE && win_two_views(&blk, &g_base)) {
		rw_log("guest memory: two views (Tarmac's at %p, Runway's at %p)", (void *)blk, (void *)g_base);
		/* faults in the views: Tarmac's flat map's, and any while wg_set
		   changes them */
		AddVectoredExceptionHandler(1, win_block_fault);
	} else
		g_base = blk = win_reserve_block(size);
	if (!blk)
		rw_fatal("can't reserve 4 GB for the guest");
	memset(hp_prot, 3, sizeof hp_prot);
	rw_log(wg_on ? "Windows maps files in 64 KB steps: a memfd's steps are mapped into the guest's memory, "
		       "its other shared pages go through windows"
		     : "Windows maps files in 64 KB steps: the guest's shared pages go through windows");
#elif !defined(__APPLE__)
	/* one view, readable and writable; the 64 KB after it never mapped */
	void *v = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (v == MAP_FAILED)
		rw_fatal("can't reserve 4 GB for the guest: %s", strerror(errno));
	g_base = blk = v;
	mprotect(g_base + (1ull << 32), 64u << 10, PROT_NONE);
	memset(hp_prot, PROT_READ | PROT_WRITE, sizeof hp_prot);
	rw_log("the host's pages are %u KB: the guest's 4 KB pages are packed into them", HPAGE >> 10);
#else
	void *b = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	void *v = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	if (b == MAP_FAILED || v == MAP_FAILED)
		rw_fatal("can't reserve 4 GB for the guest: %s", strerror(errno));
	blk = b;
	g_base = v;
	mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)v;
	vm_prot_t cur_p, max_p;
	if (mach_vm_remap(mach_task_self(), &dst, 1ull << 32, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
			  (mach_vm_address_t)(uintptr_t)b, FALSE, &cur_p, &max_p, VM_INHERIT_NONE) != KERN_SUCCESS)
		rw_fatal("can't mirror the guest's memory");
	mprotect(g_base, 1ull << 32, PROT_READ | PROT_WRITE);
	/* nothing mapped yet: blk refuses everything; the 64 KB after both
	   views are never mapped (for tarmac_set_flat_map_guarded) */
	mprotect(blk, size, PROT_NONE);
	mprotect(g_base + (1ull << 32), 64u << 10, PROT_NONE);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = block_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
#endif
}

void *mem_code_ptr(gaddr a) { return B(a); }

void mem_attach(tarmac *cpu)
{
	if (!tarmac_set_physical_map(cpu, &phys_map))
		rw_fatal("tarmac_set_physical_map refused");
#ifdef __APPLE__
	if (opt.flat_map && opt.engine == TARMAC_ENGINE_NATIVE) {
		if (!tarmac_set_flat_map(cpu, blk, 0) || !tarmac_set_flat_map_guarded(cpu, true))
			rw_log("Tarmac refused the flat map: memory goes through the page tables");
	}
#elif defined(_WIN32)
	/* Tarmac's view (a view of its own) as its flat map, where this Tarmac
	   has it for x86-64. The first processor to take it turns on the view's
	   protections: every host page set to what its guest pages allow. */
	if (opt.flat_map && opt.engine == TARMAC_ENGINE_NATIVE && blk != g_base) {
		if (!tarmac_set_flat_map(cpu, blk, 0)) {
			static bool said;
			if (!said)
				rw_log("Tarmac refused the flat map: memory goes through the page tables");
			said = true;
		} else {
			tarmac_set_flat_map_guarded(cpu, true);
			if (getenv("RUNWAY_FLAT_STATS"))
				rw_log("flat map: set for a new processor (thread %d)", cur ? (int)cur->tid : -1);
			if (!win_flat) {
				if (blk == g_base)
					AddVectoredExceptionHandler(1, win_block_fault);
				win_flat = true;
				memset(hp_prot, PROT_READ | PROT_WRITE, sizeof hp_prot);
				refresh(0, NHPAGES);
				rw_log("guest memory: Tarmac's flat map, its view's pages as the guest's");
			}
		}
	}
#endif
}


static bool range_free(uint32_t first, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		if (prot[first + i])
			return false;
	return true;
}

static uint32_t find_free(uint32_t n)
{
	uint32_t lo = MMAP_MIN >> GPAGE_SHIFT, hi = MMAP_BASE >> GPAGE_SHIFT, run = 0;
	for (uint32_t p = hi; p-- > lo;) {
		run = prot[p] ? 0 : run + 1;
		if (run == n)
			return p;
	}
	run = 0;
	for (uint32_t p = UNMAPPED_BASE >> GPAGE_SHIFT; p < (KUSER_PAGE >> GPAGE_SHIFT); p++) {
		run = prot[p] ? 0 : run + 1;
		if (run == n)
			return p - n + 1;
	}
	return 0;
}

static unsigned gprot(uint32_t p)
{
	return GP_MAPPED | ((p & A_PROT_READ) ? GP_R : 0) | ((p & A_PROT_WRITE) ? GP_W : 0) |
	       ((p & A_PROT_EXEC) ? GP_X : 0);
}

static uint8_t *page_host(uint32_t p);

/* Put pages [first, first + n) in place, already set in prot[] and the
   backing arrays; zero those that are new anonymous memory (anon). */
static void place(uint32_t first, uint32_t n, bool anon)
{
	uint32_t end = first + n;
	uint32_t hp = first / PER_HPAGE, hp_end = (end + PER_HPAGE - 1) / PER_HPAGE;
#ifdef _WIN32
	/* the 64 KB steps over the pages first: a file's, or anonymous */
	uint32_t wlo = 0, whi = 0;
	if (wg_on)
		wg_place(first, end, first, end, &wlo, &whi);
#endif
	/* once a file's run fails to map (always on Windows), the pages after
	   it aren't tried again: that would be quadratic in the run's length */
	bool file_failed = false;
	for (; hp < hp_end; hp++) {
		uint32_t a = hp * PER_HPAGE;
		bool whole = a >= first && a + PER_HPAGE <= end;
		if (anon && whole) {
			/* whole host pages of new anonymous memory (or of nothing):
			   fresh pages, which read as zero */
			uint32_t run_end = hp + 1;
			while (run_end < hp_end && run_end * PER_HPAGE + PER_HPAGE <= end)
				run_end++;
			bmap(hp, run_end - hp, -1, 0);
			memset(hp_file + hp, 0, (run_end - hp) * sizeof *hp_file);
			for (uint32_t q = hp * PER_HPAGE; q < run_end * PER_HPAGE; q++)
				prot[q] &= ~GP_INDIRECT;
			set_entries(hp * PER_HPAGE, (run_end - hp) * PER_HPAGE);
			hp = run_end - 1;
			continue;
		}
		if (!anon && !file_failed && whole && prot[a] && (prot[a] & GP_SHARED) && page_backing[a] &&
		    page_fpage[a] % PER_HPAGE == 0 && backings[page_backing[a]].fd_keep > 0) {
			/* whole host pages of one file, in order: one mapping for the run */
			unsigned b = page_backing[a];
			uint32_t run_end = hp + 1;
			while (run_end < hp_end && run_end * PER_HPAGE + PER_HPAGE <= end)
				run_end++;
			if (bmap(hp, run_end - hp, backings[b].fd_keep, (off_t)page_fpage[a] << GPAGE_SHIFT)) {
				uint32_t f0 = page_fpage[a] / PER_HPAGE + 1;
				for (uint32_t h = hp; h < run_end; h++)
					hp_file[h] = b << 20 | (f0 + (h - hp));
				for (uint32_t q = hp * PER_HPAGE; q < run_end * PER_HPAGE; q++)
					prot[q] &= ~GP_INDIRECT;
				set_entries(hp * PER_HPAGE, (run_end - hp) * PER_HPAGE);
				hp = run_end - 1;
				continue;
			}
			file_failed = true;
		}
#ifdef _WIN32
		if (!anon && PER_HPAGE == 1 && past_end(a)) {
			/* a run of the file's pages wholly past its end: no entries
			   (entry_for), so nothing to settle until the file reaches
			   them (mem_file_resized settles them then). A task switch
			   maps a task's file of a few MB over the 512 MB slot, and
			   settling each page (a window pointer, and a page cleared
			   where the step had been another file's) was a quarter of
			   Quake 3's guest thread on RoWin. */
			uint32_t e = hp + 1;
			while (e < hp_end && e < end && past_end(e))
				e++;
			for (uint32_t q = hp; q < e; q++)
				prot[q] &= ~GP_INDIRECT;
			set_entries(hp, e - hp);
			hp = e - 1;
			continue;
		}
#endif
		bool fresh = settle(hp);
		if (anon && !fresh && !hp_file[hp])
			for (uint32_t p = a; p < a + PER_HPAGE; p++)
				if (p >= first && p < end)
#ifdef _WIN32
					if (anon_used[p])
						memset(ANON_MEM(p), 0, GPAGE);
#else
					memset(G(p << GPAGE_SHIFT), 0, GPAGE);
#endif
	}
#ifdef _WIN32
	memset(anon_used + first, 1, end - first);
	if (wg_on)
		wg_fix_private(first, end);
	/* the steps remapped: Tarmac's view's protections set again */
	if (whi > wlo)
		refresh(wlo * WG_PAGES, whi * WG_PAGES);
#endif
}

/* a clock for timing slow mappings */
static uint64_t mm_ticks(void)
{
#ifdef _WIN32
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (uint64_t)t.QuadPart;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static uint64_t mm_tick_hz(void)
{
#ifdef _WIN32
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	return (uint64_t)f.QuadPart;
#else
	return 1000000000u;
#endif
}

/* RUNWAY_MAP_TRACE=FILE: every mapping change, "SECONDS OP ADDRESS LENGTH
   PROT FLAGS BACKING SIZE OFFSET" (OP m mmap, u munmap, p mprotect), for
   measuring what a task switch asks for */
static void map_trace(char op, gaddr a, uint32_t len, uint32_t p, uint32_t flags, unsigned b, uint64_t size,
		      uint64_t off)
{
	static FILE *f;
	static int state;
	if (!state) {
		const char *t = getenv("RUNWAY_MAP_TRACE");
		f = t ? fopen(t, "w") : NULL;
		state = 1;
	}
	if (!f)
		return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(f, "%.6f %c %08x %x %x %x %u %llx %llx\n", ts.tv_sec + ts.tv_nsec / 1e9, op, a, len, p, flags, b,
		(unsigned long long)size, (unsigned long long)off);
}

/* ---- files no longer used ---- */

/* Each file mapped is kept (keep_fd), for its window and its place here. RISC
   OS on Linux makes several memory files for each program run (an FFmpeg: 13,
   or 110 with MWC), and keeping them all kept their memory too, until there
   was none left, or no more entries. So after every FILES_EACH new ones, those
   nothing uses are let go: no page of the guest's from them and no descriptor
   of the guest's open on them. (One it does have open, a task's paged out, is
   mapped again soon, with its code still translated.) They go at the second
   look running that finds them so, well after anything was still using a
   pointer to their memory. */
#ifndef FILES_EACH		/* (1 for a stress test) */
#define FILES_EACH 16
#endif

/* this process's memory: entries whose files its pages come from */
static void files_used(bool *used)
{
	for (uint32_t p = 0; p < NPAGES; p += 4) {
		if (!rd64(page_backing + p))
			continue;
		for (uint32_t q = p; q < p + 4; q++)
			used[page_backing[q]] = true;
	}
}

/* and host pages still mapped from files that are going, where the guest has
   nothing of theirs now: anonymous again */
static void files_unmap(const bool *going)
{
#ifdef _WIN32
	static uint8_t keep_going[1u << 16];	/* (under mem_lock) */
	memset(keep_going, 0, sizeof keep_going);
	for (unsigned b = 1; b < nbackings; b++)
		if (going[b] && backings[b].fd_keep > 0 && backings[b].fd_keep < 1 << 16)
			keep_going[backings[b].fd_keep] = 1;
	for (uint32_t g = 0; wg_on && g < NWG;) {
		if (!wg_desc[g] || !keep_going[wg_desc[g] >> 16]) {
			g++;
			continue;
		}
		uint32_t e = g + 1, s0, e0;
		while (e < NWG && e % WG_PIECE && wg_desc[e] && keep_going[wg_desc[e] >> 16])
			e++;
		wg_set(g, e, 0, &s0, &e0);
		for (uint32_t h = g * WG_PAGES; h < e * WG_PAGES; h++) {
			hp_file[h] = 0;
			settle(h);
		}
		refresh(s0 * WG_PAGES, e0 * WG_PAGES);
		g = e;
	}
	for (uint32_t hp = 0; hp < NHPAGES; hp++)
		if (hp_file[hp] && going[hp_file[hp] >> 20])
			hp_file[hp] = 0;
#else
	for (uint32_t hp = 0; hp < NHPAGES;) {
		if (!hp_file[hp] || !going[hp_file[hp] >> 20]) {
			hp++;
			continue;
		}
		uint32_t e = hp + 1;
		while (e < NHPAGES && hp_file[e] && going[hp_file[e] >> 20])
			e++;
		bmap(hp, e - hp, -1, 0);
		memset(hp_file + hp, 0, (e - hp) * sizeof *hp_file);
		set_entries(hp * PER_HPAGE, (e - hp) * PER_HPAGE);
		refresh(hp, e);
		hp = e;
	}
#endif
}

static void files_collect(void)
{
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
	static bool used[NBACKINGS], going[NBACKINGS];
	static unsigned total;
	pthread_mutex_lock(&one);
	pthread_mutex_lock(&mem_lock);
	if (files_new < FILES_EACH) {
		pthread_mutex_unlock(&mem_lock);
		pthread_mutex_unlock(&one);
		return;
	}
	files_new = 0;
	memset(used, 0, sizeof used);
	memset(going, 0, sizeof going);
	files_used(used);
#ifdef _WIN32
	for (unsigned b = 1; b < nbackings; b++)
		if (backings[b].fd_keep > 0 && !win_fd_keep_only(backings[b].fd_keep))
			used[b] = true;
#else
	/* the guest's descriptors (Runway's own are from 512 up; one of the
	   guest's there would only cost its file a new entry) */
	for (int fd = 0; fd < 512; fd++) {
		uint64_t dev, ino, size;
		if (!file_ident(fd, &dev, &ino, &size))
			continue;
		for (unsigned b = 1; b < nbackings; b++)
			if (backings[b].dev == dev && backings[b].ino == ino)
				used[b] = true;
	}
#endif
	unsigned n = 0;
	for (unsigned b = 1; b < nbackings; b++) {
		struct backing *k = &backings[b];
		if (k->gone)
			continue;
		going[b] = !used[b] && k->idle;
		k->idle = !used[b];
		n += going[b];
		if (going[b])	/* (not found again: a descriptor on its way in a message) */
			k->dev = k->ino = UINT64_MAX;
	}
	if (n)
		files_unmap(going);
	pthread_mutex_unlock(&mem_lock);
	/* Tarmac's code from their windows, whose addresses another file's may
	   have next. (Nothing finds these entries now.) */
	for (unsigned b = 1; n && b < nbackings; b++) {
		struct backing *k = &backings[b];
		if (!going[b])
			continue;
		if (k->window)
			threads_invalidate_host(k->window, (uint32_t)(k->size < k->window_size ? k->size : k->window_size));
#ifdef _WIN32
		if (k->fd_keep > 0)
			win_fd_unkeep(k->fd_keep);
#else
		if (k->window)
			munmap(k->window, k->window_size);
		for (struct oldwin *o = k->old; o; o = o->next)
			munmap(o->at, o->size);
		if (k->fd_keep > 0)
			close(k->fd_keep);
#endif
	}
	pthread_mutex_lock(&mem_lock);
	unsigned left = 0;
	for (unsigned b = 1; b < nbackings; b++) {
		struct backing *k = &backings[b];
		if (going[b]) {
			for (struct oldwin *o = k->old, *next; o; o = next) {
				next = o->next;
				free(o);
			}
			*k = (struct backing){ .code_ver = k->code_ver, .gone = true, .dev = UINT64_MAX, .ino = UINT64_MAX };
		}
		left += !k->gone;
	}
	pthread_mutex_unlock(&mem_lock);
	if (n && total / 1000 != (total + n) / 1000)
		rw_log("%u files no longer used let go so far, %u held", total + n, left);
	total += n;
	pthread_mutex_unlock(&one);
}

int64_t mem_mmap(gaddr addr, uint32_t len, uint32_t p, uint32_t flags, int fd, uint64_t offset)
{
	if (len == 0)
		return -EINVAL;
	if (!(flags & A_MAP_ANONYMOUS) && __atomic_load_n(&files_new, __ATOMIC_RELAXED) >= FILES_EACH)
		files_collect();
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	uint32_t n = (uint32_t)(len64 >> GPAGE_SHIFT);
	uint32_t type = flags & A_MAP_TYPE;
	if (type != A_MAP_SHARED && type != A_MAP_PRIVATE && type != 3)
		return -EINVAL;
	if (offset & (GPAGE - 1))
		return -EINVAL;
	bool anon = (flags & A_MAP_ANONYMOUS) != 0;
	uint64_t f_dev = 0, f_ino = 0, f_size = 0, f_ver = 0;
	if (!anon && !file_ident_ver(fd, &f_dev, &f_ino, &f_size, &f_ver))
		return -EBADF;
	if (!code_id && !(code_id = calloc(NPAGES, sizeof *code_id)))
		return -ENOMEM;

	pthread_mutex_lock(&mem_lock);
	uint32_t first;
	if (flags & (A_MAP_FIXED | A_MAP_FIXED_NOREPLACE)) {
		if (addr & (GPAGE - 1) || (uint64_t)addr + len64 > KUSER_PAGE || addr < MMAP_MIN) {
			pthread_mutex_unlock(&mem_lock);
			return addr & (GPAGE - 1) ? -EINVAL : -ENOMEM;
		}
		first = addr >> GPAGE_SHIFT;
		if ((flags & A_MAP_FIXED_NOREPLACE) && !(flags & A_MAP_FIXED) && !range_free(first, n)) {
			pthread_mutex_unlock(&mem_lock);
			return -EEXIST;
		}
	} else {
		addr &= ~(GPAGE - 1);
		if (addr >= MMAP_MIN && (uint64_t)addr + len64 <= KUSER_PAGE && range_free(addr >> GPAGE_SHIFT, n))
			first = addr >> GPAGE_SHIFT;
		else if (!(first = find_free(n))) {
			pthread_mutex_unlock(&mem_lock);
			return -ENOMEM;
		}
	}
	gaddr at = first << GPAGE_SHIFT;
	bool had = !range_free(first, n);
	bool shared_file = !anon && type != A_MAP_PRIVATE;
	unsigned b = 0;
	if (!anon) {
		char name[120] = "";
#ifdef __APPLE__
		if (fcntl(fd, F_GETPATH, name) < 0)
			name[0] = 0;
#elif defined(_WIN32)
		win_fd_name(fd, name, sizeof name);
#else
		char lnk[40];
		snprintf(lnk, sizeof lnk, "/proc/self/fd/%d", fd);
		ssize_t nl = readlink(lnk, name, sizeof name - 1);
		name[nl > 0 ? nl : 0] = 0;
#endif
		b = backing_of(f_dev, f_ino, name);
		if (b)
			backings[b].size = f_size;
		if (shared_file)
			keep_fd(b, fd);
#ifdef _WIN32
		if (shared_file && b && backings[b].fd_keep > 0)
			win_fd_align(backings[b].fd_keep, (uint32_t)(at - (uint32_t)offset));
#endif
	}
	map_trace('m', at, (uint32_t)len64, p, flags, b, b ? backings[b].size : 0, offset);
	for (uint32_t i = 0; i < n; i++) {
		prot[first + i] = (uint8_t)(gprot(p) | (shared_file ? GP_SHARED : 0));
		page_backing[first + i] = (uint16_t)(shared_file ? b : 0);
		page_fpage[first + i] = shared_file ? (uint32_t)(offset >> GPAGE_SHIFT) + i : 0;
	}
	/* a private file mapping is a copy: anonymous memory with the file's
	   contents. Anonymous PROT_NONE: nothing to put in place until it is
	   made accessible. */
	uint64_t mt0 = mm_ticks();
	if (anon && !(p & (A_PROT_READ | A_PROT_WRITE | A_PROT_EXEC))) {
		for (uint32_t i = 0; i < n; i++) {
			stale[first + i] = 1;
			prot[first + i] &= ~GP_INDIRECT;
		}
		park_range(first, n);
		set_entries(first, n);
	} else {
		memset(stale + first, 0, n);
		place(first, n, !shared_file);
	}
	if (!anon && !shared_file) {
#ifdef _WIN32
		ssize_t r = 0;
		if (mem_direct(at, len))
			r = win_fd_pread(fd, G(at), len, offset);
		else
			for (uint32_t i = 0; i < n; i++)	/* a page at a time: some are indirect */
				win_fd_pread(fd, page_host(first + i), GPAGE, offset + ((uint64_t)i << GPAGE_SHIFT));
#else
		ssize_t r = pread(fd, G(at), len, (off_t)offset);
#endif
		(void)r;
		for (uint32_t i = 0; i < n; i++)
			page_backing[first + i] = (uint16_t)b, page_fpage[first + i] = (uint32_t)(offset >> GPAGE_SHIFT) + i;
	}
	uint64_t mt1 = mm_ticks();
	runs_uniform(first, n);
	{
		bool none = anon ? !(p & (A_PROT_READ | A_PROT_WRITE | A_PROT_EXEC)) : false;
		/* a shared file's first page past its end */
		uint32_t past = first + n;
		if (shared_file && b) {
			uint64_t fp = (backings[b].size + GPAGE - 1) >> GPAGE_SHIFT, op = offset >> GPAGE_SHIFT;
			past = fp <= op ? first : fp - op < n ? first + (uint32_t)(fp - op) : first + n;
		}
		refresh_mapped(first, n, none, past);
	}
	/* Indirect pages (on Windows a shared file's always are; on macOS
	   where a mapping isn't 16 KB aligned): Tarmac's tables point into the
	   file's window, so its code for them is keyed by the window's
	   addresses, which the block's invalidation below misses. That part of
	   the window is invalidated each time the file is mapped, as the block
	   is: a task's code is checked again when the task comes back (revived
	   if its words are unchanged), whatever changed its file meanwhile,
	   and code from another file whose window was at the same addresses
	   before can't be entered. */
	uint8_t *view = NULL;
	uint64_t view_len = 0;
	if (shared_file && b && backings[b].window && offset < backings[b].window_size) {
		view = backings[b].window + offset;
		view_len = backings[b].window_size - offset;
		if (view_len > len64)
			view_len = len64;
	}
	/* which pages' code goes (code_id): a shared file's pages whose
	   identity differs from what Tarmac may hold for them; else all, as a
	   replaced page's, unless the new mapping is anonymous PROT_NONE */
	enum { MAXRUN = 16 };
	struct { uint32_t i, n; } run[MAXRUN];
	int nrun = 0;
	uint32_t code_in = n;
	bool every = !shared_file || !b;
	if (!every) {
		struct backing *bk = &backings[b];
		int64_t d = (int64_t)at - (int64_t)offset;
		if (!bk->home_set)
			bk->home = d, bk->home_set = true;
		else if (bk->home != d)
			bk->aliased = true;
		if (f_ver != bk->seen_ver || bk->window != bk->seen_window) {
			bk->code_ver++;
			bk->seen_ver = f_ver;
			bk->seen_window = bk->window;
		}
		static int on = -1;	/* RUNWAY_CODE_ID=0: invalidate it all, as before */
		if (on < 0) {
			const char *e = rw_getenv("RUNWAY_CODE_ID");
			on = !e ? 1 : *e == '0' ? 0 : *e == '2' ? 2 : 1;
		}
		bool known = on && !bk->aliased && f_ver != UINT64_MAX && b < 0x8000 &&
			     (offset >> GPAGE_SHIFT) + n <= 0x1000000;
		/* pages past the file's end can't be entered (they fault) and keep
		   what they had: the task before's code survives a small task's
		   turn. mem_file_resized invalidates them when the file reaches
		   them. */
		uint64_t fpages = (bk->size + GPAGE - 1) >> GPAGE_SHIFT, op = offset >> GPAGE_SHIFT;
		uint32_t in = fpages <= op ? 0 : fpages - op < n ? (uint32_t)(fpages - op) : n;
		code_in = in;
		for (uint32_t i = 0; i < in; i++) {
			uint32_t pg = first + i;
			uint64_t id = known ? ((prot[pg] & GP_INDIRECT) ? 1ull << 63 : 0) | (uint64_t)b << 48 |
						      (uint64_t)(bk->code_ver & 0xFFFFFF) << 24 |
						      ((offset >> GPAGE_SHIFT) + i)
					    : 0;
			bool changed = !id || code_id[pg] != id;
			code_id[pg] = id;
			if (!changed)
				continue;
			if (nrun && run[nrun - 1].i + run[nrun - 1].n == i)
				run[nrun - 1].n++;
			else if (nrun < MAXRUN)
				run[nrun++] = (typeof(run[0])){ i, 1 };
			else {
				every = true;
				break;
			}
		}
		if (every)
			code_id_forget(first, n);
		if (!every && in < n)
			__atomic_add_fetch(&code_kept_pages, n - in, __ATOMIC_RELAXED);
		if (on == 2) {	/* RUNWAY_CODE_ID=2: each file mapping's outcome, in the log */
			char rs[200] = "";
			for (int k = 0, o = 0; k < nrun && k < 6 && o < 180; k++)
				o += snprintf(rs + o, sizeof rs - o, " %x+%x", first + run[k].i, run[k].n);
			rw_log("code id: %08x+%x file %u (%s) off %llx ver %u%s%s%s, %d runs:%s", (unsigned)at,
			       (unsigned)len64, b, bk->name, (unsigned long long)offset, bk->code_ver,
			       bk->aliased ? " aliased" : "", f_ver == UINT64_MAX ? " host view" : "",
			       every ? " ALL" : "", nrun, rs);
		}
	} else if (!(anon && !(p & (A_PROT_READ | A_PROT_WRITE | A_PROT_EXEC))))
		code_id_forget(first, n);
	uint64_t mt2 = mm_ticks();
	pthread_mutex_unlock(&mem_lock);
	if (view && every)
		threads_invalidate_host(view, (uint32_t)view_len);
	else if (view)
		for (int k = 0; k < nrun; k++) {
			uint64_t o = (uint64_t)run[k].i << GPAGE_SHIFT, l = (uint64_t)run[k].n << GPAGE_SHIFT;
			if (o < view_len)
				threads_invalidate_host(view + o, (uint32_t)(o + l > view_len ? view_len - o : l));
		}
	uint64_t mt3 = mm_ticks();
	/* Replaced pages: their translated code goes, except when the new
	   mapping is anonymous PROT_NONE (RISC OS on Linux empties the
	   application slot this way at every task switch, before mapping the
	   next task's file, which invalidates). Nothing runs from a page with
	   no read entry, so its old code can't be entered; making the pages
	   executable again (mprotect, or a mapping over them) invalidates.
	   Safe while Runway doesn't call tarmac_set_code_maps_said, whose
	   direct links skip the page check. */
	bool empty = anon && !(p & (A_PROT_READ | A_PROT_WRITE | A_PROT_EXEC));
	if (had && !empty && every)
		threads_invalidate_code(at, (uint32_t)len64);
	else if (had && !empty) {
		uint32_t kept = n;	/* (past the file's end: counted above) */
		for (int k = 0; k < nrun; k++) {
			threads_invalidate_code(at + (run[k].i << GPAGE_SHIFT), run[k].n << GPAGE_SHIFT);
			kept -= run[k].n;
		}
		__atomic_add_fetch(&code_kept_pages, kept - (n - code_in), __ATOMIC_RELAXED);
		__atomic_add_fetch(&code_inval_pages, n - kept, __ATOMIC_RELAXED);
	}
	uint64_t mt4 = mm_ticks();
	if (mt4 - mt0 > mm_tick_hz() / 10)
		rw_log("mmap %08x+%x slow: place %.0f ms, refresh %.0f, window invalidate %.0f (%llx bytes), code invalidate %.0f",
		       (unsigned)at, (unsigned)len64, (mt1 - mt0) * 1e3 / mm_tick_hz(), (mt2 - mt1) * 1e3 / mm_tick_hz(),
		       (mt3 - mt2) * 1e3 / mm_tick_hz(), (unsigned long long)view_len, (mt4 - mt3) * 1e3 / mm_tick_hz());
	return at;
}

/* With mem_lock held: pages [first, first + n) unmapped. */
static void unmap_locked(uint32_t first, uint32_t n)
{
	/* (a file unmapped or moved by mremap: its code identity starts again) */
	for (uint32_t i = 0, lb = 0; i < n; i++)
		if (page_backing[first + i] && page_backing[first + i] != lb)
			backings[lb = page_backing[first + i]].code_ver++;
	code_id_forget(first, n);
	for (uint32_t i = 0; i < n; i++) {
		prot[first + i] = 0;
		page_backing[first + i] = 0;
		page_fpage[first + i] = 0;
		stale[first + i] = 1;
	}
	runs_uniform(first, n);
	park_range(first, n);
	set_entries(first, n);	/* out of the tables */
	refresh_range(first << GPAGE_SHIFT, (uint64_t)n << GPAGE_SHIFT);
}

int mem_munmap(gaddr addr, uint32_t len)
{
	if (addr & (GPAGE - 1) || len == 0)
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE)
		return -EINVAL;
	pthread_mutex_lock(&mem_lock);
	map_trace('u', addr, (uint32_t)len64, 0, 0, 0, 0, 0);
	unmap_locked(addr >> GPAGE_SHIFT, (uint32_t)(len64 >> GPAGE_SHIFT));
	pthread_mutex_unlock(&mem_lock);
	threads_invalidate_code(addr, (uint32_t)len64);
	return 0;
}

/* mincore(2): one byte per page into out, bit 0 set if the page is in memory
   (here: mapped and not untouched PROT_NONE memory); -ENOMEM if any page
   in the range isn't mapped. */
int mem_mincore(gaddr addr, uint32_t len, uint8_t *out)
{
	if (addr & (GPAGE - 1))
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE + GPAGE)
		return -ENOMEM;
	uint32_t first = addr >> GPAGE_SHIFT, n = (uint32_t)(len64 >> GPAGE_SHIFT);
	pthread_mutex_lock(&mem_lock);
	int r = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (!prot[first + i]) {
			r = -ENOMEM;
			break;
		}
		out[i] = (prot[first + i] & GP_SHARED) || !stale[first + i];
	}
	pthread_mutex_unlock(&mem_lock);
	return r;
}

#define A_MREMAP_MAYMOVE 1
#define A_MREMAP_FIXED 2
#define A_MREMAP_DONTUNMAP 4

/* With mem_lock held: pages [first + from, first + to) given the mapping
   that page first + from - 1 has, carried on (the file's next pages, or
   fresh anonymous memory), as Linux grows a mapping. */
static void grow_like(uint32_t first, uint32_t from, uint32_t to)
{
	uint32_t last = first + from - 1;
	bool shared = (prot[last] & GP_SHARED) != 0;
	for (uint32_t i = from; i < to; i++) {
		uint32_t p = first + i;
		prot[p] = prot[last] & ~GP_INDIRECT;
		page_backing[p] = shared ? page_backing[last] : 0;
		page_fpage[p] = shared ? page_fpage[last] + (i - from + 1) : 0;
		stale[p] = !shared && !(prot[p] & (GP_R | GP_W | GP_X));
	}
	runs_rescan(first + from, to - from);
}

/* mremap(2), as Linux does it for the guest's 4 KB pages: a mapping grown or
   shrunk in place, or moved (MREMAP_MAYMOVE, to new_addr with MREMAP_FIXED),
   taking its contents: a shared file's pages go on mapping the same file
   pages, and private memory is copied, as the host's pages are bigger than
   the guest's. Returns the new address or -errno. */
int64_t mem_mremap(gaddr old, uint32_t old_len, uint32_t new_len, uint32_t flags, gaddr new_addr)
{
	if (old & (GPAGE - 1) || flags & ~7u || new_len == 0 || old_len == 0)
		return -EINVAL;
	if ((flags & (A_MREMAP_FIXED | A_MREMAP_DONTUNMAP)) && !(flags & A_MREMAP_MAYMOVE))
		return -EINVAL;
	uint64_t o64 = ((uint64_t)old_len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	uint64_t n64 = ((uint64_t)new_len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((flags & A_MREMAP_DONTUNMAP) && o64 != n64)
		return -EINVAL;
	if ((uint64_t)old + o64 > KUSER_PAGE)
		return -EFAULT;
	uint32_t first = old >> GPAGE_SHIFT, no = (uint32_t)(o64 >> GPAGE_SHIFT), nn = (uint32_t)(n64 >> GPAGE_SHIFT);
	uint32_t dst;
	if (flags & A_MREMAP_FIXED) {
		if (new_addr & (GPAGE - 1) || new_addr < MMAP_MIN || (uint64_t)new_addr + n64 > KUSER_PAGE)
			return -EINVAL;
		if ((uint64_t)new_addr < (uint64_t)old + o64 && (uint64_t)old < (uint64_t)new_addr + n64)
			return -EINVAL;	/* the ranges overlap */
	}
	pthread_mutex_lock(&mem_lock);
	for (uint32_t i = 0; i < no; i++)
		if (!prot[first + i]) {
			pthread_mutex_unlock(&mem_lock);
			return -EFAULT;
		}
	if (flags & A_MREMAP_FIXED)
		dst = new_addr >> GPAGE_SHIFT;
	else if (nn <= no && !(flags & A_MREMAP_DONTUNMAP)) {
		/* smaller, or the same: in place */
		if (nn < no)
			unmap_locked(first + nn, no - nn);
		pthread_mutex_unlock(&mem_lock);
		if (nn < no)
			threads_invalidate_code((first + nn) << GPAGE_SHIFT, (no - nn) << GPAGE_SHIFT);
		return old;
	} else if (!(flags & A_MREMAP_DONTUNMAP) && (uint64_t)old + n64 <= KUSER_PAGE &&
		   range_free(first + no, nn - no)) {
		/* bigger, with room after it: grown in place */
		grow_like(first, no, nn);
		place(first + no, nn - no, !(prot[first + no - 1] & GP_SHARED));
		refresh_range(old, n64);
		pthread_mutex_unlock(&mem_lock);
		return old;
	} else if (!(flags & A_MREMAP_MAYMOVE) || !(dst = find_free(nn))) {
		pthread_mutex_unlock(&mem_lock);
		return -ENOMEM;
	}

	/* moved: what the old pages hold, before anything is changed (the new
	   place may share host pages with the old) */
	uint32_t nc = no < nn ? no : nn;
	uint8_t *sp = malloc(nc), *ss = malloc(nc);
	uint16_t *sb = malloc(nc * sizeof *sb);
	uint32_t *sf = malloc(nc * sizeof *sf);
	uint8_t *data = malloc((size_t)nc << GPAGE_SHIFT);
	if (!sp || !ss || !sb || !sf || !data) {
		free(sp), free(ss), free(sb), free(sf), free(data);
		pthread_mutex_unlock(&mem_lock);
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < nc; i++) {
		uint32_t p = first + i;
		sp[i] = prot[p] & ~GP_INDIRECT;
		ss[i] = stale[p];
		sb[i] = page_backing[p];
		sf[i] = page_fpage[p];
		if (!(prot[p] & GP_SHARED) && !stale[p])
			memcpy(data + ((size_t)i << GPAGE_SHIFT), page_host(p), GPAGE);
	}
	unmap_locked(dst, nn);
	unmap_locked(first, no);
	for (uint32_t i = 0; i < nc; i++) {
		prot[dst + i] = sp[i];
		stale[dst + i] = ss[i];
		page_backing[dst + i] = sb[i];
		page_fpage[dst + i] = sf[i];
	}
	runs_rescan(dst, nc);
	if (nn > nc)
		grow_like(dst, nc, nn);	/* grown as it moved */
	place(dst, nn, false);
	for (uint32_t i = 0; i < nn; i++) {
		uint32_t p = dst + i;
		if (prot[p] & GP_SHARED)
			continue;
		if (i < nc && !ss[i])
			memcpy(page_host(p), data + ((size_t)i << GPAGE_SHIFT), GPAGE);
		else if (i >= nc && !stale[p])
			memset(page_host(p), 0, GPAGE);
	}
	if (flags & A_MREMAP_DONTUNMAP) {
		/* the old range stays mapped, as fresh memory */
		for (uint32_t i = 0; i < no; i++) {
			prot[first + i] = sp[i] & ~GP_SHARED;
			stale[first + i] = 0;
		}
		runs_rescan(first, no);
		place(first, no, true);
	}
	refresh_range(dst << GPAGE_SHIFT, n64);
	refresh_range(old, o64);
	free(sp), free(ss), free(sb), free(sf), free(data);
	pthread_mutex_unlock(&mem_lock);
	threads_invalidate_code(old, (uint32_t)o64);
	threads_invalidate_code(dst << GPAGE_SHIFT, (uint32_t)n64);
	return (int64_t)dst << GPAGE_SHIFT;
}

int mem_mprotect(gaddr addr, uint32_t len, uint32_t p)
{
	if (addr & (GPAGE - 1))
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE)
		return -ENOMEM;
	uint32_t first = addr >> GPAGE_SHIFT, n = (uint32_t)(len64 >> GPAGE_SHIFT);
	pthread_mutex_lock(&mem_lock);
	map_trace('p', addr, (uint32_t)len64, p, 0, 0, 0, 0);
	for (uint32_t i = 0; i < n; i++)
		if (!prot[first + i]) {
			pthread_mutex_unlock(&mem_lock);
			return -ENOMEM;
		}
	/* Code in a page whose protection changes, while it is or becomes
	   executable, is translated again. A page made writable, written and
	   made executable again (NativeSupport patching the ROM) runs what was
	   written, as on Linux; but here a store to a writable guest page that
	   shares a host page with read-only ones goes through Runway's view,
	   not the one Tarmac translated the code from, so Tarmac doesn't see
	   it as a store into that code. */
	bool code = false;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t was = prot[first + i];
		prot[first + i] = (uint8_t)(gprot(p) | (prot[first + i] & (GP_SHARED | GP_INDIRECT)));
		if (prot[first + i] != was && ((was | prot[first + i]) & GP_X))
			code = true;
		set_entry(first + i);
	}
	/* one protection over the range: the blocks inside carry on as
	   before; its two ends, worked out again */
	runs_rescan(first, 0);
	runs_rescan(first + n, 0);
	/* stale anonymous pages made accessible: zeroed now */
	if (p & (A_PROT_READ | A_PROT_WRITE | A_PROT_EXEC))
		for (uint32_t i = 0; i < n;) {
			if (!stale[first + i] || (prot[first + i] & GP_SHARED)) {
				i++;
				continue;
			}
			uint32_t j = i;
			while (j < n && stale[first + j] && !(prot[first + j] & GP_SHARED))
				stale[first + j++] = 0;
			place(first + i, j - i, true);
			i = j;
		}
	refresh_range(addr, len64);
	pthread_mutex_unlock(&mem_lock);
	if (code)
		threads_invalidate_code(addr, (uint32_t)len64);
	return 0;
}

bool mem_ok(gaddr a, uint32_t len, bool write)
{
	if (len == 0)
		return true;
	if ((uint64_t)a + len > (1ull << 32))
		return false;
	unsigned need = write ? GP_W : GP_R;
	for (uint32_t p = a >> GPAGE_SHIFT; p <= (a + len - 1) >> GPAGE_SHIFT; p++)
		if (!(prot[p] & need) || past_end(p))
			return false;
	return true;
}

/* A file's length may have changed (ftruncate, fallocate, a write past its
   end): if it is mapped shared, pages it now reaches or no longer reaches
   are put in or taken out of the tables. */
void mem_file_resized(int fd)
{
	uint64_t f_dev, f_ino, f_size;
	if (!file_ident(fd, &f_dev, &f_ino, &f_size))
		return;
	pthread_mutex_lock(&mem_lock);
	unsigned b = 0;
	for (unsigned i = 1; i < nbackings; i++)
		if (backings[i].dev == f_dev && backings[i].ino == f_ino)
			b = i;
	if (b)
		backings[b].code_ver++;
	enum { MAXG = 16 };
	struct { gaddr a; uint32_t n; uint8_t *view; } g[MAXG];
	int ng = 0;
	bool gall = false;
	if (b && backings[b].size != f_size) {
		uint64_t was = backings[b].size == UINT64_MAX ? UINT64_MAX : (backings[b].size + GPAGE - 1) >> GPAGE_SHIFT,
			 now = (f_size + GPAGE - 1) >> GPAGE_SHIFT;
		backings[b].size = f_size;
		uint32_t lo = NHPAGES, hi = 0;
		for (uint32_t p = 0; p < NPAGES; p++)
			if (page_backing[p] == b && (prot[p] & GP_SHARED)) {
				/* a page past the end before and not now: what it kept
				   (mem_mmap's code identity) goes */
				if (page_fpage[p] >= was && page_fpage[p] < now) {
					if (code_id)
						code_id[p] = 0;
#ifdef _WIN32
					/* place() left it unsettled while past the end */
					if (PER_HPAGE == 1)
						settle(p);
#endif
					uint8_t *v = backings[b].window && ((uint64_t)page_fpage[p] << GPAGE_SHIFT) < backings[b].window_size
							     ? backings[b].window + ((uint64_t)page_fpage[p] << GPAGE_SHIFT) : NULL;
					if (ng && g[ng - 1].a + g[ng - 1].n == p << GPAGE_SHIFT &&
					    !v == !g[ng - 1].view && (!v || g[ng - 1].view + g[ng - 1].n == v))
						g[ng - 1].n += GPAGE;
					else if (ng < MAXG)
						g[ng++] = (typeof(g[0])){ p << GPAGE_SHIFT, GPAGE, v };
					else
						gall = true;
				}
				set_entry(p);
				if (p / PER_HPAGE < lo)
					lo = p / PER_HPAGE;
				hi = p / PER_HPAGE + 1;
			}
#ifdef _WIN32
		/* RISC OS on Linux maps a task's file over the whole slot while
		   it is small, and grows it after: steps it now reaches can be
		   its own */
		if (wg_on && lo < hi) {
			uint32_t wlo, whi;
			wg_place(lo, hi, 0, 0, &wlo, &whi);
			if (whi > wlo) {
				if (wlo * WG_PAGES < lo)
					lo = wlo * WG_PAGES;
				if (whi * WG_PAGES > hi)
					hi = whi * WG_PAGES;
			}
		}
#endif
		if (lo < hi)
			refresh(lo, hi);
	}
	pthread_mutex_unlock(&mem_lock);
	if (gall)
		threads_invalidate_code(0, 0xFFFFF000u);
	for (int k = 0; k < ng && !gall; k++) {
		threads_invalidate_code(g[k].a, g[k].n);
		if (g[k].view)
			threads_invalidate_host(g[k].view, g[k].n);
	}
}

/* A write to a file that doesn't go through a mapping of it (pwrite64,
   write): code translated from its pages must go, as for a guest store.
   Pages mapping it now are invalidated where Tarmac reads them (the block,
   or the file's window for indirect pages), and the file's window over the
   range too. A task's file written while the task is paged out is checked
   again anyway when it comes back (mem_mmap invalidates the window), but a
   file mapped now (the current task's) is the block's own memory on macOS,
   changed under Tarmac. */
void mem_file_written(int fd, uint64_t off, uint64_t len)
{
	uint64_t f_dev, f_ino, f_size;
	if (len == 0 || !file_ident(fd, &f_dev, &f_ino, &f_size))
		return;
	pthread_mutex_lock(&mem_lock);
	for (unsigned i = 1; i < nbackings; i++)
		if (backings[i].dev == f_dev && backings[i].ino == f_ino)
			backings[i].code_ver++;
	pthread_mutex_unlock(&mem_lock);
	enum { MAXR = 16 };
	struct { gaddr a; uint32_t n; uint8_t *view; } r[MAXR];
	int nr = 0;
	bool all = false;
	uint8_t *view = NULL;
	uint64_t view_len = 0;
	pthread_mutex_lock(&mem_lock);
	unsigned b = 0;
	for (unsigned i = 1; i < nbackings; i++)
		if (backings[i].dev == f_dev && backings[i].ino == f_ino)
			b = i;
	if (b) {
		uint32_t fp0 = (uint32_t)(off >> GPAGE_SHIFT), fp1 = (uint32_t)((off + len - 1) >> GPAGE_SHIFT);
		for (uint32_t p = 0; p < NPAGES; p++) {
			if (page_backing[p] != b || !(prot[p] & GP_SHARED) || page_fpage[p] < fp0 || page_fpage[p] > fp1)
				continue;
			uint8_t *v = (prot[p] & GP_INDIRECT) ? page_ptr[p] : NULL;
			if (nr && r[nr - 1].a + r[nr - 1].n == p << GPAGE_SHIFT && !v == !r[nr - 1].view &&
			    (!v || r[nr - 1].view + r[nr - 1].n == v))
				r[nr - 1].n += GPAGE;
			else if (nr < MAXR)
				r[nr++] = (typeof(r[0])){ p << GPAGE_SHIFT, GPAGE, v };
			else
				all = true;
		}
		if (backings[b].window && off < backings[b].window_size) {
			view = backings[b].window + off;
			view_len = backings[b].window_size - off;
			if (view_len > len)
				view_len = len;
		}
	}
	pthread_mutex_unlock(&mem_lock);
	if (!b)
		return;
	if (all)
		threads_invalidate_code(0, 0xFFFFF000u);	/* (never seen: mapped in more than 16 places) */
	for (int i = 0; i < nr && !all; i++) {
		threads_invalidate_code(r[i].a, r[i].n);
		if (r[i].view)
			threads_invalidate_host(r[i].view, r[i].n);
	}
	if (view)
		threads_invalidate_host(view, (uint32_t)view_len);
}

/* A cache flush in strict hardware mode (syscall_*.c): code Tarmac
   translated from indirect pages in [a, a + len) was read from a file's
   window, not the block, so it's invalidated there too
   (threads_invalidate_code does the block). Without it a program's changed
   code in such a page ran stale after OS_SynchroniseCodeAreas on RoWin,
   where application space is indirect (stale2). Otherwise Tarmac sees
   stores to code itself and this isn't needed. */
void mem_invalidate_views(gaddr a, uint32_t len)
{
	if (!len)
		return;
	struct view { uint8_t *at; uint32_t n; } *r = NULL;
	size_t nr = 0, cap = 0;
	uint32_t p0 = a >> GPAGE_SHIFT, p1 = (uint32_t)(((uint64_t)a + len - 1) >> GPAGE_SHIFT);
	pthread_mutex_lock(&mem_lock);
	for (uint32_t p = p0; p <= p1 && p < NPAGES; p++) {
		if (!(prot[p] & GP_INDIRECT) || !page_ptr[p])
			continue;
		if (nr && r[nr - 1].at + r[nr - 1].n == page_ptr[p]) {
			r[nr - 1].n += GPAGE;
			continue;
		}
		if (nr == cap) {
			cap = cap ? cap * 2 : 16;
			struct view *m = realloc(r, cap * sizeof *r);
			if (!m)
				break;
			r = m;
		}
		r[nr++] = (struct view){ page_ptr[p], GPAGE };
	}
	pthread_mutex_unlock(&mem_lock);
	for (size_t i = 0; i < nr; i++)
		threads_invalidate_host(r[i].at, r[i].n);
	free(r);
}

/* After a data abort at a: true if a is a shared file's page past its end
   that the file now reaches (it grew some way not seen), so the access can
   be made again; the tables are brought up to date. */
bool mem_abort_recheck(gaddr a, bool *past)
{
	uint32_t p = a >> GPAGE_SHIFT;
	*past = past_end(p);
	if (!*past || backings[page_backing[p]].fd_keep <= 0)
		return false;
	mem_file_resized(backings[page_backing[p]].fd_keep);
	*past = past_end(p);
	return !*past && (prot[p] & (GP_R | GP_W | GP_X));
}

/* True if [a, a + len) is all in the block (no indirect page), so a host
   call can use G(a) directly. */
bool mem_direct(gaddr a, uint32_t len)
{
	if (len == 0)
		return true;
	for (uint32_t p = a >> GPAGE_SHIFT; p <= (a + len - 1) >> GPAGE_SHIFT; p++)
		if (prot[p] & GP_INDIRECT)
			return false;
	return true;
}

static uint8_t *page_host(uint32_t p)
{
	return (prot[p] & GP_INDIRECT) ? page_ptr[p] : G(p << GPAGE_SHIFT);
}

/* Where the host sees guest address a (for a futex word, say). */
void *mem_host_ptr(gaddr a)
{
	return page_host(a >> GPAGE_SHIFT) + (a & (GPAGE - 1));
}

void mem_copy_in(void *dst, gaddr a, uint32_t len)
{
	uint8_t *d = dst;
	while (len) {
		uint32_t n = GPAGE - (a & (GPAGE - 1));
		if (n > len)
			n = len;
		memcpy(d, page_host(a >> GPAGE_SHIFT) + (a & (GPAGE - 1)), n);
		d += n, a += n, len -= n;
	}
}

void mem_copy_out(gaddr a, const void *src, uint32_t len)
{
	const uint8_t *s = src;
	while (len) {
		uint32_t n = GPAGE - (a & (GPAGE - 1));
		if (n > len)
			n = len;
		memcpy(page_host(a >> GPAGE_SHIFT) + (a & (GPAGE - 1)), s, n);
		s += n, a += n, len -= n;
	}
}

void mem_set_brk_start(gaddr addr)
{
	brk_start = brk_cur = (addr + GPAGE - 1) & ~(GPAGE - 1);
}

int64_t mem_brk(gaddr addr)
{
	if (addr <= brk_start)
		return brk_cur;
	gaddr want = (addr + GPAGE - 1) & ~(GPAGE - 1);
	if (want > brk_cur) {
		uint32_t n = (want - brk_cur) >> GPAGE_SHIFT;
		pthread_mutex_lock(&mem_lock);
		bool free = range_free(brk_cur >> GPAGE_SHIFT, n);
		pthread_mutex_unlock(&mem_lock);
		if (!free || mem_mmap(brk_cur, want - brk_cur, A_PROT_READ | A_PROT_WRITE,
				      A_MAP_PRIVATE | A_MAP_ANONYMOUS | A_MAP_FIXED, -1, 0) < 0)
			return brk_cur;
	} else if (want < brk_cur)
		mem_munmap(want, brk_cur - want);
	brk_cur = want;
	return addr;
}

void mem_note_file(gaddr addr, uint32_t len, const char *path, uint64_t dev, uint64_t ino, uint32_t offset)
{
	pthread_mutex_lock(&mem_lock);
	unsigned b = backing_of(dev, ino, path);
	for (uint32_t i = 0; i < (len + GPAGE - 1) >> GPAGE_SHIFT; i++) {
		page_backing[(addr >> GPAGE_SHIFT) + i] = (uint16_t)b;
		page_fpage[(addr >> GPAGE_SHIFT) + i] = (offset >> GPAGE_SHIFT) + i;
	}
	runs_rescan(addr >> GPAGE_SHIFT, (len + GPAGE - 1) >> GPAGE_SHIFT);
	pthread_mutex_unlock(&mem_lock);
}

/* The guest's /proc/self/maps, in Linux's format (proc(5)): one line per run
   of pages with the same protection and backing. Whole lines into buf (of
   size, at least 256), from page *cursor on, which moves past them: the
   length, 0 at the end. Holding mem_lock only for these lines, so a reader
   that stops early (NativeSupport reads the first 1 KB) costs only those. */

/* hex digits of v, at least w of them; decimal digits of v */
static char *put_hex(char *q, uint64_t v, int w)
{
	char t[16];
	int n = 0;
	do {
		t[n++] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v);
	while (n < w)
		t[n++] = '0';
	while (n)
		*q++ = t[--n];
	return q;
}

static char *put_dec(char *q, uint64_t v)
{
	char t[24];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*q++ = t[--n];
	return q;
}

size_t mem_maps_text(uint32_t *cursor, char *buf, size_t size)
{
	/* the first chunk again, while the map hasn't changed: NativeSupport
	   opens the map thousands of times a second, about 30 times for each
	   task switch */
	static char cache[2048];
	static size_t cache_len, cache_size;
	static uint32_t cache_end, cache_gen;
	static bool cached;
	size_t len = 0;
	pthread_mutex_lock(&mem_lock);
	uint32_t gen = __atomic_load_n(&map_gen, __ATOMIC_RELAXED);
	if (*cursor == 0 && cached && cache_gen == gen && cache_size == size) {
		memcpy(buf, cache, cache_len);
		*cursor = cache_end;
		pthread_mutex_unlock(&mem_lock);
		return cache_len;
	}
	bool from_start = *cursor == 0;
	uint32_t p = *cursor;
	while (p < NPAGES && len + 200 < size) {
		/* 8 pages at a time where it can: the map is read at every task
		   switch, and application space alone is 131,072 pages */
		while (p % 8 && p < NPAGES && !prot[p])
			p++;	/* to a multiple of 8, so the steps reach RUN_BLK's */
		for (;;) {
			if (p % RUN_BLK == 0 && p < NPAGES && run_cont[p / RUN_BLK] && !prot[p])
				p += RUN_BLK;
			else if (p + 8 <= NPAGES && !rd64(prot + p))
				p += 8;
			else
				break;
		}
		if (p >= NPAGES)
			break;
		if (!prot[p]) {
			p++;
			continue;
		}
		uint32_t start = p;
		unsigned key = prot[p] & ~GP_INDIRECT, b = page_backing[p];
		uint32_t fp = page_fpage[p];
		p++;
		const uint64_t ones = 0x0101010101010101ull, krep = ones * key, mrep = ones * (uint8_t)~GP_INDIRECT,
			       brep = 0x0001000100010001ull * b;
		while (p % 8 && p < NPAGES && (prot[p] & ~GP_INDIRECT) == key && page_backing[p] == b &&
		       (!b || page_fpage[p] == fp + (p - start)))
			p++;	/* to a multiple of 8, so the steps reach RUN_BLK's */
		for (;;) {
			if (p % RUN_BLK == 0 && p < NPAGES && run_cont[p / RUN_BLK]) {
				p += RUN_BLK;
				continue;
			}
			if (!(p + 8 <= NPAGES && (rd64(prot + p) & mrep) == krep && rd64(page_backing + p) == brep &&
			      rd64(page_backing + p + 4) == brep))
				break;
			bool seq = true;
			for (unsigned k = 0; b && k < 8; k++)
				seq &= page_fpage[p + k] == fp + (p + k - start);
			if (!seq)
				break;
			p += 8;
		}
		while (p < NPAGES && (prot[p] & ~GP_INDIRECT) == key && page_backing[p] == b &&
		       (!b || page_fpage[p] == fp + (p - start)))
			p++;
		gaddr lo = start << GPAGE_SHIFT;
		uint64_t hi = (uint64_t)p << GPAGE_SHIFT;
		const char *name = b ? backings[b].name : NULL;
		if (lo == KUSER_PAGE)
			name = "[vectors]";
		else if (!b && lo >= stack_lo && hi <= STACK_TOP)
			name = "[stack]";
		uint64_t dev = b ? backings[b].dev : 0;
		/* proc(5)'s format, by hand: snprintf took most of the time */
		char line[1100], *q = line;
		q = put_hex(q, lo, 8);
		*q++ = '-';
		q = put_hex(q, hi, 8);
		*q++ = ' ';
		*q++ = (key & GP_R) ? 'r' : '-';
		*q++ = (key & GP_W) ? 'w' : '-';
		*q++ = (key & GP_X) ? 'x' : '-';
		*q++ = (key & GP_SHARED) ? 's' : 'p';
		*q++ = ' ';
		q = put_hex(q, (uint64_t)fp << GPAGE_SHIFT, 8);
		*q++ = ' ';
		q = put_hex(q, major((dev_t)dev), 2);
		*q++ = ':';
		q = put_hex(q, minor((dev_t)dev), 2);
		*q++ = ' ';
		q = put_dec(q, b ? backings[b].ino : 0);
		*q++ = ' ';
		if (name) {
			size_t n = (size_t)(q - line), nl = strlen(name);
			if (nl > 1000)
				nl = 1000;
			for (; n < 72; n++)
				*q++ = ' ';
			memcpy(q, name, nl);
			q += nl;
		}
		size_t ll = (size_t)(q - line);
		if (ll + 1 >= size - len)
			break;	/* the line next time, alone */
		memcpy(buf + len, line, ll);
		size_t m = len + ll;
		buf[m++] = '\n';
		len = m;
		*cursor = p;
	}
	if (p >= NPAGES)
		*cursor = UINT32_MAX;	/* the end */
	if (from_start && len <= sizeof cache) {
		memcpy(cache, buf, len);
		cache_len = len;
		cache_size = size;
		cache_end = *cursor;
		cache_gen = gen;
		cached = true;
	}
	pthread_mutex_unlock(&mem_lock);
	return len;
}

void mem_map_kuser_page(void)
{
	uint32_t page = KUSER_PAGE >> GPAGE_SHIFT;
	for (size_t i = 0; i < sizeof kuser_words / sizeof kuser_words[0]; i++)
		memcpy(G(KUSER_PAGE) + kuser_words[i].offset, &kuser_words[i].word, 4);
	prot[page] = GP_MAPPED | GP_R | GP_X;
	runs_rescan(page, 1);
	set_entry(page);

	stack_lo = STACK_TOP - STACK_SIZE;
	if (mem_mmap(STACK_TOP - STACK_SIZE, STACK_SIZE, A_PROT_READ | A_PROT_WRITE,
		     A_MAP_PRIVATE | A_MAP_ANONYMOUS | A_MAP_FIXED, -1, 0) < 0)
		rw_fatal("can't map the guest's stack");
}

/* A NUL-terminated string at a, into buf (size bytes); false if it isn't
   all readable or doesn't fit. */
bool mem_copy_str(char *buf, gaddr a, uint32_t size)
{
	for (uint32_t i = 0; i < size; i++, a++) {
		if (!(prot[a >> GPAGE_SHIFT] & GP_R))
			return false;
		buf[i] = (char)page_host(a >> GPAGE_SHIFT)[a & (GPAGE - 1)];
		if (!buf[i])
			return true;
	}
	return false;
}
