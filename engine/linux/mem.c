/*
 * mem.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's memory: one 4 GB block of host memory, guest address a at
 * g_base + a, with Linux's rules for where the guest's mappings go.
 *
 * Runway keeps its own map of the guest's 4 KB pages (prot[]), and gives
 * Tarmac page tables made from it. Linux back end: each guest mapping is a
 * host mapping at the same place in the block, so the host kernel sees guest
 * buffers directly, and refuses (EFAULT) what the guest hasn't mapped.
 *
 * That needs the host's pages to be 4 KB, as the guest's are. A kernel with
 * bigger pages (16 KB, as a Pi 5's Raspberry Pi OS runs by default, or
 * 64 KB) gets mem_packed.c's back end instead, chosen once in mem_init:
 * every entry point here passes to its pk_* counterpart then. Measured on a
 * Pi 5: ROBench is within about 4% on either kernel, as
 * both back ends go through Tarmac's page tables (no flat map on Linux).
 */
#include "runway.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "kuser_page.h"

/* mem_packed.c's back end, for host pages bigger than 4 KB */
static bool packed;
void pk_mem_init(void);
void pk_mem_attach(tarmac *cpu);
int64_t pk_mem_mmap(gaddr addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, uint64_t offset);
int pk_mem_munmap(gaddr addr, uint32_t len);
int64_t pk_mem_mremap(gaddr old, uint32_t old_len, uint32_t new_len, uint32_t flags, gaddr new_addr);
int pk_mem_mincore(gaddr addr, uint32_t len, uint8_t *out);
int pk_mem_mprotect(gaddr addr, uint32_t len, uint32_t prot);
int64_t pk_mem_brk(gaddr addr);
void pk_mem_set_brk_start(gaddr addr);
bool pk_mem_ok(gaddr a, uint32_t len, bool write);
void pk_mem_map_kuser_page(void);
void *pk_mem_code_ptr(gaddr a);
bool pk_mem_direct(gaddr a, uint32_t len);
void pk_mem_copy_in(void *dst, gaddr a, uint32_t len);
void pk_mem_copy_out(gaddr a, const void *src, uint32_t len);
bool pk_mem_copy_str(char *buf, gaddr a, uint32_t size);
void *pk_mem_host_ptr(gaddr a);
void pk_mem_file_resized(int fd);
void pk_mem_file_written(int fd, uint64_t off, uint64_t len);
void pk_mem_invalidate_views(gaddr a, uint32_t len);
bool pk_mem_abort_recheck(gaddr a, bool *past);
void pk_mem_note_file(gaddr addr, uint32_t len, const char *path, uint64_t dev, uint64_t ino, uint32_t offset);
size_t pk_mem_maps_text(uint32_t *cursor, char *buf, size_t size);
extern gaddr pk_mem_stack_top;
#define PACKED(call) do { if (packed) return call; } while (0)
#define PACKED_V(call) do { if (packed) { call; return; } } while (0)

uint8_t *g_base;

#define NPAGES (1u << 20)		/* 4 KB pages in 4 GB */
static uint8_t prot[NPAGES];		/* GP_* for each guest page; 0: unmapped */
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

/* What each page maps, for the guest's /proc/self/maps (procfs.c): the file
   (device, inode, name; 0 for anonymous memory) and the page of it.
   NativeSupport reads the device and inode of application space's memfd
   (OS_Memory 0) and the gaps (where dynamic areas go). */
#define GP_SHARED 16
struct backing {
	uint64_t dev, ino;
	char name[120];
};
#define NBACKINGS 4096
static struct backing backings[NBACKINGS];	/* [0]: anonymous */
static unsigned nbackings = 1;
static uint16_t page_backing[NPAGES];
static uint32_t page_fpage[NPAGES];		/* the page in the file */
static const char *image_path;
static gaddr stack_lo;

/* Tarmac's physical map: a top table of 4096 megabytes, each 256 pages. */
static uint8_t *rd_pages[4096][256], *wr_pages[4096][256];
static uint8_t *const *rd_top[4096], *const *wr_top[4096];
static const tarmac_physical_map phys_map = { rd_top, wr_top };

/* Where Linux would put things for a 32-bit task (ours; the image accepts any
   layout that leaves 0x8000 and 0x20C00000 free). */
#define MMAP_MIN 0x1000u		/* vm.mmap_min_addr, as the native init sets it */
#define STACK_TOP 0xFFFE0000u		/* below the kuser page, with a gap */
#define STACK_SIZE (8u << 20)
#define MMAP_BASE (STACK_TOP - (128u << 20))
#define UNMAPPED_BASE 0x40000000u	/* bottom-up search, when top-down fails */
#define KUSER_PAGE 0xFFFF0000u

gaddr mem_stack_top = STACK_TOP;
static gaddr brk_start, brk_cur;

/* ARM's mmap values, which are also the generic ones the AArch64 host uses. */
#define A_PROT_READ 1
#define A_PROT_WRITE 2
#define A_PROT_EXEC 4
#define A_MAP_SHARED 0x01
#define A_MAP_PRIVATE 0x02
#define A_MAP_TYPE 0x0F
#define A_MAP_FIXED 0x10
#define A_MAP_ANONYMOUS 0x20
#define A_MAP_FIXED_NOREPLACE 0x100000

static int host_prot(unsigned gp)
{
	/* Tarmac reads code and data through the page tables, so anything the
	   guest may read or execute must be readable in the block. */
	int p = PROT_NONE;
	if (gp & (GP_R | GP_X))
		p |= PROT_READ;
	if (gp & GP_W)
		p |= PROT_READ | PROT_WRITE;
	return p;
}

static void set_pages(gaddr addr, uint32_t npages, unsigned gp)
{
	for (uint32_t i = 0; i < npages; i++) {
		uint32_t page = (addr >> GPAGE_SHIFT) + i;
		gaddr a = page << GPAGE_SHIFT;
		prot[page] = (uint8_t)gp;
		rd_pages[page >> 8][page & 255] = (gp & (GP_R | GP_X)) ? G(a) : NULL;
		wr_pages[page >> 8][page & 255] = (gp & GP_W) ? G(a) : NULL;
	}
}

void mem_init(void)
{
	long hp = sysconf(_SC_PAGESIZE);
	if (hp != 4096) {
		packed = true;
		pk_mem_init();
		mem_stack_top = pk_mem_stack_top;
		return;
	}
	/* 4 GB, and 64 KB after it never mapped (for tarmac_set_flat_map_guarded). */
	size_t size = (1ull << 32) + (64u << 10);
	void *b = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (b == MAP_FAILED)
		rw_fatal("can't reserve 4 GB for the guest: %s", strerror(errno));
	g_base = b;
	for (int mb = 0; mb < 4096; mb++) {
		rd_top[mb] = rd_pages[mb];
		wr_top[mb] = wr_pages[mb];
	}
}

void mem_attach(tarmac *cpu)
{
	PACKED_V(pk_mem_attach(cpu));
	if (!tarmac_set_physical_map(cpu, &phys_map))
		rw_fatal("tarmac_set_physical_map refused");
}

/* With mem_lock held. */
static unsigned backing_of(uint64_t dev, uint64_t ino, const char *name)
{
	for (unsigned i = 1; i < nbackings; i++)
		if (backings[i].dev == dev && backings[i].ino == ino && !strcmp(backings[i].name, name))
			return i;
	if (nbackings == NBACKINGS)
		return 0;	/* shown as anonymous */
	struct backing *b = &backings[nbackings];
	b->dev = dev;
	b->ino = ino;
	snprintf(b->name, sizeof b->name, "%s", name);
	return nbackings++;
}

static void set_backing(uint32_t first, uint32_t n, unsigned b, uint32_t fpage)
{
	for (uint32_t i = 0; i < n; i++) {
		page_backing[first + i] = (uint16_t)b;
		page_fpage[first + i] = b ? fpage + i : 0;
	}
}

/* The ELF's segments: shown as mappings of the image file, as Linux shows
   a program's. */
void mem_note_file(gaddr addr, uint32_t len, const char *path, uint64_t dev, uint64_t ino, uint32_t offset)
{
	PACKED_V(pk_mem_note_file(addr, len, path, dev, ino, offset));
	pthread_mutex_lock(&mem_lock);
	image_path = path;
	set_backing(addr >> GPAGE_SHIFT, (len + GPAGE - 1) >> GPAGE_SHIFT, backing_of(dev, ino, path),
		    offset >> GPAGE_SHIFT);
	pthread_mutex_unlock(&mem_lock);
}

/* The guest's /proc/self/maps, in Linux's format (proc(5)): one line per run
   of pages with the same protection and backing. Whole lines into buf (of
   size, at least 256), from page *cursor on, which moves past them: the
   length, 0 at the end. Holding mem_lock only for these lines, so a reader
   that stops early (NativeSupport reads the first 1 KB) costs only those. */
size_t mem_maps_text(uint32_t *cursor, char *buf, size_t size)
{
	PACKED(pk_mem_maps_text(cursor, buf, size));
	size_t len = 0;
	pthread_mutex_lock(&mem_lock);
	uint32_t p = *cursor;
	while (p < NPAGES && len + 200 < size) {
		if (!prot[p]) {
			p++;
			continue;
		}
		uint32_t start = p;
		unsigned key = prot[p], b = page_backing[p];
		uint32_t fp = page_fpage[p];
		p++;
		while (p < NPAGES && prot[p] == key && page_backing[p] == b &&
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
		int n = snprintf(buf + len, size - len, "%08x-%08llx %c%c%c%c %08llx %02x:%02x %llu ", lo,
				 (unsigned long long)hi, (key & GP_R) ? 'r' : '-', (key & GP_W) ? 'w' : '-',
				 (key & GP_X) ? 'x' : '-', (key & GP_SHARED) ? 's' : 'p',
				 (unsigned long long)fp << GPAGE_SHIFT, major(dev), minor(dev),
				 (unsigned long long)(b ? backings[b].ino : 0));
		if (n < 0 || (size_t)n >= size - len)
			break;
		size_t m = len + (size_t)n;
		if (name) {
			int k = snprintf(buf + m, size - m, "%*s%s", n < 72 ? 72 - n : 0, "", name);
			if (k < 0 || (size_t)k >= size - m - 1)
				break;	/* a very long name: the line next time, alone */
			m += (size_t)k;
		}
		buf[m++] = '\n';
		len = m;
		*cursor = p;
	}
	if (p >= NPAGES)
		*cursor = UINT32_MAX;	/* the end */
	pthread_mutex_unlock(&mem_lock);
	return len;
}

static bool range_free(uint32_t first, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		if (prot[first + i])
			return false;
	return true;
}

/* Linux's search for a free range: the highest gap below MMAP_BASE that fits,
   then bottom-up from UNMAPPED_BASE. Returns the first page, or 0. */
static uint32_t find_free(uint32_t n)
{
	uint32_t lo = MMAP_MIN >> GPAGE_SHIFT, hi = MMAP_BASE >> GPAGE_SHIFT;
	uint32_t run = 0;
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

int64_t mem_mmap(gaddr addr, uint32_t len, uint32_t p, uint32_t flags, int fd, uint64_t offset)
{
	PACKED(pk_mem_mmap(addr, len, p, flags, fd, offset));
	if (len == 0)
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	uint32_t n = (uint32_t)(len64 >> GPAGE_SHIFT);
	uint32_t type = flags & A_MAP_TYPE;
	if (type != A_MAP_SHARED && type != A_MAP_PRIVATE && type != 3 /* SHARED_VALIDATE */)
		return -EINVAL;
	if (offset & (GPAGE - 1))
		return -EINVAL;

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
		if (addr >= MMAP_MIN && (uint64_t)addr + len64 <= KUSER_PAGE &&
		    range_free(addr >> GPAGE_SHIFT, n))
			first = addr >> GPAGE_SHIFT;	/* the hint, free: Linux takes it */
		else if (!(first = find_free(n))) {
			pthread_mutex_unlock(&mem_lock);
			return -ENOMEM;
		}
	}
	gaddr at = first << GPAGE_SHIFT;
	int hflags = (int)(flags & ~(uint32_t)(A_MAP_FIXED_NOREPLACE)) | MAP_FIXED;
	void *r = mmap(G(at), len64, host_prot(gprot(p)), hflags, (flags & A_MAP_ANONYMOUS) ? -1 : fd,
		       (off_t)offset);
	if (r == MAP_FAILED) {
		int e = errno;
		pthread_mutex_unlock(&mem_lock);
		return -e;
	}
	bool had = !range_free(first, n);
	set_pages(at, n, gprot(p) | (type != A_MAP_PRIVATE ? GP_SHARED : 0));
	unsigned b = 0;
	if (!(flags & A_MAP_ANONYMOUS)) {
		struct stat st;
		char link[64], name[120] = "";
		snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
		ssize_t l = readlink(link, name, sizeof name - 1);
		name[l > 0 ? l : 0] = 0;
		if (fstat(fd, &st) == 0)
			b = backing_of(st.st_dev, st.st_ino, name);
	}
	set_backing(first, n, b, (uint32_t)(offset >> GPAGE_SHIFT));
	pthread_mutex_unlock(&mem_lock);
	if (had)
		threads_invalidate_code(at, (uint32_t)len64);
	return at;
}

int mem_munmap(gaddr addr, uint32_t len)
{
	PACKED(pk_mem_munmap(addr, len));
	if (addr & (GPAGE - 1) || len == 0)
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE)
		return -EINVAL;
	pthread_mutex_lock(&mem_lock);
	void *r = mmap(G(addr), len64, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
	if (r == MAP_FAILED) {
		int e = errno;
		pthread_mutex_unlock(&mem_lock);
		return -e;
	}
	set_pages(addr, (uint32_t)(len64 >> GPAGE_SHIFT), 0);
	set_backing(addr >> GPAGE_SHIFT, (uint32_t)(len64 >> GPAGE_SHIFT), 0, 0);
	pthread_mutex_unlock(&mem_lock);
	threads_invalidate_code(addr, (uint32_t)len64);
	return 0;
}

/* mincore(2): one byte per page, bit 0 set if the page is in memory (here:
   mapped); -ENOMEM if any page in the range isn't mapped. */
int mem_mincore(gaddr addr, uint32_t len, uint8_t *out)
{
	PACKED(pk_mem_mincore(addr, len, out));
	if (addr & (GPAGE - 1))
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE + GPAGE)
		return -ENOMEM;
	uint32_t first = addr >> GPAGE_SHIFT, n = (uint32_t)(len64 >> GPAGE_SHIFT);
	pthread_mutex_lock(&mem_lock);
	int r = 0;
	for (uint32_t i = 0; i < n && !r; i++)
		if (!prot[first + i])
			r = -ENOMEM;
	for (uint32_t i = 0; i < n && !r; i++)
		out[i] = 1;
	pthread_mutex_unlock(&mem_lock);
	return r;
}

#define A_MREMAP_MAYMOVE 1
#define A_MREMAP_FIXED 2
#define A_MREMAP_DONTUNMAP 4

/* With mem_lock held: guest pages [first, first + n) back to the block's
   reservation (inaccessible, nothing mapped). */
static void reserve(uint32_t first, uint32_t n)
{
	mmap(G(first << GPAGE_SHIFT), (size_t)n << GPAGE_SHIFT, PROT_NONE,
	     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
	set_pages(first << GPAGE_SHIFT, n, 0);
	set_backing(first, n, 0, 0);
}

/* mremap(2): the host's, on the guest's addresses in the block, keeping
   Runway's map of the pages and the block's reservation around them. */
int64_t mem_mremap(gaddr old, uint32_t old_len, uint32_t new_len, uint32_t flags, gaddr new_addr)
{
	PACKED(pk_mem_mremap(old, old_len, new_len, flags, new_addr));
	if (old & (GPAGE - 1) || flags & ~7u || new_len == 0 || old_len == 0)
		return -EINVAL;
	if ((flags & (A_MREMAP_FIXED | A_MREMAP_DONTUNMAP)) && !(flags & A_MREMAP_MAYMOVE))
		return -EINVAL;
	uint64_t o64 = ((uint64_t)old_len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	uint64_t n64 = ((uint64_t)new_len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)old + o64 > KUSER_PAGE)
		return -EFAULT;
	uint32_t first = old >> GPAGE_SHIFT, no = (uint32_t)(o64 >> GPAGE_SHIFT), nn = (uint32_t)(n64 >> GPAGE_SHIFT);
	if (flags & A_MREMAP_FIXED) {
		if (new_addr & (GPAGE - 1) || new_addr < MMAP_MIN || (uint64_t)new_addr + n64 > KUSER_PAGE)
			return -EINVAL;
		if ((uint64_t)new_addr < (uint64_t)old + o64 && (uint64_t)old < (uint64_t)new_addr + n64)
			return -EINVAL;
	}
	pthread_mutex_lock(&mem_lock);
	for (uint32_t i = 0; i < no; i++)
		if (!prot[first + i]) {
			pthread_mutex_unlock(&mem_lock);
			return -EFAULT;
		}
	uint32_t dst = 0;
	if (!(flags & A_MREMAP_FIXED)) {
		if (nn <= no && !(flags & A_MREMAP_DONTUNMAP)) {
			if (nn < no)
				reserve(first + nn, no - nn);
			pthread_mutex_unlock(&mem_lock);
			if (nn < no)
				threads_invalidate_code((first + nn) << GPAGE_SHIFT, (no - nn) << GPAGE_SHIFT);
			return old;
		}
		if (!(flags & A_MREMAP_DONTUNMAP) && (uint64_t)old + n64 <= KUSER_PAGE && range_free(first + no, nn - no)) {
			/* grown in place: the reservation after it given up first */
			munmap(G(old + o64), n64 - o64);
			if (mremap(G(old), o64, n64, 0) != MAP_FAILED) {
				uint8_t gp = prot[first + no - 1];
				unsigned b = page_backing[first + no - 1];
				set_pages(old + o64, nn - no, gp);
				set_backing(first + no, nn - no, b, page_fpage[first + no - 1] + 1);
				pthread_mutex_unlock(&mem_lock);
				return old;
			}
			reserve(first + no, nn - no);
		}
		if (!(flags & A_MREMAP_MAYMOVE) || !(dst = find_free(nn))) {
			pthread_mutex_unlock(&mem_lock);
			return -ENOMEM;
		}
	} else
		dst = new_addr >> GPAGE_SHIFT;
	int hflags = MREMAP_MAYMOVE | MREMAP_FIXED | ((flags & A_MREMAP_DONTUNMAP) ? 4 /* MREMAP_DONTUNMAP */ : 0);
	if (mremap(G(old), o64, n64, hflags, G(dst << GPAGE_SHIFT)) == MAP_FAILED) {
		int e = errno;
		pthread_mutex_unlock(&mem_lock);
		return -e;
	}
	uint32_t nc = no < nn ? no : nn;
	for (uint32_t i = 0; i < nn; i++) {
		uint32_t s = first + (i < nc ? i : nc - 1);
		uint32_t d = dst + i;
		set_pages(d << GPAGE_SHIFT, 1, prot[s]);
		set_backing(d, 1, page_backing[s], page_fpage[s] + (i < nc ? 0 : i - nc + 1));
	}
	if (flags & A_MREMAP_DONTUNMAP)
		set_backing(first, no, 0, 0);	/* still mapped: fresh memory */
	else
		reserve(first, no);
	pthread_mutex_unlock(&mem_lock);
	threads_invalidate_code(old, (uint32_t)o64);
	threads_invalidate_code(dst << GPAGE_SHIFT, (uint32_t)n64);
	return (int64_t)dst << GPAGE_SHIFT;
}

int mem_mprotect(gaddr addr, uint32_t len, uint32_t p)
{
	PACKED(pk_mem_mprotect(addr, len, p));
	if (addr & (GPAGE - 1))
		return -EINVAL;
	uint64_t len64 = ((uint64_t)len + GPAGE - 1) & ~(uint64_t)(GPAGE - 1);
	if ((uint64_t)addr + len64 > KUSER_PAGE)
		return -ENOMEM;
	uint32_t first = addr >> GPAGE_SHIFT, n = (uint32_t)(len64 >> GPAGE_SHIFT);
	pthread_mutex_lock(&mem_lock);
	for (uint32_t i = 0; i < n; i++)
		if (!prot[first + i]) {
			pthread_mutex_unlock(&mem_lock);
			return -ENOMEM;
		}
	if (n && mprotect(G(addr), len64, host_prot(gprot(p)))) {
		int e = errno;
		pthread_mutex_unlock(&mem_lock);
		return -e;
	}
	for (uint32_t i = 0; i < n; i++)
		set_pages((first + i) << GPAGE_SHIFT, 1, gprot(p) | (prot[first + i] & GP_SHARED));
	pthread_mutex_unlock(&mem_lock);
	return 0;
}

bool mem_ok(gaddr a, uint32_t len, bool write)
{
	PACKED(pk_mem_ok(a, len, write));
	if (len == 0)
		return true;
	if ((uint64_t)a + len > (1ull << 32))
		return false;
	unsigned need = write ? GP_W : GP_R;
	for (uint32_t p = a >> GPAGE_SHIFT; p <= (a + len - 1) >> GPAGE_SHIFT; p++)
		if (!(prot[p] & need))
			return false;
	return true;
}

void mem_set_brk_start(gaddr addr)
{
	PACKED_V(pk_mem_set_brk_start(addr));
	brk_start = brk_cur = (addr + GPAGE - 1) & ~(GPAGE - 1);
}

/* brk: grows a private anonymous area after the program; returns the break. */
int64_t mem_brk(gaddr addr)
{
	PACKED(pk_mem_brk(addr));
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

/* The kuser helper page at 0xFFFF0000 (Documentation/arm/kernel_user_helpers.rst),
   read and execute only, and the initial stack below it. */
void mem_map_kuser_page(void)
{
	PACKED_V(pk_mem_map_kuser_page());
	void *page = G(KUSER_PAGE);
	if (mmap(page, GPAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		rw_fatal("can't map the kuser page: %s", strerror(errno));
	for (size_t i = 0; i < sizeof kuser_words / sizeof kuser_words[0]; i++)
		memcpy((uint8_t *)page + kuser_words[i].offset, &kuser_words[i].word, 4);
	mprotect(page, GPAGE, PROT_READ);
	set_pages(KUSER_PAGE, 1, GP_MAPPED | GP_R | GP_X);

	stack_lo = STACK_TOP - STACK_SIZE;
	if (mem_mmap(STACK_TOP - STACK_SIZE, STACK_SIZE, A_PROT_READ | A_PROT_WRITE,
		     A_MAP_PRIVATE | A_MAP_ANONYMOUS | A_MAP_FIXED, -1, 0) < 0)
		rw_fatal("can't map the guest's stack");
}

/* ---- the copies and pointers the bigger-page back end needs ---- */

void *mem_code_ptr(gaddr a)
{
	PACKED(pk_mem_code_ptr(a));
	return G(a);
}

bool mem_direct(gaddr a, uint32_t len)
{
	PACKED(pk_mem_direct(a, len));
	return true;
}

void mem_copy_in(void *dst, gaddr a, uint32_t len)
{
	PACKED_V(pk_mem_copy_in(dst, a, len));
	memcpy(dst, G(a), len);
}

void mem_copy_out(gaddr a, const void *src, uint32_t len)
{
	PACKED_V(pk_mem_copy_out(a, src, len));
	memcpy(G(a), src, len);
}

bool mem_copy_str(char *buf, gaddr a, uint32_t size)
{
	PACKED(pk_mem_copy_str(buf, a, size));
	for (uint32_t i = 0; i < size; i++, a++) {
		if (!mem_ok(a, 1, false))
			return false;
		buf[i] = *(const char *)G(a);
		if (!buf[i])
			return true;
	}
	return false;
}

void *mem_host_ptr(gaddr a)
{
	PACKED(pk_mem_host_ptr(a));
	return G(a);
}

void mem_file_resized(int fd)
{
	PACKED_V(pk_mem_file_resized(fd));
	(void)fd;	/* the host's own mappings follow the file */
}

void mem_invalidate_views(gaddr a, uint32_t len)
{
	PACKED_V(pk_mem_invalidate_views(a, len));
	(void)a, (void)len;	/* 4 KB pages: no indirect pages */
}

void mem_file_written(int fd, uint64_t off, uint64_t len)
{
	PACKED_V(pk_mem_file_written(fd, off, len));
	/* 4 KB pages: Runway doesn't track which guest pages map a file;
	   code from a file written under its mapping isn't dropped (to do) */
	(void)fd, (void)off, (void)len;
}

bool mem_abort_recheck(gaddr a, bool *past)
{
	PACKED(pk_mem_abort_recheck(a, past));
	(void)a;
	*past = false;
	return false;
}
