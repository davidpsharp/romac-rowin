/*
 * thread.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Guest threads and the run loop. Each guest thread is a host thread with its
 * own Tarmac processor; they share the guest's memory and signal actions.
 */
#include "host.h"
#define ARM_UNISTD_NAMES
#include "arm_unistd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__thread struct gthread *cur;

static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gthread *threads;

/* One guest thread runs at a time. Tarmac's exclusive monitor belongs to one
   processor, so LDREX and STREX on two processors at once wouldn't be atomic
   against each other; with one running, and every return from tarmac_run()
   closing the monitor, they are. A thread lets go during system calls (which
   may block), and when another thread is waiting it is stopped and hands
   over. A ticket lock, so that threads take turns. */
static pthread_mutex_t rl_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rl_cond = PTHREAD_COND_INITIALIZER;
static unsigned long rl_next, rl_serving;
static struct gthread *rl_holder;

void run_lock(struct gthread *t)
{
	pthread_mutex_lock(&rl_mutex);
	unsigned long ticket = rl_next++;
	if (rl_holder)
		tarmac_stop(rl_holder->cpu);
	while (ticket != rl_serving)
		pthread_cond_wait(&rl_cond, &rl_mutex);
	rl_holder = t;
	pthread_mutex_unlock(&rl_mutex);
}

void run_unlock(void)
{
	pthread_mutex_lock(&rl_mutex);
	rl_holder = NULL;
	rl_serving++;
	pthread_cond_broadcast(&rl_cond);
	pthread_mutex_unlock(&rl_mutex);
}

static bool run_wanted(void)
{
	return __atomic_load_n(&rl_next, __ATOMIC_RELAXED) != __atomic_load_n(&rl_serving, __ATOMIC_RELAXED) + 1;
}

#define SECCOMP_RET_ACTION_FULL 0xffff0000u
#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#define SECCOMP_RET_KILL_THREAD 0x00000000u
#define SECCOMP_RET_TRAP 0x00030000u
#define SECCOMP_RET_ERRNO 0x00050000u
#define SECCOMP_RET_ALLOW 0x7fff0000u
#define SECCOMP_RET_LOG 0x7ffc0000u
#define AUDIT_ARCH_ARM 0x40000028u

static bool no_read(void *c, uint32_t a, uint32_t *v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }
static bool no_read_h(void *c, uint32_t a, uint16_t *v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }
static bool no_read_b(void *c, uint32_t a, uint8_t *v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }
static bool no_write(void *c, uint32_t a, uint32_t v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }
static bool no_write_h(void *c, uint32_t a, uint16_t v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }
static bool no_write_b(void *c, uint32_t a, uint8_t v, unsigned f) { (void)c; (void)a; (void)v; (void)f; return false; }

static void sigsys(struct gthread *t, tarmac_user_state *s, uint32_t action);
static bool swi_hook(void *ctx, tarmac *cpu, uint32_t instruction);

/* Exact Instruction Counting (Settings; RUNWAY_EXACT_COUNT=1, 0 for off): Tarmac
   counts every pass of a loop in native code. Off, a loop's passes look only
   at the interrupt lines and tarmac_stop() (Tarmac's tarmac_set_exact_count),
   which Runway's signals and run lock use, so nothing waits on the count, and
   loops run faster (ROBench on the M3 Pro: mem.copy 6,650 to 12,900 MB/s,
   coremark 11,500 to 16,500). The apps set it, off unless the setting is on;
   with it unset, exact unless --inexact. Read once. */
bool exactcount_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = rw_getenv("RUNWAY_EXACT_COUNT");
		v = e && *e ? (*e == '1') : !opt.inexact;
		rw_log("instruction counting: %s", v ? "exact" : "inexact (loops' passes not counted)");
	}
	return v;
}

/* A user-mode Cortex-A72 over the guest's page tables. Every page the guest
   may touch is in the tables, so the callbacks only refuse (an abort). */
tarmac *cpu_create(void)
{
	/* A prebuilt Tarmac (TARMAC_PREBUILT) must be the version whose header
	   we were compiled with: its structures are laid out by that header */
	char want[32];
	snprintf(want, sizeof want, "%d.%d.%d", TARMAC_VERSION_MAJOR, TARMAC_VERSION_MINOR, TARMAC_VERSION_PATCH);
	if (strcmp(tarmac_version(), want) != 0)
		rw_fatal("Tarmac library is %s but runway was built with tarmac.h %s", tarmac_version(), want);
	tarmac_host h;
	memset(&h, 0, sizeof h);
	h.read_word = no_read;
	h.read_half = no_read_h;
	h.read_byte = no_read_b;
	h.write_word = no_write;
	h.write_half = no_write_h;
	h.write_byte = no_write_b;
	h.swi = swi_hook;
	tarmac *cpu = tarmac_create_profile(TARMAC_CORTEX_A72, &h, TARMAC_PROFILE_USER_ONLY);
	if (!cpu)
		rw_fatal("tarmac_create_profile refused the Cortex-A72 user-mode profile");
	mem_attach(cpu);
	/* Real User mode: MRS reads the CPSR (mode 0x10), MSR changes the flags
	   only. One region over the whole address space. */
	static const uint32_t everywhere[1][2] = { { 0, 0xFFFFFFFFu } };
	tarmac_set_privileged_regions(cpu, everywhere, 1);
	if (!tarmac_set_engine(cpu, (tarmac_engine)opt.engine, TARMAC_CLASS_ALL))
		rw_fatal("Tarmac refused engine %d", opt.engine);
	if (!exactcount_on() && opt.engine == TARMAC_ENGINE_NATIVE)
		tarmac_set_exact_count(cpu, false);
	/* Strict hardware mode (stricthw.c), for testing programs meant for a
	   Pi or another ARM board: code a program changes runs as it was until it says so
	   (OS_SynchroniseCodeAreas, which reaches us as cacheflush) or the
	   mapping changes, as a Pi's instruction cache keeps it. Native code
	   only: the interpreters, and Tarmac's check of a chunk's first word,
	   still see every change. */
	if (stricthw_on()) {
		bool ok = tarmac_set_code_writes_said(cpu, true);
		static int said;
		if (!said++)
			rw_log("Strict hardware: stale code until cacheflush %s; alignment faults for programs, "
			       "execute-never from RISC OS's access privileges (stricthw.c)",
			       ok ? "on" : "refused (not native code)");
	}
	/* Tarmac's code cache: 65,536 chunks and 2^22 armlets, twice Tarmac's
	   default for the Cortex-A72, with its native code as Tarmac sizes it
	   (128 MB on AArch64). Iris running Google's JavaScript has more code in
	   use than the default holds: typing in Google's search box (12 keys at
	   5 a second, tests/iris-typing-mac.sh), the cache emptied every 1.3 to
	   2.5 s, full of chunks. With this it fills its native code instead,
	   about half as often. With the cheaper task switches (mem_packed.c's
	   refresh_mapped), the last letter showed 8.4-8.6 s after the last key,
	   against 11.3-11.8 s (2026-12-07).
	   RUNWAY_CODE_CACHE=CHUNKS[,ARMLETS[,NATIVE_MB]] sets it instead, for
	   measuring (0 keeps Tarmac's default). */
	unsigned long c = 65536, a = 1ul << 22, m = 0;
	const char *cc = getenv("RUNWAY_CODE_CACHE");
	if (cc) {
		c = a = m = 0;
		sscanf(cc, "%lu,%lu,%lu", &c, &a, &m);
	}
	tarmac_code_cache_size s = { (uint32_t)c, (uint32_t)a, (uint64_t)m << 20 };
	tarmac_set_code_cache_size(cpu, &s);
	tarmac_get_code_cache_size(cpu, &s);
	static int logged;
	if (!logged++)
		rw_log("code cache: %u chunks, %u armlets, %llu MB of native code", s.chunks, s.armlets,
		       (unsigned long long)(s.native_bytes >> 20));
	return cpu;
}

struct gthread *thread_new(void)
{
	struct gthread *t = calloc(1, sizeof *t);
	pthread_mutex_init(&t->inval_lock, NULL);
	t->cpu = cpu_create();
	pthread_mutex_lock(&threads_lock);
	t->next = threads;
	threads = t;
	pthread_mutex_unlock(&threads_lock);
	return t;
}

void threads_lock_list(void) { pthread_mutex_lock(&threads_lock); }
void threads_unlock_list(void) { pthread_mutex_unlock(&threads_lock); }
struct gthread *threads_first(void) { return threads; }

struct gthread *thread_find(pid_t tid)
{
	pthread_mutex_lock(&threads_lock);
	for (struct gthread *t = threads; t; t = t->next)
		if (t->tid == tid)
			return t;
	pthread_mutex_unlock(&threads_lock);
	return NULL;
}

static void thread_forget(struct gthread *t)
{
	pthread_mutex_lock(&threads_lock);
	for (struct gthread **p = &threads; *p; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			break;
		}
	pthread_mutex_unlock(&threads_lock);
}

/* The guest's mappings changed over [addr, addr + len): drop any code Tarmac
   translated from there. Tarmac is called only from each processor's own
   thread, so the others are asked to do it at their next exit. */
static void invalidate_host(void *host, uint32_t len);

/* Tarmac's translation counts, summed over the threads, for the window's
   slow-path log */
void threads_chunk_stats(tarmac_chunk_stats *sum)
{
	memset(sum, 0, sizeof *sum);
	pthread_mutex_lock(&threads_lock);
	for (struct gthread *t = threads; t; t = t->next) {
		tarmac_chunk_stats c;
		tarmac_get_chunk_stats(t->cpu, &c);
		uint64_t *d = (uint64_t *)sum, *e = (uint64_t *)&c;
		for (size_t i = 0; i < sizeof c / sizeof(uint64_t); i++)
			d[i] += e[i];
	}
	pthread_mutex_unlock(&threads_lock);
}

/* RUNWAY_CODE_STATS: each thread's own Tarmac counts, by the thread itself
   (they aren't atomic), the first time it runs after each 10 minutes (or
   SECONDS, its value from 2 up), and for the one that ends RISC OS */
static int code_stats = -1;
static void code_stats_log(struct gthread *t, bool last)
{
	if (code_stats < 0) {
		const char *v = getenv("RUNWAY_CODE_STATS");
		int n = v ? atoi(v) : 0;
		code_stats = !v ? 0 : n > 1 ? n : 600;
	}
	if (!code_stats)
		return;
	static _Thread_local uint64_t next;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (!last && (uint64_t)ts.tv_sec < next)
		return;
	next = (uint64_t)ts.tv_sec + (uint64_t)code_stats;
	tarmac_chunk_stats c;
	tarmac_get_chunk_stats(t->cpu, &c);
	rw_log("code stats: epoch %lld thread %d%s: translated %llu, chunks held %llu, armlets held %llu, native bytes %llu, "
	       "evictions %llu, native reclaims %llu, flushes %llu; ranges waiting %zu", (long long)time(NULL), (int)t->tid, last ? " (end)" : "",
	       (unsigned long long)c.translated, (unsigned long long)c.chunks_held, (unsigned long long)c.armlets_held,
	       (unsigned long long)c.native_code_bytes, (unsigned long long)c.evictions, (unsigned long long)c.native_reclaims,
	       (unsigned long long)c.flushes, t->inval_count);
}

void code_stats_end(void)	/* on the thread that ends RISC OS */
{
	if (cur)
		code_stats_log(cur, true);
}

/* Code may have been translated from either of the guest's views (macOS:
   Tarmac's block, or Runway's own for pages the block refuses). */
/* code invalidations, for the window's slow-path log: calls, bytes, and
   the last few ranges, by who asked (inval_why) */
uint64_t inval_calls[4], inval_bytes[4];
uint64_t code_inval_pages, code_kept_pages;
uint32_t inval_last[4][2];
int inval_why;		/* 0 memory map changes, 1 cacheflush */
void threads_invalidate_code(gaddr addr, uint32_t len)
{
	int w = inval_why & 3;
	__atomic_add_fetch(&inval_calls[w], 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&inval_bytes[w], len, __ATOMIC_RELAXED);
	inval_last[w][0] = addr;
	inval_last[w][1] = len;
	/* RUNWAY_INVAL_TRACE=FILE: every invalidation, "SECONDS WHY ADDRESS
	   LENGTH" (WHY 0 a memory map change, 1 cacheflush), for measuring a
	   JIT's churn */
	static FILE *trace;
	static int trace_state;
	if (!trace_state) {
		const char *tf = rw_getenv("RUNWAY_INVAL_TRACE");
		trace = tf ? fopen(tf, "w") : NULL;
		trace_state = 1;
	}
	if (trace) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		fprintf(trace, "%.4f %d %08x %x\n", ts.tv_sec + ts.tv_nsec / 1e9, w, addr, len);
	}
	invalidate_host(mem_code_ptr(addr), len);
	if (mem_code_ptr(addr) != G(addr))
		invalidate_host(G(addr), len);
}

static void invalidate_host(void *host, uint32_t len)
{
	pthread_mutex_lock(&threads_lock);
	for (struct gthread *t = threads; t; t = t->next) {
		if (t == cur) {
			tarmac_invalidate_code(t->cpu, host, len);
			continue;
		}
		/* A thread waiting in a system call takes none until it runs
		   again (RISC OS's waits for ever on its own): a range already
		   there isn't put in twice, and past INVAL_MAX of them all its
		   translated code goes instead */
		pthread_mutex_lock(&t->inval_lock);
		if (t->inval_count < INVAL_MAX) {
			size_t k = t->inval_count;
			while (k > 0 && !((uint8_t *)t->inval[k - 1].host <= (uint8_t *)host &&
					  (uint8_t *)t->inval[k - 1].host + t->inval[k - 1].len >= (uint8_t *)host + len))
				k--;
			if (!k) {
				t->inval[t->inval_count] = (struct inval){ host, len };
				__atomic_store_n(&t->inval_count, t->inval_count + 1, __ATOMIC_SEQ_CST);
			}
		}
		pthread_mutex_unlock(&t->inval_lock);
		tarmac_stop(t->cpu);
	}
	pthread_mutex_unlock(&threads_lock);
}

/* Code translated from host memory outside the guest's block: a view of a
   file that Tarmac's tables point at for indirect pages (mem_packed.c) */
void threads_invalidate_host(void *host, uint32_t len)
{
	if (len)
		invalidate_host(host, len);
}

static void apply_invalidations(struct gthread *t)
{
	if (!__atomic_load_n(&t->inval_count, __ATOMIC_RELAXED))
		return;
	pthread_mutex_lock(&t->inval_lock);
	if (t->inval_count == INVAL_MAX)
		tarmac_invalidate_all_code(t->cpu);
	else
		for (size_t i = 0; i < t->inval_count; i++)
			tarmac_invalidate_code(t->cpu, t->inval[i].host, t->inval[i].len);
	t->inval_count = 0;
	pthread_mutex_unlock(&t->inval_lock);
}

/* An exit Runway can't handle, in the log: the instruction as Tarmac gives
   it, the memory around it as raw bytes (in memory order, so a disassembler
   such as Capstone's cstool can take them as they are, with the command
   line to do so) and the registers. No disassembly of our own: an
   independent one is the check. */
static void dump_state(struct gthread *t, const char *why, const tarmac_exit *x)
{
	tarmac_user_state s;
	tarmac_get_user_state(t->cpu, &s);
	bool thumb = x->flags & TARMAC_EXIT_FLAG_THUMB;
	if (thumb)	/* the Thumb encoding: hw1 << 16 | hw2 for 32-bit, a halfword for 16-bit */
		rw_log("thread %d: %s at pc %08x: Thumb %s %0*x", t->tid, why, x->pc,
		       (x->instruction >> 16) ? "32-bit" : "16-bit", (x->instruction >> 16) ? 8 : 4, x->instruction);
	else
		rw_log("thread %d: %s at pc %08x: ARM %08x", t->tid, why, x->pc, x->instruction);
	/* 16 bytes before the instruction and 16 from it, as far as they're mapped */
	gaddr from = (x->pc & ~3u) - 16;
	char hex[3 * 32 + 1] = "";
	int nb = 0;
	gaddr first = 0;
	for (int i = 0; i < 32; i++) {
		gaddr a = from + (gaddr)i;
		if (!mem_ok(a & ~(GPAGE - 1), 1, false)) {
			if (nb)
				break;
			continue;
		}
		if (!nb)
			first = a;
		snprintf(hex + 3 * nb, 4, "%02x ", *(uint8_t *)G(a));
		nb++;
	}
	if (nb) {
		hex[3 * nb - 1] = 0;
		rw_log("  bytes at %08x: %s", first, hex);
		rw_log("  disassemble: cstool %s \"%s\" 0x%x", thumb ? "thumb" : "arm", hex, first);
	}
	if (x->reason == TARMAC_EXIT_DATA_ABORT)
		rw_log("  address %08x, flags %x", x->address, x->flags);
	for (int i = 0; i < 16; i += 4)
		rw_log("  r%-2d %08x  r%-2d %08x  r%-2d %08x  r%-2d %08x", i, s.r[i], i + 1, s.r[i + 1], i + 2,
		       s.r[i + 2], i + 3, s.r[i + 3]);
	rw_log("  cpsr %08x (%s)  tpidruro %08x", s.cpsr, (s.cpsr & (1u << 5)) ? "Thumb" : "ARM", s.tpidruro);
}

#define ESR_IL (1u << 25)
#define ESR_EC_UNKNOWN 0x00u
#define ESR_EC_IABT_LOW 0x20u
#define ESR_EC_DABT_LOW 0x24u
#define ESR_WNR (1u << 6)
#define FSC_TRANSLATION_L3 0x07u
#define FSC_PERMISSION_L3 0x0Fu
#define FSC_ALIGNMENT 0x21u

/* An exit that is a synchronous signal for the guest: the siginfo and the
   frame's extra words, as a 64-bit kernel gives them to a 32-bit process
   (error_code is the ESR). */
bool runway_counting(void);
/* RUNWAY_SVC_COUNTS: undefined instructions (SIGILL) by instruction and
   address, the top ones logged every 10 s with the SVC exits */
#define UNDC 64
static struct { uint32_t ins, pc; uint64_t n; } undc[UNDC];
static pthread_mutex_t undc_lock = PTHREAD_MUTEX_INITIALIZER;
static void undef_count(uint32_t ins, uint32_t pc)
{
	if (!runway_counting())
		return;
	pthread_mutex_lock(&undc_lock);
	unsigned h = (ins * 31u + (pc >> 1)) % UNDC;
	for (unsigned k = 0; k < UNDC; k++, h = (h + 1) % UNDC)
		if (!undc[h].n || (undc[h].ins == ins && undc[h].pc == pc)) {
			undc[h].ins = ins, undc[h].pc = pc, undc[h].n++;
			break;
		}
	pthread_mutex_unlock(&undc_lock);
}
static void undef_log(void)
{
	pthread_mutex_lock(&undc_lock);
	for (int k = 0; k < 6; k++) {
		int bi = -1;
		for (int i = 0; i < UNDC; i++)
			if (undc[i].n && (bi < 0 || undc[i].n > undc[bi].n))
				bi = i;
		if (bi < 0)
			break;
		rw_log("undefined, 10 s: %llu of %08x at %08x", (unsigned long long)undc[bi].n, undc[bi].ins, undc[bi].pc);
		undc[bi].n = 0;
	}
	memset(undc, 0, sizeof undc);
	pthread_mutex_unlock(&undc_lock);
}
/* MRC p15, 0, Rt, c9, c14, 0: PMUSERENR, which user mode may always read, and
   which reads as 0 on Linux: the performance counters aren't for programs.
   Tarmac has none, so it is undefined there. x264 looks at it as it starts
   (FFmpeg's H.264 encoder, which got SIGILL). */
static bool pmu_read(tarmac *cpu, const tarmac_exit *x)
{
	unsigned rt = x->instruction >> 12 & 15;
	if ((x->instruction & 0x0FFF0FFFu) != 0x0E190F1Eu || x->instruction >> 28 == 15 || rt == 15 ||
	    (x->flags & TARMAC_EXIT_FLAG_THUMB))
		return false;
	tarmac_user_state s;
	tarmac_get_user_state(cpu, &s);
	s.r[rt] = 0;
	s.r[15] = x->pc + 4;
	tarmac_set_user_state(cpu, &s);
	return true;
}

uint64_t guest_aborts, guest_undefs;	/* for the window's slow-path log */
uint32_t guest_undef_last[2];		/* the last undefined instruction and its pc */
static void fault_signal(struct gthread *t, const tarmac_exit *x)
{
	if (x->reason == TARMAC_EXIT_UNDEFINED) {
		__atomic_add_fetch(&guest_undefs, 1, __ATOMIC_RELAXED);
		guest_undef_last[0] = x->instruction;
		guest_undef_last[1] = x->pc;
		undef_count(x->instruction, x->pc);
	} else
		__atomic_add_fetch(&guest_aborts, 1, __ATOMIC_RELAXED);
	tarmac_user_state s;
	tarmac_get_user_state(t->cpu, &s);
	struct siginfo32 info;
	struct sigframe_extra e = { 0, 0, 0 };
	switch (x->reason) {
	case TARMAC_EXIT_DATA_ABORT:
	case TARMAC_EXIT_PREFETCH_ABORT: {
		bool fetch = x->reason == TARMAC_EXIT_PREFETCH_ABORT;
		gaddr addr = fetch ? x->pc : x->address;
		bool align = !fetch && (x->flags & TARMAC_EXIT_FLAG_ALIGNMENT);
		bool write = !fetch && (x->flags & TARMAC_EXIT_FLAG_WRITE);
		bool mapped = mem_ok(addr & ~(GPAGE - 1), 1, false) || mem_ok(addr & ~(GPAGE - 1), 1, true);
		bool past = false;
		if (!align)
			(void)mem_abort_recheck(addr, &past);
		if (align)
			sig_init_info(&info, 7 /* SIGBUS */, 1 /* BUS_ADRALN */);
		else if (past)	/* a shared file's page past its end, as mmap(2) says */
			sig_init_info(&info, 7 /* SIGBUS */, 2 /* BUS_ADRERR */);
		else
			sig_init_info(&info, 11 /* SIGSEGV */, mapped ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */);
		info.f[0] = addr;	/* si_addr */
		e.trap_no = 14;
		e.error_code = (fetch ? ESR_EC_IABT_LOW : ESR_EC_DABT_LOW) << 26 | ESR_IL | (write ? ESR_WNR : 0) |
			       (align ? FSC_ALIGNMENT : mapped ? FSC_PERMISSION_L3 : FSC_TRANSLATION_L3);
		e.fault_address = addr;
		break;
	}
	case TARMAC_EXIT_UNDEFINED:
		if (!(x->flags & TARMAC_EXIT_FLAG_THUMB) && (x->instruction & 0x0FB00FF0u) == 0x01000090u)	/* SWP, SWPB: question Q1 */
			rw_log("SWP%s at pc %08x: SIGILL", (x->instruction & (1u << 22)) ? "B" : "", x->pc);
		sig_init_info(&info, 4 /* SIGILL */, 1 /* ILL_ILLOPC */);
		info.f[0] = x->pc;
		e.trap_no = 6;
		e.error_code = ESR_EC_UNKNOWN << 26 | ESR_IL;
		break;
	default:	/* BKPT */
		sig_init_info(&info, 5 /* SIGTRAP */, 1 /* TRAP_BRKPT */);
		info.f[0] = x->pc;
		break;
	}
	sig_force(t, &s, &info, &e);
	tarmac_set_user_state(t->cpu, &s);
}

/* SIGSYS from the seccomp filter (seccomp(2)): registers as at the SVC, the
   PC after it. */
static void sigsys(struct gthread *t, tarmac_user_state *s, uint32_t action)
{
	struct siginfo32 info;
	sig_init_info(&info, 31, 1 /* SYS_SECCOMP */);
	info.errno_ = (int32_t)(action & 0xffff);	/* SECCOMP_RET_DATA */
	info.f[0] = s->r[15];			/* si_call_addr */
	info.f[1] = s->r[7];			/* si_syscall */
	info.f[2] = AUDIT_ARCH_ARM;		/* si_arch */
	sig_force(t, s, &info, NULL);
}

/* The fast path for RISC OS SWIs: inside the run, an SVC the
   filter traps enters the guest's SIGSYS handler at once, with a frame that
   leaves out the VFP record (its magic 0, so rt_sigreturn leaves VFP alone)
   and the siginfo words a SIGSYS handler doesn't read. Anything else (a
   Linux call, a signal waiting, SIGSYS blocked or not handled) ends the run
   with an SVC exit, for the full path. */
static uint64_t fast_swis, slow_swis;
uint64_t guest_insns, guest_run_ns;
static uint64_t out_ns[5], out_n[5];	/* (RUNWAY_SVC_COUNTS) */
static uint64_t nr_ns[512], nr_n[512];

/* RUNWAY_SVC_COUNTS: the 10-second counts (SVC exits, signals, clock SWIs,
   time between runs); read once */
static int svc_counts = -1;
static uint32_t site_lo;	/* RUNWAY_SITE_LO */
static bool counting(void)
{
	if (svc_counts < 0) {
		svc_counts = getenv("RUNWAY_SVC_COUNTS") != NULL;
		if (getenv("RUNWAY_SITE_LO"))
			site_lo = (uint32_t)strtoul(getenv("RUNWAY_SITE_LO"), NULL, 0);
	}
	return svc_counts;
}
bool runway_counting(void)
{
	return counting();
}
static uint64_t swi_clock_n[5];
static struct { uint32_t swi, off; uint64_t n; } site_tab[256];
static void site_note(uint32_t swi, uint32_t off)
{
	unsigned h = (off * 2654435761u) >> 24;
	for (unsigned i = 0; i < 256; i++, h = (h + 1) & 255) {
		if (site_tab[h].n && (site_tab[h].off != off || site_tab[h].swi != swi))
			continue;
		site_tab[h].swi = swi, site_tab[h].off = off;
		__atomic_add_fetch(&site_tab[h].n, 1, __ATOMIC_RELAXED);
		return;
	}
}
static bool swi_hook(void *ctx, tarmac *cpu, uint32_t instruction)
{
	(void)ctx;
	struct gthread *t = cur;
	if (svc_counts > 0) {	/* OS_Hardware and OS_ReadMonotonicTime, X or not, direct or through OS_CallASWI(R12) */
		uint32_t n = instruction & 0xFDFFFFu;
		if (n == 0x7A)
			__atomic_add_fetch(&swi_clock_n[0], 1, __ATOMIC_RELAXED);
		else if (n == 0x42)
			__atomic_add_fetch(&swi_clock_n[1], 1, __ATOMIC_RELAXED);
		else if (n == 0x71 || n == 0x6F) {	/* OS_CallASWIR12, OS_CallASWI */
			tarmac_user_state q;
			tarmac_get_user_state(cpu, &q);
			uint32_t m = (n == 0x71 ? q.r[12] : q.r[10]) & 0xFDFFFFu;
			if (m == 0x7A)
				__atomic_add_fetch(&swi_clock_n[2], 1, __ATOMIC_RELAXED);
			else if (m == 0x42)
				__atomic_add_fetch(&swi_clock_n[3], 1, __ATOMIC_RELAXED);
			if (m == 0x7A && q.r[9] == 21)
				__atomic_add_fetch(&swi_clock_n[4], 1, __ATOMIC_RELAXED);
			/* (diagnostic) SWIs called through OS_CallASWIR12 from
			   RUNWAY_SITE_LO..+16 MB (a library's address), by SWI and call site */
			if (site_lo && q.r[14] - site_lo < 0x1000000u)
				site_note(m, q.r[14] - site_lo);
		}
	}
	if (!opt.fast_swi || __atomic_load_n(&t->sig_check, __ATOMIC_ACQUIRE))
		return false;
	tarmac_user_state s;
	tarmac_get_user_state(cpu, &s);
	/* in the hook r[15] is the SVC's own address: 4 bytes in ARM, 2 in
	   Thumb (whose SVC is 16-bit only) */
	gaddr pc_after = s.r[15] + ((s.cpsr & (1u << 5)) ? 2 : 4);
	if (stricthw_swi(&s, instruction, pc_after)) {	/* OS_MMUControl 0 */
		tarmac_set_user_state(cpu, &s);
		return true;
	}
	uint32_t action = seccomp_check(t, &s, pc_after);
	if ((action & SECCOMP_RET_ACTION_FULL) != SECCOMP_RET_TRAP)
		return false;
	if ((t->sigmask & (1ull << 30)) || sigactions[31].handler <= 1)
		return false;
	s.r[15] = pc_after;
	struct siginfo32 info;
	sig_init_info(&info, 31, 1 /* SYS_SECCOMP */);
	info.errno_ = (int32_t)(action & 0xffff);
	info.f[0] = pc_after;
	info.f[1] = s.r[7];
	info.f[2] = AUDIT_ARCH_ARM;
	if (!sig_setup_frame(t, &s, 31, &info, NULL, false))
		return false;
	tarmac_set_user_state(cpu, &s);
	fast_swis++;
	return true;
}

/* RUNWAY_SVC_COUNTS: the Linux calls through an SVC exit, counted by number
   and the SVC's address, the top ones logged every 10 s (for choosing what
   to answer in the hook) */
#define SVCC 256
static struct { uint32_t nr, pc; uint64_t n; } svcc[SVCC];
static uint64_t svcc_t0;
static pthread_mutex_t svcc_lock = PTHREAD_MUTEX_INITIALIZER;
static void svc_count(uint32_t nr, uint32_t pc)
{
	if (!counting())
		return;
	pthread_mutex_lock(&svcc_lock);
	unsigned h = (nr * 31u + (pc >> 2)) % SVCC;
	for (unsigned k = 0; k < SVCC; k++, h = (h + 1) % SVCC)
		if (!svcc[h].n || (svcc[h].nr == nr && svcc[h].pc == pc)) {
			svcc[h].nr = nr, svcc[h].pc = pc, svcc[h].n++;
			break;
		}
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t now = (uint64_t)ts.tv_sec;
	if (!svcc_t0)
		svcc_t0 = now;
	if (now - svcc_t0 >= 10) {
		svcc_t0 = now;
		static uint64_t f0, s0;
		uint64_t f = __atomic_load_n(&fast_swis, __ATOMIC_RELAXED), sl = slow_swis;
		rw_log("SWIs, 10 s: %llu in the run, %llu through an exit", (unsigned long long)(f - f0),
		       (unsigned long long)(sl - s0));
		f0 = f, s0 = sl;
		static uint64_t i0, k0;
		uint64_t ci = __atomic_load_n(&code_inval_pages, __ATOMIC_RELAXED),
			 ck = __atomic_load_n(&code_kept_pages, __ATOMIC_RELAXED);
		rw_log("file mappings, 10 s: code of %llu pages invalidated, %llu kept", (unsigned long long)(ci - i0),
		       (unsigned long long)(ck - k0));
		i0 = ci, k0 = ck;
#if defined(__APPLE__) || defined(_WIN32)
		/* native code's flat-map accesses the host refused, each then
		   going through the page tables: Tarmac recompiles a chunk for
		   each instruction that keeps faulting, a cost no guest profile
		   shows (hundreds a second is worth a look) */
		static uint64_t ff0;
		uint64_t ff = mem_flat_faults();
		rw_log("flat-map faults, 10 s: %llu", (unsigned long long)(ff - ff0));
		ff0 = ff;
#endif
		extern uint64_t sig_sent_n[65], sig_handled_n[65];
		static uint64_t ss0[65], sh0[65];
		char sb[400] = "";
		for (int g = 1, o = 0; g < 64 && o < 380; g++) {
			uint64_t a = sig_sent_n[g] - ss0[g], h = sig_handled_n[g] - sh0[g];
			ss0[g] = sig_sent_n[g], sh0[g] = sig_handled_n[g];
			if (a || h)
				o += snprintf(sb + o, sizeof sb - o, " %d: %llu sent, %llu handled;", g, (unsigned long long)a,
					      (unsigned long long)h);
		}
		rw_log("signals, 10 s:%s", sb);
		{
			static uint64_t c0[5];
			rw_log("clock SWIs, 10 s: OS_Hardware %llu, OS_ReadMonotonicTime %llu; through OS_CallASWI(R12): %llu (counter reads %llu), %llu",
			       (unsigned long long)(swi_clock_n[0] - c0[0]), (unsigned long long)(swi_clock_n[1] - c0[1]),
			       (unsigned long long)(swi_clock_n[2] - c0[2]), (unsigned long long)(swi_clock_n[4] - c0[4]),
			       (unsigned long long)(swi_clock_n[3] - c0[3]));
			for (int k = 0; k < 5; k++)
				c0[k] = swi_clock_n[k];
		}
		if (site_lo) {
			static uint64_t sn0[256];
			char sb2[600] = "";
			for (int i = 0, o = 0; i < 256 && o < 560; i++) {
				uint64_t d = site_tab[i].n - sn0[i];
				sn0[i] = site_tab[i].n;
				if (d)
					o += snprintf(sb2 + o, sizeof sb2 - o, " %x@%x %llu;", site_tab[i].swi, site_tab[i].off,
						      (unsigned long long)d);
			}
			rw_log("SWI sites, 10 s:%s", sb2);
		}
		{
			extern uint64_t sig40_gap[2][6];
			static uint64_t g0[2][6];
			uint64_t d[2][6];
			for (int w = 0; w < 2; w++)
				for (int b = 0; b < 6; b++)
					d[w][b] = sig40_gap[w][b] - g0[w][b], g0[w][b] = sig40_gap[w][b];
			rw_log("signal 40 gaps (<2, <8, <12, <20, <50, more ms): sent %llu %llu %llu %llu %llu %llu; handled %llu %llu %llu %llu %llu %llu",
			       (unsigned long long)d[0][0], (unsigned long long)d[0][1], (unsigned long long)d[0][2], (unsigned long long)d[0][3], (unsigned long long)d[0][4], (unsigned long long)d[0][5],
			       (unsigned long long)d[1][0], (unsigned long long)d[1][1], (unsigned long long)d[1][2], (unsigned long long)d[1][3], (unsigned long long)d[1][4], (unsigned long long)d[1][5]);
		}
		undef_log();
		static uint64_t on0[5], oc0[5], gi0, gr0;
		uint64_t gi = __atomic_load_n(&guest_insns, __ATOMIC_RELAXED), gr = __atomic_load_n(&guest_run_ns, __ATOMIC_RELAXED);
		static const char *const why[5] = { "budget/none", "rt_sigreturn", "other SVC", "undefined", "other" };
		char ob[400];
		int o = snprintf(ob, sizeof ob, "in the run %.2f s (%.0f MIPS); between runs:", (gr - gr0) / 1e9,
				 gr > gr0 ? (gi - gi0) / ((gr - gr0) / 1e3) : 0.0);
		for (int k = 0; k < 5; k++) {
			uint64_t dn = out_ns[k] - on0[k], dc = out_n[k] - oc0[k];
			on0[k] = out_ns[k], oc0[k] = out_n[k];
			if (dc)
				o += snprintf(ob + o, sizeof ob - o, " %s %llu, %.3f s (%.2f us each);", why[k],
					      (unsigned long long)dc, dn / 1e9, dn / 1e3 / dc);
		}
		gi0 = gi, gr0 = gr;
		rw_log("time, 10 s: %s", ob);
		static uint64_t nn0[512], nc0[512];
		uint64_t dns[512], dnc[512];
		for (int k = 0; k < 512; k++) {
			dns[k] = nr_ns[k] - nn0[k], dnc[k] = nr_n[k] - nc0[k];
			nn0[k] = nr_ns[k], nc0[k] = nr_n[k];
		}
		for (int r = 0; r < 8; r++) {
			int bi = -1;
			for (int k = 0; k < 512; k++)
				if (dnc[k] && dns[k] < (1ull << 62) && (bi < 0 || dns[k] > dns[bi]))
					bi = k;
			if (bi < 0)
				break;
			rw_log("Linux call time, 10 s: %s (%d) %llu calls, %.3f s, %.2f us each", (bi < (int)(sizeof arm_nr_names / sizeof arm_nr_names[0]) && arm_nr_names[bi]) ? arm_nr_names[bi] : "?", bi,
			       (unsigned long long)dnc[bi], dns[bi] / 1e9, dns[bi] / 1e3 / dnc[bi]);
			dns[bi] = 0, dnc[bi] = 0;
		}
		for (int k = 0; k < 8; k++) {
			int bi = -1;
			for (int i = 0; i < SVCC; i++)
				if (svcc[i].n && (bi < 0 || svcc[i].n > svcc[bi].n))
					bi = i;
			if (bi < 0)
				break;
			rw_log("SVC exits, 10 s: %llu of call %u at %08x", (unsigned long long)svcc[bi].n, svcc[bi].nr,
			       svcc[bi].pc);
			svcc[bi].n = 0;
		}
		memset(svcc, 0, sizeof svcc);
	}
	pthread_mutex_unlock(&svcc_lock);
}

static void handle_svc(struct gthread *t, const tarmac_exit *x)
{
	tarmac_user_state s;
	tarmac_get_user_state(t->cpu, &s);
	gaddr pc_after = s.r[15];
	svc_count(s.r[7], pc_after - 4);
	if (stricthw_swi(&s, x->instruction, pc_after)) {	/* OS_MMUControl 0 */
		tarmac_set_user_state(t->cpu, &s);
		return;
	}
	uint32_t action = seccomp_check(t, &s, pc_after);
	switch (action & SECCOMP_RET_ACTION_FULL) {
	case SECCOMP_RET_ALLOW:
	case SECCOMP_RET_LOG:
		run_unlock();
		do_syscall(t, &s);
		run_lock(t);
		break;
	case SECCOMP_RET_ERRNO:
		s.r[0] = (uint32_t)-(int32_t)(action & 0xffff);
		break;
	case SECCOMP_RET_TRAP:
		slow_swis++;
		sigsys(t, &s, action);
		break;
	default:
		rw_log("seccomp: action %08x kills the process", action);
		dump_state(t, "SVC", x);
		fflush_all();
		host_exit_group(128 + 31);
	}
	tarmac_set_user_state(t->cpu, &s);
}

/* Quitting with a Tarmac built with TARMAC_COMPILE_PROFILE whose counts
   (TARMAC_FLAT_FAULTS) are written by tarmac_destroy: each guest thread
   destroys its processor at its next return from tarmac_run. Waits up to
   secs for them. */
static int destroy_for_profile, destroyed_for_profile;
void threads_destroy_for_profile(double secs)
{
	int n = 0;
	pthread_mutex_lock(&threads_lock);
	for (struct gthread *t = threads; t; t = t->next)
		n++;
	__atomic_store_n(&destroy_for_profile, 1, __ATOMIC_RELEASE);
	for (struct gthread *t = threads; t; t = t->next)
		tarmac_stop(t->cpu);
	pthread_mutex_unlock(&threads_lock);
	for (int ms = 0; ms < secs * 1000 && __atomic_load_n(&destroyed_for_profile, __ATOMIC_ACQUIRE) < n; ms += 10)
		usleep(10000);
	rw_log("profile: %d of %d processors destroyed for their counts", destroyed_for_profile, n);
	/* with TARMAC_FLAT_FAULTS=FILE: FILE.maps, the guest's memory map, and
	   FILE.bytes, 32 bytes round each of the top 8 instructions, for
	   finding and disassembling them */
	const char *ff = getenv("TARMAC_FLAT_FAULTS");
	if (!ff || !*ff)
		return;
	char path[1024];
	snprintf(path, sizeof path, "%s.maps", ff);
	FILE *m = fopen(path, "w");
	if (m) {
		char buf[4096];
		uint32_t c = 0;
		size_t k;
		while ((k = mem_maps_text(&c, buf, sizeof buf)) > 0)
			fwrite(buf, 1, k, m);
		fclose(m);
	}
	FILE *in = fopen(ff, "r");
	snprintf(path, sizeof path, "%s.bytes", ff);
	FILE *out = fopen(path, "w");
	char line[256];
	int got = 0;
	while (in && out && got < 8 && fgets(line, sizeof line, in)) {
		unsigned a;
		if (sscanf(line, " %x %*u", &a) != 1 || a < 0x1000)
			continue;
		gaddr from = (a & ~3u) - 16;
		fprintf(out, "%08x:", from);
		for (int i = 0; i < 32; i++)
			fprintf(out, mem_ok(from + i, 1, false) ? " %02x" : " ??", mem_ok(from + i, 1, false) ? *(uint8_t *)G(from + i) : 0);
		fprintf(out, "\n");
		got++;
	}
	if (in)
		fclose(in);
	if (out)
		fclose(out);
}

void thread_run(struct gthread *t)
{
	cur = t;
	if (!t->tid)		/* (thread_start gave the others theirs: once only) */
		t->tid = host_gettid();
	t->pthread = pthread_self();
	host_thread_start(t);
	run_lock(t);
	for (;;) {
		if (run_wanted()) {
			run_unlock();
			run_lock(t);
		}
		if (code_stats)	/* (before the ranges are taken, to count them) */
			code_stats_log(t, false);
		apply_invalidations(t);
		stricthw_apply(t->cpu);
		sig_deliver_pending(t);
		struct timespec r0, r1;
		clock_gettime(CLOCK_MONOTONIC, &r0);
		/* (RUNWAY_SVC_COUNTS: time between runs, by why the last one
		   ended: 0 none, 1 SVC rt_sigreturn, 2 other SVC, 3 undefined,
		   4 other) */
		if (svc_counts > 0 && t->out_why) {
			uint64_t d = (uint64_t)((r0.tv_sec - t->out_t.tv_sec) * 1000000000LL + (r0.tv_nsec - t->out_t.tv_nsec));
			__atomic_add_fetch(&out_ns[t->out_why], d, __ATOMIC_RELAXED);
			__atomic_add_fetch(&out_n[t->out_why], 1, __ATOMIC_RELAXED);
			if (t->out_why == 2 && t->out_nr < 512) {
				__atomic_add_fetch(&nr_ns[t->out_nr], d, __ATOMIC_RELAXED);
				__atomic_add_fetch(&nr_n[t->out_nr], 1, __ATOMIC_RELAXED);
			}
		}
		int ran = tarmac_run(t->cpu, 1 << 22);
		clock_gettime(CLOCK_MONOTONIC, &r1);
		if (__atomic_load_n(&destroy_for_profile, __ATOMIC_ACQUIRE)) {
			/* quitting with a profiling Tarmac: its counts are
			   written as the processor is destroyed */
			run_unlock();
			/* Tarmac writes every processor's exit profile to the one file:
			   each thread's own first, as FILE.TID */
			const char *ep = getenv("TARMAC_EXIT_PROFILE");
			if (ep && *ep) {
				char p[1024];
				snprintf(p, sizeof p, "%s.%d", ep, (int)t->tid);
				tarmac_write_exit_profile(t->cpu, p);
			}
			tarmac_destroy(t->cpu);
			__atomic_add_fetch(&destroyed_for_profile, 1, __ATOMIC_RELEASE);
			for (;;)
				pause();
		}
		__atomic_add_fetch(&guest_insns, (uint64_t)(ran > 0 ? ran : 0), __ATOMIC_RELAXED);
		__atomic_add_fetch(&guest_run_ns,
				   (uint64_t)((r1.tv_sec - r0.tv_sec) * 1000000000LL + (r1.tv_nsec - r0.tv_nsec)),
				   __ATOMIC_RELAXED);
		tarmac_exit x;
		tarmac_get_exit(t->cpu, &x);
		t->out_t = r1;
		if (svc_counts <= 0)
			;
		else if (x.reason == TARMAC_EXIT_SVC) {
			tarmac_user_state us;
			tarmac_get_user_state(t->cpu, &us);
			t->out_why = us.r[7] == 173 ? 1 : 2;
			t->out_nr = us.r[7];
		} else
			t->out_why = x.reason == TARMAC_EXIT_NONE ? 0 : x.reason == TARMAC_EXIT_UNDEFINED ? 3 : 4;
		switch (x.reason) {
		case TARMAC_EXIT_NONE:
			break;
		case TARMAC_EXIT_SVC:
			handle_svc(t, &x);
			break;
		case TARMAC_EXIT_UNDEFINED:
		case TARMAC_EXIT_PREFETCH_ABORT:
		case TARMAC_EXIT_DATA_ABORT:
		case TARMAC_EXIT_BKPT:
			if (x.reason == TARMAC_EXIT_UNDEFINED && pmu_read(t->cpu, &x))
				break;
			/* a file mapped shared grew some way not seen: go again */
			if (x.reason != TARMAC_EXIT_UNDEFINED && x.reason != TARMAC_EXIT_BKPT &&
			    !(x.flags & TARMAC_EXIT_FLAG_NOT_EXEC)) {	/* (Strict hardware: no remap fixes it) */
				bool past;
				if (mem_abort_recheck(x.reason == TARMAC_EXIT_DATA_ABORT ? x.address : x.pc, &past))
					break;
			}
			if (opt.strace || opt.log_faults)
				dump_state(t, "a fault", &x);
			fault_signal(t, &x);
			break;
		case TARMAC_EXIT_UNSUPPORTED: {
			/* An instruction (or a change to a state, such as Thumb)
			   the processor has but Tarmac doesn't run yet: the program
			   gets SIGILL there, as for an undefined instruction, so
			   RISC OS stops that program with an error rather than
			   Runway stopping altogether. Logged each time, with the
			   registers, the first 20 times. */
			static unsigned nlog;
			if (nlog < 20) {
				nlog++;
				dump_state(t, "an instruction Tarmac doesn't run yet (UNSUPPORTED), given to the program as SIGILL", &x);
			}
			tarmac_exit u = x;
			u.reason = TARMAC_EXIT_UNDEFINED;
			fault_signal(t, &u);
			break;
		}
		default:
			dump_state(t, "a stop from Tarmac runway doesn't know", &x);
			host_exit_group(126);
		}
	}
}

void swi_stats(uint64_t *fast, uint64_t *slow)
{
	*fast = __atomic_load_n(&fast_swis, __ATOMIC_RELAXED);
	*slow = slow_swis;
}

void thread_exit(struct gthread *t, int status)
{
	(void)status;
	if (t->clear_child_tid && mem_ok(t->clear_child_tid, 4, true)) {
		__atomic_store_n((uint32_t *)G(t->clear_child_tid), 0, __ATOMIC_SEQ_CST);
		host_futex_wake(t->clear_child_tid, 1);
	}
	thread_forget(t);
	host_thread_end(t);
	tarmac_destroy(t->cpu);
	pthread_exit(NULL);
}

/* clone(2) for a thread: CLONE_VM with CLONE_THREAD and CLONE_SIGHAND. */
#define A_CLONE_VM 0x00000100u
#define A_CLONE_FS 0x00000200u
#define A_CLONE_FILES 0x00000400u
#define A_CLONE_SIGHAND 0x00000800u
#define A_CLONE_VFORK 0x00004000u
#define A_CLONE_THREAD 0x00010000u
#define A_CLONE_SYSVSEM 0x00040000u
#define A_CLONE_SETTLS 0x00080000u
#define A_CLONE_PARENT_SETTID 0x00100000u
#define A_CLONE_CHILD_CLEARTID 0x00200000u
#define A_CLONE_DETACHED 0x00400000u
#define A_CLONE_CHILD_SETTID 0x01000000u

struct start {
	struct gthread *t;
	tarmac_user_state s;
	tarmac_vfp_state v;
	uint32_t flags;
	gaddr ctid;
	pthread_mutex_t m;
	pthread_cond_t c;
	bool started;
	gaddr ptid;
	pid_t tid;
};

static void *thread_start(void *arg)
{
	struct start *st = arg;
	struct gthread *t = st->t;
	cur = t;
	t->tid = host_gettid();
	t->pthread = pthread_self();
	host_thread_start(t);
	tarmac_set_user_state(t->cpu, &st->s);
	tarmac_set_vfp_state(t->cpu, &st->v);
	if ((st->flags & A_CLONE_CHILD_SETTID) && mem_ok(st->ctid, 4, true))
		memcpy(G(st->ctid), &t->tid, 4);
	/* the parent's copy too, before the thread can run: glibc has both at
	   one address, and a thread that ended first had its ID put back after
	   it was cleared, so that joining it never returned */
	if ((st->flags & A_CLONE_PARENT_SETTID) && mem_ok(st->ptid, 4, true))
		memcpy(G(st->ptid), &t->tid, 4);
	st->tid = t->tid;
	pthread_mutex_lock(&st->m);
	st->started = true;
	pthread_cond_signal(&st->c);
	pthread_mutex_unlock(&st->m);	/* st is the parent's from here on */
	thread_run(t);
}

int64_t thread_clone(struct gthread *p, tarmac_user_state *s, uint32_t flags, gaddr newsp, gaddr ptid, gaddr tls,
		     gaddr ctid)
{
	const uint32_t thread = A_CLONE_VM | A_CLONE_THREAD | A_CLONE_SIGHAND;
	if ((flags & thread) != thread || (flags & A_CLONE_VFORK)) {
		rw_log("clone flags %08x: only threads are built (fork is a later milestone)", flags);
		return -ENOSYS;
	}
	struct gthread *t = thread_new();
	t->sigmask = p->sigmask;
	t->filters = sfilter_ref(p->filters);
	t->no_new_privs = p->no_new_privs;
	memcpy(t->name, p->name, sizeof t->name);
	if (flags & A_CLONE_CHILD_CLEARTID)
		t->clear_child_tid = ctid;

	struct start st = { .t = t, .s = *s, .flags = flags, .ctid = ctid, .ptid = ptid };
	tarmac_get_vfp_state(p->cpu, &st.v);
	st.s.r[0] = 0;
	if (newsp)
		st.s.r[13] = newsp;
	if (flags & A_CLONE_SETTLS)
		st.s.tpidruro = tls;
	pthread_mutex_init(&st.m, NULL);
	pthread_cond_init(&st.c, NULL);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&attr, 1 << 20);
	int e = pthread_create(&t->pthread, &attr, thread_start, &st);
	pthread_attr_destroy(&attr);
	if (e) {
		thread_forget(t);
		tarmac_destroy(t->cpu);
		return -e;
	}
	pthread_mutex_lock(&st.m);
	while (!st.started)
		pthread_cond_wait(&st.c, &st.m);
	pthread_mutex_unlock(&st.m);
	pthread_mutex_destroy(&st.m);
	pthread_cond_destroy(&st.c);
	return st.tid;		/* (t may have ended, and gone) */
}
