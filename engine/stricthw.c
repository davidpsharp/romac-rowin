/*
 * stricthw.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* Strict hardware mode (Settings > Strict Hardware Mode, or
   RUNWAY_STRICT_HARDWARE=1): RoMac and RoWin catch some of what RISC OS 5
   on a real ARM board (a Raspberry Pi and others) catches and they
   otherwise let through, for testing programs meant for one (riscos-n64's
   request 4). Off by default: forgiving, RoMac runs old programs a Pi
   can't; read once, at the start (a change takes a restart).

   - Stale code: code a program changes runs as it was until it says so
     (thread.c: Tarmac's code_writes_said).
   - Execute-never: RISC OS on Linux maps every dynamic area read, write and
     execute, so Linux's mapping calls don't say which a Pi would refuse to
     run code from. The StrictHW module (apps/romac/stricthw) tells us,
     through a private call, which areas RISC OS's own access privileges
     make not executable in User mode. A range is forgotten when it's
     unmapped (the area removed). Tarmac enforces them
     (tarmac_set_no_execute_regions): running code there is a prefetch
     abort, SIGSEGV, as on a Pi.
   - Alignment faults for programs' code, while the control register's A
     bit is set, as RISC OS 5 on a Pi starts. RISC OS on Linux's kernel
     has no OS_MMUControl (its SWI &6B is "not known", never reaching
     UKSWIV), so Runway answers reason 0 itself, at the SWI instruction
     (stricthw_swi), from the register kept here: a program that turns
     alignment checking off (Mupen64Plus does) gets what it would on a Pi. */
#include "runway.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static uint32_t ctrl;

bool stricthw_on(void)
{
	static int on = -1;
	if (on < 0) {
		const char *p = rw_getenv("RUNWAY_STRICT_HARDWARE");
		on = p && *p && strcmp(p, "0") != 0;
		const char *pa = rw_getenv("RUNWAY_STRICT_ALIGN");
		ctrl = 0x00C53A3Fu & ~((pa && !strcmp(pa, "0")) ? 2u : 0u);
	}
	return on;
}

/* the not-executable ranges, [base, end) */
#define PS_MAX 256
static struct { uint32_t base, end; } nx[PS_MAX];
static int nnx;
static pthread_mutex_t nx_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned nx_gen = 1;		/* changed with the list or the A bit */
/* the control register as OS_MMUControl gives it: a Pi 4's under RISC OS
   5.30 (riscos-n64, 28 Nov 2026), A (bit 1) set unless
   RUNWAY_STRICT_ALIGN=0; set in stricthw_on) */
static __thread unsigned nx_seen;	/* the list this thread's processor has */

/* the list changed: every thread's processor takes it before its next run
   (stricthw_apply); the others are stopped so they do so soon */
static void changed(void)
{
	__atomic_add_fetch(&nx_gen, 1, __ATOMIC_RELEASE);
	threads_lock_list();
	for (struct gthread *t = threads_first(); t; t = t->next)
		tarmac_stop(t->cpu);
	threads_unlock_list();
}

/* before each run (thread.c), on the thread that owns cpu */
void stricthw_apply(tarmac *cpu)
{
	if (!stricthw_on())
		return;
	unsigned g = __atomic_load_n(&nx_gen, __ATOMIC_ACQUIRE);
	if (g == nx_seen)
		return;
	uint32_t r[PS_MAX][2];
	pthread_mutex_lock(&nx_lock);
	int n = nnx;
	for (int i = 0; i < n; i++) {
		r[i][0] = nx[i].base;
		r[i][1] = nx[i].end;
	}
	bool a = ctrl & 2;
	pthread_mutex_unlock(&nx_lock);
	if (!tarmac_set_no_execute_regions(cpu, (const uint32_t (*)[2])r, (unsigned)n))
		rw_log("Strict hardware: Tarmac refused the not-executable ranges");
	/* Only programs' code: RISC OS on Linux's own (its ROM, workspace and
	   modules, &20000000-&2FFFFFFF here) was written for Linux, where
	   SCTLR.A is clear, and a Pi never runs it (NativeSupport makes an
	   unaligned LDR at boot). Tarmac translates checked code as any other,
	   so programs keep their speed and their stale code. */
	static const uint32_t checked[2][2] = { { 0, 0x20000000u }, { 0x30000000u, 0 } };
	if (a ? !tarmac_set_alignment_check_regions(cpu, checked, 2) : !tarmac_set_alignment_check(cpu, false))
		rw_log("Strict hardware: Tarmac refused alignment checking %s", a ? "on" : "off");
	nx_seen = g;
}

bool stricthw_exec_ok(uint32_t addr)
{
	bool ok = true;
	pthread_mutex_lock(&nx_lock);
	for (int i = 0; i < nnx; i++)
		if (addr >= nx[i].base && (nx[i].end == 0 || addr < nx[i].end)) {
			ok = false;
			break;
		}
	pthread_mutex_unlock(&nx_lock);
	return ok;
}

/* [base, base + len) unmapped: no longer not executable */
void stricthw_unmapped(uint32_t base, uint32_t len)
{
	if (!nnx || !len)
		return;
	uint64_t end = (uint64_t)base + len;
	bool gone = false;
	pthread_mutex_lock(&nx_lock);
	for (int i = 0; i < nnx; i++) {
		if ((nx[i].end && nx[i].end <= base) || nx[i].base >= end)
			continue;
		rw_log("Strict hardware: %08x-%08x executable again (unmapped)", nx[i].base, nx[i].end);
		nx[i--] = nx[--nnx];
		gone = true;
	}
	pthread_mutex_unlock(&nx_lock);
	if (gone)
		changed();
}

/* the StrictHW module's call (RW_STRICTHW, r0 what): 0 asks whether the
   mode is on ("SPWR" if so), 1 says [r1, r1 + r2) is not executable, 2 is
   OS_MMUControl 0 (r1 EOR, r2 AND: returns the old value). With the mode
   off, ENOSYS, as from Linux. */
int32_t stricthw_call(uint32_t what, uint32_t a, uint32_t b)
{
	if (!stricthw_on())
		return -38;
	switch (what) {
	case 0:
		return 0x52575053;
	case 1:
		if (!b || (uint64_t)a + b > 0x100000000ull)
			return -22;
		/* whole 4 KB pages, as Tarmac takes them; an end at the top of
		   memory is 0 */
		uint32_t s = a & ~0xFFFu, e = (uint32_t)(((uint64_t)a + b + 0xFFF) & ~0xFFFull);
		pthread_mutex_lock(&nx_lock);
		if (nnx < PS_MAX) {
			nx[nnx].base = s;
			nx[nnx].end = e;
			nnx++;
		}
		pthread_mutex_unlock(&nx_lock);
		rw_log("Strict hardware: %08x-%08x not executable (RISC OS's access privileges)", s, e);
		changed();
		return 0;
	case 2: {
		pthread_mutex_lock(&nx_lock);
		uint32_t old = ctrl;
		ctrl = (ctrl & b) ^ a;
		uint32_t now = ctrl;
		pthread_mutex_unlock(&nx_lock);
		if ((old ^ now) & 2) {
			rw_log("Strict hardware: alignment checking %s (OS_MMUControl, control %08x)", (now & 2) ? "on" : "off", now);
			changed();
		}
		return (int32_t)old;
	}
	}
	return -22;
}

/* An ARM SWI about to go to RISC OS (thread.c, both paths): OS_MMUControl 0,
   directly or through OS_CallASWI (R10) or OS_CallASWIR12 (R12), answered
   here: R1 old value, R2 new, V clear, on after the SWI. Anything else goes
   on to RISC OS as before. */
bool stricthw_swi(tarmac_user_state *s, uint32_t insn, uint32_t pc_after)
{
	if (!stricthw_on() || (s->cpsr & (1u << 5)) || (insn & 0x0F000000u) != 0x0F000000u)
		return false;
	uint32_t n = insn & 0xFDFFFFu;	/* without the X bit */
	if (n == 0x6F)
		n = s->r[10] & 0xFDFFFFu;
	else if (n == 0x71)
		n = s->r[12] & 0xFDFFFFu;
	if (n != 0x6B || (s->r[0] & 0xFF) != 0)
		return false;
	uint32_t old = (uint32_t)stricthw_call(2, s->r[1], s->r[2]);
	s->r[2] = (old & s->r[2]) ^ s->r[1];
	s->r[1] = old;
	s->cpsr &= ~(1u << 28);
	s->r[15] = pc_after;
	return true;
}
