/*
 * hello.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* A freestanding 32-bit ARM program (ARM state, no libc) for Runway's tests:
   output, files, memory, the clock, TLS, the kuser helpers and a thread. */
typedef unsigned int u32;
typedef int s32;

/* Every system call goes through the one SVC at sys_svc, so a seccomp
   filter can tell them from other SVCs by address, as RISCOS.IMG's does. */
__attribute__((noinline)) static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
	register long r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
	register long r3 __asm__("r3") = d, r4 __asm__("r4") = e, r5 __asm__("r5") = f;
	register long r7 __asm__("r7") = nr;
	__asm__ volatile(".globl sys_svc\nsys_svc: svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
	return r0;
}
extern char sys_svc[];
#define S(nr, ...) S_(nr, __VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define S_(nr, a, b, c, d, e, f, ...) sys(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

void *memset(void *p, int c, unsigned n) { char *q = p; while (n--) *q++ = (char)c; return p; }
void *memcpy(void *d, const void *s, unsigned n) { char *q = d; const char *r = s; while (n--) *q++ = *r++; return d; }
static unsigned len(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { S(4, 1, s, len(s)); }
static void putn(long v)
{
	char b[16], *p = b + 15;
	int neg = v < 0;
	unsigned long u = neg ? -v : v;
	*p = 0;
	do *--p = (char)('0' + u % 10); while (u /= 10);
	if (neg) *--p = '-';
	put(p);
}

typedef int (*cmpxchg_t)(int oldv, int newv, volatile int *ptr);
#define kuser_cmpxchg ((cmpxchg_t)0xffff0fc0)
#define kuser_get_tls ((void *(*)(void))0xffff0fe0)
#define kuser_version (*(volatile int *)0xffff0ffc)

static volatile int counter;
static volatile int child_tid = 1;

static void add(int n)
{
	for (int i = 0; i < n; i++) {
		int old;
		do old = counter; while (kuser_cmpxchg(old, old + 1, &counter));
	}
}

static int thread_main(void)
{
	add(50000);
	S(1, 0);	/* exit this thread */
	return 0;
}

static char stack[16384] __attribute__((aligned(16)));

/* ---- signals ---- */

/* the restorer: rt_sigreturn through the allowed SVC */
__attribute__((naked)) static void restorer(void)
{
	__asm__ volatile("mov r7, #173\n b sys_svc\n");
}

struct ksigaction { void *handler; u32 flags; void *restorer; u32 mask[2]; };
#define SA_SIGINFO 4
#define SA_RESTORER 0x04000000
#define SA_ONSTACK 0x08000000
#define SA_NODEFER 0x40000000

static void on(int sig, void *handler, u32 flags)
{
	struct ksigaction a = { handler, SA_SIGINFO | SA_RESTORER | flags, (void *)restorer, { 0, 0 } };
	S(174, sig, &a, 0, 8);	/* rt_sigaction */
}

#define UC_REG(uc, n) (((u32 *)(uc))[5 + 3 + (n)])	/* uc_mcontext.arm_r0 + n */
#define UC_ERROR_CODE(uc) (((u32 *)(uc))[5 + 1])

static volatile int got_usr1, usr1_code;
static void h_usr1(int sig, u32 *info, void *uc) { got_usr1 = sig; usr1_code = (int)info[2]; }

static volatile u32 segv_addr, segv_wnr;
static void h_segv(int sig, u32 *info, void *uc)
{
	segv_addr = info[3];
	segv_wnr = (UC_ERROR_CODE(uc) >> 6) & 1;
	UC_REG(uc, 15) += 4;	/* skip the store */
}

static volatile int timer_value, timer_sig;
static void h_timer(int sig, u32 *info, void *uc) { timer_sig = sig; timer_value = (int)info[5]; }

static volatile u32 sys_call_addr, sys_nr;
static void h_sys(int sig, u32 *info, void *uc)
{
	sys_call_addr = info[3];
	sys_nr = info[4];
	UC_REG(uc, 0) = 0x42 + UC_REG(uc, 0);	/* the "SWI"'s result */
}

static char altstack[8192] __attribute__((aligned(16)));

static void signal_tests(void)
{
	struct { void *sp; int flags; unsigned size; } ss = { altstack, 0, sizeof altstack };
	S(186, &ss, 0);	/* sigaltstack */

	on(10, h_usr1, SA_ONSTACK);
	S(268, S(20, 0), S(224, 0), 10);	/* tgkill(getpid, gettid, SIGUSR1) */
	put("sigusr1 ");
	putn(got_usr1);
	put(" code ");
	putn(usr1_code);
	put("\n");

	on(11, h_segv, 0);
	*(volatile int *)0x10 = 1;	/* page 0 is never mapped */
	put("sigsegv addr ");
	putn(segv_addr);
	put(" write ");
	putn(segv_wnr);
	put("\n");

	on(40, h_timer, 0);
	u32 sev[16] = { 7, 40, 0 };	/* sigev_value 7, signal 40, SIGEV_SIGNAL */
	int id = -1;
	S(257, 1, sev, &id);	/* timer_create(CLOCK_MONOTONIC) */
	int its[4] = { 0, 0, 0, 10000000 };	/* once, in 10 ms */
	S(258, id, 0, its, 0);
	u32 none[2] = { 0, 0 };
	long r = S(179, none, 8);	/* rt_sigsuspend: ends when the handler has run */
	put("timer signal ");
	putn(timer_sig);
	put(" value ");
	putn(timer_value);
	put(" sigsuspend ");
	putn(r);
	put("\n");

	/* seccomp: SVCs other than sys_svc's become SIGSYS */
	struct { unsigned short code; unsigned char jt, jf; u32 k; } filter[] = {
		{ 0x20, 0, 0, 8 },				/* ld [8]: the address after the SVC */
		{ 0x15, 1, 0, (u32)sys_svc + 4 },		/* jeq: allow */
		{ 0x06, 0, 0, 0x00030000 },			/* ret TRAP */
		{ 0x06, 0, 0, 0x7fff0000 },			/* ret ALLOW */
	};
	struct { unsigned short len; void *filter; } prog = { 4, filter };
	S(172, 38, 1, 0, 0, 0);		/* prctl(PR_SET_NO_NEW_PRIVS) */
	on(31, h_sys, SA_ONSTACK | SA_NODEFER);
	r = S(172, 22, 2, &prog);	/* prctl(PR_SET_SECCOMP, FILTER) */
	register long r0 __asm__("r0") = 1;
	register long r7 __asm__("r7") = 0x123;
	__asm__ volatile(".globl swi_svc\nswi_svc: svc #0x123456" : "+r"(r0) : "r"(r7) : "memory", "lr");
	long result = r0;
	extern char swi_svc[];
	put("seccomp ");
	putn(r);
	put(" sigsys result ");
	putn(result);
	put(" call_addr ok ");
	putn(sys_call_addr == (u32)swi_svc + 4);
	put(" syscall ");
	putn(sys_nr);
	put("\n");
}

int main(int argc, char **argv)
{
	put("hello from ARM, argc ");
	putn(argc);
	put(", argv[1] ");
	put(argc > 1 ? argv[1] : "-");
	put("\n");

	char u[6 * 65];
	S(122, u);	/* uname */
	put("machine ");
	put(u + 4 * 65);
	put("\n");

	const char *path = "/tmp/runway-test-file";
	int fd = S(5, path, 0101 | 01000, 0600);	/* open O_WRONLY|O_CREAT|O_TRUNC */
	S(4, fd, "abc", 3);
	unsigned long long st[13];
	S(197, fd, st);		/* fstat64 */
	put("file size ");
	putn((long)st[6]);	/* st_size at 48 */
	put("\n");
	S(6, fd);
	S(10, path);		/* unlink */

	char *m = (char *)S(192, 0, 65536, 3, 0x22, -1, 0);	/* mmap2 anonymous */
	m[0] = 1; m[65535] = 2;
	put("mmap ");
	putn(m[0] + m[65535]);
	put(" munmap ");
	putn(S(91, m, 65536));
	put("\n");

	s32 ts[2] = { 0, 0 };
	S(263, 1, ts);		/* clock_gettime(CLOCK_MONOTONIC) */
	put("clock ");
	putn(ts[0] > 0 || ts[1] > 0);
	put("\n");

	S(0xf0005, 0x12345678);	/* set_tls */
	put("tls ");
	putn(kuser_get_tls() == (void *)0x12345678);
	put(" kuser version ");
	putn(kuser_version);
	put("\n");

	/* a thread: CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_CLEARTID */
	long r = S(120, 0x00250f00, stack + sizeof stack, 0, 0, &child_tid);
	if (r == 0)
		return thread_main();
	add(50000);
	while (child_tid)
		S(240, &child_tid, 0, child_tid, 0);	/* futex wait */
	put("counter ");
	putn(counter);
	put("\n");
	signal_tests();
	return 3;
}

__attribute__((noreturn)) void start_c(int argc, char **argv)
{
	S(248, main(argc, argv));	/* exit_group, through sys_svc */
	__builtin_unreachable();
}

__attribute__((naked, noreturn)) void _start(void)
{
	__asm__ volatile(
		"ldr r0, [sp]\n"
		"add r1, sp, #4\n"
		"bl start_c\n");
}
