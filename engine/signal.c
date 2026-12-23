/*
 * signal.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Guest signals: actions, masks, alternate stacks, pending queues, delivery
 * and rt_sigreturn, kept by Runway (guest signals are never host signals).
 * From signal(7), sigaction(2), sigprocmask(2), sigaltstack(2), the 32-bit
 * ARM layouts in the UAPI headers (asm/signal.h, asm/sigcontext.h,
 * asm-generic/siginfo.h) and libc's description of the ARM ucontext.
 *
 * The frame (the ARM rt_sigframe): siginfo (128 bytes), then the ucontext
 * (uc_flags, uc_link, uc_stack, uc_mcontext at +20, uc_sigmask at +104,
 * uc_regspace at +232 with the VFP record), then 4 words of return code.
 */
#include "host.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct gsigaction sigactions[GSIG_MAX + 1];
pthread_mutex_t sigaction_lock = PTHREAD_MUTEX_INITIALIZER;

/* One lock for every pending queue: signals are rare next to instructions. */
static pthread_mutex_t sig_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sigpend proc_pending;	/* process-directed signals */

#define A_SIGKILL 9
#define A_SIGSTOP 19
#define A_SA_NOCLDSTOP 0x00000001u
#define A_SA_SIGINFO 0x00000004u
#define A_SA_RESTORER 0x04000000u
#define A_SA_ONSTACK 0x08000000u
#define A_SA_RESTART 0x10000000u
#define A_SA_NODEFER 0x40000000u
#define A_SA_RESETHAND 0x80000000u
#define A_SS_ONSTACK 1
#define A_SS_DISABLE 2
#define A_MINSIGSTKSZ 2048
#define SIG_BIT(s) (1ull << ((s) - 1))
#define UNBLOCKABLE (SIG_BIT(A_SIGKILL) | SIG_BIT(A_SIGSTOP))
#define SYNC_SIGNALS (SIG_BIT(4) | SIG_BIT(5) | SIG_BIT(7) | SIG_BIT(8) | SIG_BIT(11) | SIG_BIT(31))

#define FRAME_INFO 0
#define FRAME_UC 128
#define UC_STACK 8
#define UC_MCONTEXT 20
#define UC_SIGMASK 104
#define UC_REGSPACE 232
#define UC_SIZE 744
#define FRAME_RETCODE (FRAME_UC + UC_SIZE)
#define FRAME_SIZE (FRAME_RETCODE + 16)
#define VFP_MAGIC 0x56465001u
#define VFP_SIZE 0x120u

/* where in the kuser page the rt_sigreturn trampoline is, for handlers
   without SA_RESTORER (mem.c writes it) */
#define SIGRETURN_TRAMPOLINE 0xFFFF0D00u

/* ---- pending signals ---- */

static void pend_add(struct sigpend *p, int sig, const struct siginfo32 *info, struct gtimer *timer)
{
	if (sig < 32 && (p->set & SIG_BIT(sig)))
		return;	/* standard signals don't queue */
	struct sigq *q = malloc(sizeof *q);
	q->next = NULL;
	q->info = *info;
	q->timer = timer;
	struct sigq **e = &p->q[sig];
	while (*e)
		e = &(*e)->next;
	*e = q;
	p->set |= SIG_BIT(sig);
}

/* Take the first queued instance of `sig`. Called with sig_lock held. */
static bool pend_take(struct sigpend *p, int sig, struct siginfo32 *info)
{
	struct sigq *q = p->q[sig];
	if (!q)
		return false;
	p->q[sig] = q->next;
	if (!q->next)
		p->set &= ~SIG_BIT(sig);
	*info = q->info;
	if (q->timer)
		timer_dequeued(q->timer, info);
	free(q);
	return true;
}

static void pend_clear(struct sigpend *p, int sig)
{
	struct siginfo32 dummy;
	while (pend_take(p, sig, &dummy))
		;
}

void sig_init_info(struct siginfo32 *i, int sig, int code)
{
	memset(i, 0, sizeof *i);
	i->signo = sig;
	i->code = code;
}

/* An ignored signal is thrown away when it is sent (signal(7)), unless it is
   blocked. */
static bool ignored(int sig)
{
	gaddr h = sigactions[sig].handler;
	if (h == 1)	/* SIG_IGN */
		return true;
	if (h == 0)	/* SIG_DFL: these are ignored by default */
		return sig == 17 || sig == 18 || sig == 23 || sig == 28;
	return false;
}

/* Make a thread look at its signals: stop its run, and wake it from a host
   call it is blocked in. Called with sig_lock held. */
static void kick(struct gthread *t)
{
	__atomic_store_n(&t->sig_check, 1, __ATOMIC_RELEASE);
	tarmac_stop(t->cpu);
	if (__atomic_load_n(&t->in_block, __ATOMIC_ACQUIRE))
		host_wake_thread(t);
}

/* Called with the thread list locked (threads_lock_list), so t stays. Lock
   order everywhere: the thread list, then sig_lock. */
/* (RUNWAY_SVC_COUNTS: signals sent and handled, by number, thread.c) */
uint64_t sig_sent_n[65], sig_handled_n[65];
/* (RUNWAY_SVC_COUNTS) the timer signal's spacing: intervals between sends
   and between handlings of signal 40, in buckets <2, <8, <12, <20, <50, more ms */
uint64_t sig40_gap[2][6];
static uint64_t sig40_last[2];
bool runway_counting(void);
static void sig40_note(int which)
{
	if (!runway_counting())
		return;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	uint64_t now = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
	uint64_t prev = __atomic_exchange_n(&sig40_last[which], now, __ATOMIC_RELAXED);
	if (!prev)
		return;
	double ms = (now - prev) / 1e6;
	int b = ms < 2 ? 0 : ms < 8 ? 1 : ms < 12 ? 2 : ms < 20 ? 3 : ms < 50 ? 4 : 5;
	__atomic_add_fetch(&sig40_gap[which][b], 1, __ATOMIC_RELAXED);
}

void sig_send_thread(struct gthread *t, const struct siginfo32 *info, struct gtimer *timer)
{
	int sig = info->signo;
	__atomic_add_fetch(&sig_sent_n[sig & 63], 1, __ATOMIC_RELAXED);
	if (sig == 40)
		sig40_note(0);
	pthread_mutex_lock(&sig_lock);
	if (!(ignored(sig) && !(t->sigmask & SIG_BIT(sig)))) {
		pend_add(&t->pending, sig, info, timer);
		if (!(t->sigmask & SIG_BIT(sig)))
			kick(t);
	} else if (timer)
		timer_dequeued(timer, NULL);
	pthread_mutex_unlock(&sig_lock);
}

void sig_send_process(const struct siginfo32 *info, struct gtimer *timer)
{
	int sig = info->signo;
	__atomic_add_fetch(&sig_sent_n[sig & 63], 1, __ATOMIC_RELAXED);
	if (sig == 40)
		sig40_note(0);
	threads_lock_list();
	pthread_mutex_lock(&sig_lock);
	if (ignored(sig)) {
		if (timer)
			timer_dequeued(timer, NULL);
	} else {
		pend_add(&proc_pending, sig, info, timer);
		/* wake one thread that doesn't block it, as Linux picks one */
		for (struct gthread *t = threads_first(); t; t = t->next)
			if (!(t->sigmask & SIG_BIT(sig))) {
				kick(t);
				break;
			}
	}
	pthread_mutex_unlock(&sig_lock);
	threads_unlock_list();
}

/* The lowest deliverable signal, synchronous ones first; 0 if none. Called
   with sig_lock held. */
static int next_signal(struct gthread *t, struct sigpend **from)
{
	uint64_t own = t->pending.set & ~t->sigmask, proc = proc_pending.set & ~t->sigmask;
	uint64_t all = own | proc;
	if (!all)
		return 0;
	uint64_t pick = (all & SYNC_SIGNALS) ? (all & SYNC_SIGNALS) : all;
	int sig = __builtin_ctzll(pick) + 1;
	*from = (own & SIG_BIT(sig)) ? &t->pending : &proc_pending;
	return sig;
}

bool sig_deliverable(struct gthread *t)
{
	pthread_mutex_lock(&sig_lock);
	struct sigpend *from;
	bool r = next_signal(t, &from) != 0;
	pthread_mutex_unlock(&sig_lock);
	return r;
}

/* ---- default actions ---- */

static void __attribute__((noreturn)) die_by_signal(int sig)
{
	rw_log("the guest is killed by signal %d", sig);
	host_die_by_signal(sig);
}

static bool default_ignores(int sig)
{
	/* SIGCHLD, SIGCONT, SIGURG, SIGWINCH; and the stop signals, as there is
	   nothing to stop us for */
	return sig == 17 || sig == 18 || sig == 23 || sig == 28 || sig == 19 || sig == 20 || sig == 21 || sig == 22;
}

/* ---- frames ---- */

static void put32(gaddr a, uint32_t v) { memcpy(G(a), &v, 4); }
static uint32_t get32(gaddr a) { uint32_t v; memcpy(&v, G(a), 4); return v; }

static bool on_altstack(const struct gthread *t, uint32_t sp)
{
	return t->altstack.size && sp - t->altstack.sp < t->altstack.size;
}

/* Build the frame for `sig` and enter its handler. `full` false writes
   only what a handler that never returns needs (§5.3 of the native
   contract) plus everything rt_sigreturn reads but the VFP record, whose
   magic is left 0 so rt_sigreturn leaves VFP alone. Returns false if the
   frame can't be written. */
bool sig_setup_frame(struct gthread *t, tarmac_user_state *s, int sig, const struct siginfo32 *info,
		     const struct sigframe_extra *x, bool full)
{
	struct gsigaction act = sigactions[sig];
	uint32_t sp = s->r[13];
	if ((act.flags & A_SA_ONSTACK) && t->altstack.size && !on_altstack(t, sp))
		sp = t->altstack.sp + t->altstack.size;
	gaddr f = (sp - FRAME_SIZE) & ~7u;
	if (!mem_ok(f, FRAME_SIZE, true))
		return false;

	if (full) {
		memcpy(G(f + FRAME_INFO), info, sizeof *info);
	} else {
		/* the words a SIGSYS handler reads: signo, errno, code, call_addr,
		   syscall, arch */
		memcpy(G(f + FRAME_INFO), info, 24);
	}
	gaddr uc = f + FRAME_UC;
	put32(uc + 0, 0);		/* uc_flags */
	put32(uc + 4, 0);		/* uc_link */
	put32(uc + UC_STACK, t->altstack.sp);
	put32(uc + UC_STACK + 4, t->altstack.size ? (on_altstack(t, s->r[13]) ? A_SS_ONSTACK : 0) : A_SS_DISABLE);
	put32(uc + UC_STACK + 8, t->altstack.size);
	gaddr mc = uc + UC_MCONTEXT;
	uint64_t oldmask = t->has_saved_mask ? t->saved_mask : t->sigmask;
	put32(mc + 0, x ? x->trap_no : 0);
	put32(mc + 4, x ? x->error_code : 0);
	put32(mc + 8, (uint32_t)oldmask);
	memcpy(G(mc + 12), s->r, 64);	/* arm_r0 .. arm_pc */
	put32(mc + 76, s->cpsr);
	put32(mc + 80, x ? x->fault_address : 0);
	put32(uc + UC_SIGMASK, (uint32_t)oldmask);
	put32(uc + UC_SIGMASK + 4, (uint32_t)(oldmask >> 32));
	gaddr vfp = uc + UC_REGSPACE;
	if (full) {
		memset(G(uc + UC_SIGMASK + 8), 0, UC_REGSPACE - UC_SIGMASK - 8);
		tarmac_vfp_state v;
		tarmac_get_vfp_state(t->cpu, &v);
		put32(vfp, VFP_MAGIC);
		put32(vfp + 4, VFP_SIZE);
		memcpy(G(vfp + 8), v.d, 256);
		put32(vfp + 264, v.fpscr);
		put32(vfp + 268, v.fpexc);
		put32(vfp + 272, 0);
		put32(vfp + 276, 0);
		put32(vfp + VFP_SIZE, 0);	/* the end of the records */
		put32(vfp + VFP_SIZE + 4, 0);
	} else {
		put32(vfp, 0);
		put32(vfp + 4, 0);
	}

	s->r[0] = (uint32_t)sig;
	s->r[1] = f + FRAME_INFO;
	s->r[2] = uc;
	s->r[13] = f;
	s->r[14] = (act.flags & A_SA_RESTORER) ? act.restorer : SIGRETURN_TRAMPOLINE;
	s->r[15] = act.handler & ~1u;
	s->cpsr &= ~(0x0600FC00u | (1u << 9) | (1u << 5));	/* IT, E and T */
	if (act.handler & 1)	/* a Thumb handler, as Linux enters it (bit 0 of its address) */
		s->cpsr |= 1u << 5;

	pthread_mutex_lock(&sig_lock);
	if (t->has_saved_mask) {
		t->has_saved_mask = false;
		t->sigmask = t->saved_mask;
	}
	t->sigmask |= act.mask | ((act.flags & A_SA_NODEFER) ? 0 : SIG_BIT(sig));
	t->sigmask &= ~UNBLOCKABLE;
	pthread_mutex_unlock(&sig_lock);
	if (act.flags & A_SA_RESETHAND) {
		pthread_mutex_lock(&sigaction_lock);
		sigactions[sig].handler = 0;
		sigactions[sig].flags &= ~A_SA_SIGINFO;
		pthread_mutex_unlock(&sigaction_lock);
	}
	return true;
}

/* Handle one signal for the thread: its handler, ignored, or the default.
   s is the thread's state, updated. */
static void handle_signal(struct gthread *t, tarmac_user_state *s, int sig, const struct siginfo32 *info,
			  const struct sigframe_extra *x)
{
	gaddr h = sigactions[sig].handler;
	__atomic_add_fetch(&sig_handled_n[sig & 63], 1, __ATOMIC_RELAXED);
	if (sig == 40)
		sig40_note(1);
	if (h == 1)
		return;
	if (h == 0) {
		if (default_ignores(sig))
			return;
		die_by_signal(sig);
	}
	if (!sig_setup_frame(t, s, sig, info, x, true)) {
		rw_log("signal %d: can't write its frame below %08x", sig, s->r[13]);
		die_by_signal(11);
	}
}

/* Deliver every deliverable signal (a frame each, the last on top, as
   Linux does on its way back to user mode). Between runs. */
void sig_deliver_pending(struct gthread *t)
{
	if (!__atomic_exchange_n(&t->sig_check, 0, __ATOMIC_ACQ_REL))
		return;
	tarmac_user_state s;
	bool got = false;
	for (;;) {
		pthread_mutex_lock(&sig_lock);
		struct sigpend *from;
		int sig = next_signal(t, &from);
		struct siginfo32 info;
		if (sig)
			pend_take(from, sig, &info);
		pthread_mutex_unlock(&sig_lock);
		if (!sig)
			break;
		if (!got) {
			tarmac_get_user_state(t->cpu, &s);
			got = true;
		}
		if (opt.strace)
			rw_log("[%d] signal %d delivered (code %d, fd %d)", t->tid, sig, info.code, (int)info.f[1]);
		handle_signal(t, &s, sig, &info, NULL);
	}
	if (got)
		tarmac_set_user_state(t->cpu, &s);
	if (t->has_saved_mask) {	/* a temporary mask with nothing delivered */
		pthread_mutex_lock(&sig_lock);
		t->sigmask = t->saved_mask;
		t->has_saved_mask = false;
		pthread_mutex_unlock(&sig_lock);
	}
}

/* A synchronous signal from the thread's own instruction (a fault, SIGSYS
   from the filter): blocked or ignored, the default applies (signal(7)). */
void sig_force(struct gthread *t, tarmac_user_state *s, const struct siginfo32 *info,
	       const struct sigframe_extra *x)
{
	int sig = info->signo;
	pthread_mutex_lock(&sigaction_lock);
	bool blocked = (t->sigmask & SIG_BIT(sig)) != 0;
	if (blocked || sigactions[sig].handler == 1) {
		rw_log("signal %d at pc %08x is %s: the default action applies", sig, s->r[15],
		       blocked ? "blocked" : "ignored");
		sigactions[sig].handler = 0;
	}
	pthread_mutex_unlock(&sigaction_lock);
	if (blocked) {
		pthread_mutex_lock(&sig_lock);
		t->sigmask &= ~SIG_BIT(sig);
		pthread_mutex_unlock(&sig_lock);
	}
	handle_signal(t, s, sig, info, x);
	/* deliver anything else pending too, on top */
	__atomic_store_n(&t->sig_check, 1, __ATOMIC_RELEASE);
}

/* rt_sigreturn: everything back from the frame at SP. */
void sys_rt_sigreturn(struct gthread *t, tarmac_user_state *s)
{
	gaddr f = s->r[13];
	gaddr uc = f + FRAME_UC, mc = uc + UC_MCONTEXT;
	if ((f & 7) || !mem_ok(f, FRAME_SIZE, false)) {
		rw_log("rt_sigreturn: no frame at %08x", f);
		die_by_signal(11);
	}
	uint32_t cpsr = get32(mc + 76);
	if ((cpsr & 0x1F) != 0x10 || (cpsr & 0x1C0)) {
		rw_log("rt_sigreturn: the frame at %08x has CPSR %08x", f, cpsr);
		die_by_signal(11);
	}
	memcpy(s->r, G(mc + 12), 64);
	s->cpsr = cpsr & ~(1u << 9);	/* E: not built; T and IT (a return into a Thumb IT block) kept */
	uint64_t mask = (uint64_t)get32(uc + UC_SIGMASK + 4) << 32 | get32(uc + UC_SIGMASK);
	pthread_mutex_lock(&sig_lock);
	t->sigmask = mask & ~UNBLOCKABLE;
	t->has_saved_mask = false;
	pthread_mutex_unlock(&sig_lock);
	__atomic_store_n(&t->sig_check, 1, __ATOMIC_RELEASE);
	gaddr vfp = uc + UC_REGSPACE;
	if (get32(vfp) == VFP_MAGIC && get32(vfp + 4) == VFP_SIZE) {
		tarmac_vfp_state v;
		tarmac_get_vfp_state(t->cpu, &v);
		memcpy(v.d, G(vfp + 8), 256);
		v.fpscr = get32(vfp + 264);
		tarmac_set_vfp_state(t->cpu, &v);
	}
	/* the alternate stack, as the frame says (restore_altstack) */
	gaddr ss = uc + UC_STACK;
	uint32_t ss_sp = get32(ss), ss_flags = get32(ss + 4), ss_size = get32(ss + 8);
	if (!on_altstack(t, s->r[13])) {
		if (ss_flags & A_SS_DISABLE)
			t->altstack.sp = t->altstack.size = 0;
		else if (ss_size >= A_MINSIGSTKSZ) {
			t->altstack.sp = ss_sp;
			t->altstack.size = ss_size;
		}
	}
}

/* ---- the system calls ---- */

/* The ARM struct sigaction for rt_sigaction: handler, flags, restorer, then
   the 64-bit mask as two words (4-byte aligned): 20 bytes. */
struct arm_sigaction {
	uint32_t handler, flags, restorer, mask[2];
};

int64_t sys_rt_sigaction(int sig, gaddr act, gaddr oact, uint32_t size)
{
	if (size != 8)
		return -EINVAL;
	if (sig < 1 || sig > GSIG_MAX)
		return -EINVAL;
	if (act && !mem_ok(act, sizeof(struct arm_sigaction), false))
		return -EFAULT;
	if (oact && !mem_ok(oact, sizeof(struct arm_sigaction), true))
		return -EFAULT;
	if (act && (sig == A_SIGKILL || sig == A_SIGSTOP))
		return -EINVAL;
	pthread_mutex_lock(&sigaction_lock);
	struct gsigaction old = sigactions[sig];
	if (act) {
		struct arm_sigaction a;
		memcpy(&a, G(act), sizeof a);
		sigactions[sig].handler = a.handler;
		sigactions[sig].flags = a.flags;
		sigactions[sig].restorer = a.restorer;
		sigactions[sig].mask = ((uint64_t)a.mask[1] << 32 | a.mask[0]) & ~UNBLOCKABLE;
	}
	pthread_mutex_unlock(&sigaction_lock);
	if (act && ignored(sig)) {
		/* setting a signal to be ignored discards it pending (signal(7)) */
		threads_lock_list();
		pthread_mutex_lock(&sig_lock);
		pend_clear(&proc_pending, sig);
		for (struct gthread *t = threads_first(); t; t = t->next)
			pend_clear(&t->pending, sig);
		pthread_mutex_unlock(&sig_lock);
		threads_unlock_list();
	}
	if (oact) {
		struct arm_sigaction o = { old.handler, old.flags, old.restorer,
					   { (uint32_t)old.mask, (uint32_t)(old.mask >> 32) } };
		memcpy(G(oact), &o, sizeof o);
	}
	return 0;
}

int64_t sys_rt_sigprocmask(struct gthread *t, int how, gaddr set, gaddr oset, uint32_t size)
{
	if (size != 8)
		return -EINVAL;
	if (set && !mem_ok(set, 8, false))
		return -EFAULT;
	if (oset && !mem_ok(oset, 8, true))
		return -EFAULT;
	if (set && how > 2)
		return -EINVAL;
	pthread_mutex_lock(&sig_lock);
	uint64_t old = t->sigmask;
	if (set) {
		uint64_t m;
		memcpy(&m, G(set), 8);
		switch (how) {
		case 0: t->sigmask |= m; break;		/* SIG_BLOCK */
		case 1: t->sigmask &= ~m; break;	/* SIG_UNBLOCK */
		case 2: t->sigmask = m; break;		/* SIG_SETMASK */
		}
		t->sigmask &= ~UNBLOCKABLE;
		if (old & ~t->sigmask)
			__atomic_store_n(&t->sig_check, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&sig_lock);
	if (oset)
		memcpy(G(oset), &old, 8);
	return 0;
}

int64_t sys_rt_sigpending(struct gthread *t, gaddr set, uint32_t size)
{
	if (size != 8)
		return -EINVAL;
	if (!mem_ok(set, 8, true))
		return -EFAULT;
	pthread_mutex_lock(&sig_lock);
	uint64_t p = (t->pending.set | proc_pending.set) & t->sigmask;
	pthread_mutex_unlock(&sig_lock);
	memcpy(G(set), &p, 8);
	return 0;
}

/* Set a temporary mask (rt_sigsuspend, epoll_pwait, ppoll) until the next
   delivery, which puts the old one in its frame; returns false if the
   mask can't be read. */
bool sig_temp_mask(struct gthread *t, gaddr set)
{
	if (!mem_ok(set, 8, false))
		return false;
	uint64_t m;
	memcpy(&m, G(set), 8);
	pthread_mutex_lock(&sig_lock);
	t->saved_mask = t->sigmask;
	t->has_saved_mask = true;
	t->sigmask = m & ~UNBLOCKABLE;
	pthread_mutex_unlock(&sig_lock);
	__atomic_store_n(&t->sig_check, 1, __ATOMIC_RELEASE);
	return true;
}

void sig_restore_temp_mask(struct gthread *t)
{
	pthread_mutex_lock(&sig_lock);
	if (t->has_saved_mask) {
		t->sigmask = t->saved_mask;
		t->has_saved_mask = false;
	}
	pthread_mutex_unlock(&sig_lock);
}

/* The ARM stack_t: ss_sp, ss_flags, ss_size. */
struct arm_stack {
	uint32_t sp, flags, size;
};

int64_t sys_sigaltstack(struct gthread *t, gaddr ss, gaddr oss, uint32_t sp)
{
	bool on = on_altstack(t, sp);
	if (oss && !mem_ok(oss, sizeof(struct arm_stack), true))
		return -EFAULT;
	struct arm_stack old = { t->altstack.sp, t->altstack.size ? (on ? A_SS_ONSTACK : 0) : A_SS_DISABLE,
				 t->altstack.size };
	if (ss) {
		if (!mem_ok(ss, sizeof(struct arm_stack), false))
			return -EFAULT;
		if (on)
			return -EPERM;
		struct arm_stack n;
		memcpy(&n, G(ss), sizeof n);
		if (n.flags & A_SS_DISABLE) {
			t->altstack.sp = t->altstack.size = 0;
		} else if (n.flags & ~(uint32_t)(1u << 31)) {	/* only SS_AUTODISARM besides */
			return -EINVAL;
		} else {
			if (n.size < A_MINSIGSTKSZ)
				return -ENOMEM;
			t->altstack.sp = n.sp;
			t->altstack.size = n.size;
			t->altstack.flags = n.flags;
		}
	}
	if (oss)
		memcpy(G(oss), &old, sizeof old);
	return 0;
}

/* kill, tkill, tgkill: to ourselves they are guest signals; to another
   process, the host's. */
int64_t sys_kill(struct gthread *t, int32_t pid, int32_t tid, int sig, bool thread)
{
	pid_t me = getpid();
	if (sig < 0 || sig > GSIG_MAX)
		return -EINVAL;
	if (thread ? (pid != -1 && pid != me) : (pid != me && pid != 0))
		return thread ? -ESRCH : (kill(pid, sig) ? -errno : 0);
	if (sig == 0)
		return 0;
	struct siginfo32 info;
	sig_init_info(&info, sig, thread ? -6 /* SI_TKILL */ : 0 /* SI_USER */);
	info.f[0] = (uint32_t)me;	/* si_pid */
	info.f[1] = (uint32_t)getuid();	/* si_uid */
	if (!thread) {
		sig_send_process(&info, NULL);
		return 0;
	}
	struct gthread *target = thread_find(tid);
	if (!target)
		return -ESRCH;
	sig_send_thread(target, &info, NULL);
	threads_unlock_list();
	(void)t;
	return 0;
}
