/*
 * runway.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway: runs RISC OS on Linux's RISCOS.IMG, a 32-bit ARM Linux program, on
 * AArch64 hosts without AArch32. Tarmac is the processor; Runway is the kernel.
 */
#ifndef RUNWAY_H
#define RUNWAY_H

#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "tarmac.h"

typedef uint32_t gaddr;		/* a guest (32-bit) address */

/* ---- options and logging (main.c) ---- */

struct options {
	bool strace;		/* log every system call */
	int engine;		/* tarmac_engine */
	bool fast_swi;		/* SWIs inside the run (the swi hook) */
	bool stats;		/* counts on stderr at exit */
	bool inexact;
	bool flat_map;		/* macOS: native code uses the block directly */		/* native loops run without counting passes */
	bool log_faults;	/* each fault (SIGSEGV, SIGILL, ...) with its instruction */
};
extern struct options opt;

void rw_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The guest writes n bytes to its fd 1: true if Runway took them (only the text lines
   go on to the log); false to pass them through as written */
bool guest_stdout(const void *p, size_t n);
/* With a Tarmac built with TARMAC_EXIT_PROFILE and the variable naming a file: the
   exit profile of the thread ending the run, written before it ends (Runway never
   destroys its processors, where Tarmac would write it) */
void exit_profile_write(tarmac *cpu);
/* quitting with a profiling Tarmac: each guest thread destroys its processor (writing
   its profile); waits up to secs */
void threads_destroy_for_profile(double secs);
/* A Runway setting from the environment: RUNWAY_NAME, or else the app's own
   name for it, ROMAC_NAME (the Mac app's, from before the engine had its
   own name) */
const char *rw_getenv(const char *name);
void rw_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/* ---- guest memory (mem.c) ---- */

/* The guest's 4 GB live in one block of host memory: guest address a is at
   g_base + a. Pages are 4 KB, the guest's page size whatever the host's. */
extern uint8_t *g_base;
static inline void *G(gaddr a) { return g_base + a; }
static inline void *GP(gaddr a) { return a ? g_base + a : NULL; }

#define GPAGE 4096u
#define GPAGE_SHIFT 12

enum { GP_R = 1, GP_W = 2, GP_X = 4, GP_MAPPED = 8 };

void mem_init(void);
void mem_attach(tarmac *cpu);		/* give a processor the page tables */
/* The guest's mmap, munmap and mprotect: Linux's rules for addresses. prot and
   flags have the ARM (and generic) values. Returns the address or -errno. */
int64_t mem_mmap(gaddr addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, uint64_t offset);
int mem_munmap(gaddr addr, uint32_t len);
int64_t mem_mremap(gaddr old, uint32_t old_len, uint32_t new_len, uint32_t flags, gaddr new_addr);
int mem_mincore(gaddr addr, uint32_t len, uint8_t *out);
int mem_mprotect(gaddr addr, uint32_t len, uint32_t prot);
int64_t mem_brk(gaddr addr);
void mem_set_brk_start(gaddr addr);
/* True if every byte of [a, a + len) is mapped with the access asked for. */
bool mem_ok(gaddr a, uint32_t len, bool write);
void mem_map_kuser_page(void);
/* Where Tarmac sees guest address a (for invalidating translated code). */
void *mem_code_ptr(gaddr a);
/* Host copies for guest memory that may not be at G(a): with host pages
   bigger than 4 KB (macOS, Linux on 16 or 64 KB pages), a page of a shared
   file in a host page with other things is elsewhere ("indirect"). With
   4 KB host pages every page is at G(a). */
bool mem_direct(gaddr a, uint32_t len);
void mem_copy_in(void *dst, gaddr a, uint32_t len);
void mem_copy_out(gaddr a, const void *src, uint32_t len);
bool mem_copy_str(char *buf, gaddr a, uint32_t size);
void *mem_host_ptr(gaddr a);		/* where the host sees one byte */
/* a file's length may have changed; a data abort at a shared file's page
   past its end (true: it isn't now, so try again) */
void mem_file_resized(int fd);
/* a write not through a mapping (pwrite64): code translated from the file goes */
void mem_file_written(int fd, uint64_t off, uint64_t len);
/* a cache flush in strict hardware mode: code from indirect pages goes too */
void mem_invalidate_views(gaddr a, uint32_t len);
bool mem_abort_recheck(gaddr a, bool *past);
void mem_note_file(gaddr addr, uint32_t len, const char *path, uint64_t dev, uint64_t ino, uint32_t offset);
#include <stdio.h>
size_t mem_maps_text(uint32_t *cursor, char *buf, size_t size);
/* /proc/self/maps opened lazily (macOS): its fds' reads, dups and closes */
void procfs_maps_read(int fd);
void procfs_maps_dup(int from, int64_t to);
void procfs_maps_closed(int fd);

/* ---- files the kernel makes (procfs.c) ---- */

/* A host descriptor for a file whose contents are the guest kernel's (its
   /proc/self/maps, the CPU's ID registers), or -1 if the path isn't one. */
int procfs_open(const char *path, uint32_t flags);
#ifdef __APPLE__
int sound_open(const char *path, int host_flags);	/* mac/sound.c: -ENOSYS if not the sound FIFO */
bool sound_queued(int fd, int *bytes);		/* FIONREAD on the sound FIFO */
void media_init(void);				/* mac/media.c: the Mac's discs */
void media_show_network(bool on);		/* network shares on the icon bar too */
void net_init(const char *riscos_dir);		/* mac/net.m: /riscos/net for Configure */
void battery_init(const char *riscos_dir);	/* mac/battery.c: /riscos/battery for !Battery */
void cmd_init(const char *riscos_dir);		/* mac/cmd.c: /riscos/cmd for *Linux */
bool media_connect(const char *name, size_t len, int peer);	/* abstract socket services */
bool risc3d_connect(int fd, const char *name, size_t len, int64_t *r);	/* RISC3D's helper (mac/risc3d.c) */
void risc3d_stop(void);
/* game controllers as USB devices in usbfs (mac/hid.c, usbfs.c) */
void hid_start(void);
void rm_tree(const char *p);
size_t media_guest(const char *m, char *out, size_t n);	/* a Mac path in a volume or /riscos: its guest path */
/* mac/root.c: RISC OS's own tree of files (IXFS:$), as on Linux */
void root_init(const char *top, const char *riscos);
bool root_on(void);
bool root_map(const char *g, char *out, size_t n, bool *ro);
bool root_guest(const char *m, char *out, size_t n);
bool root_grant(const char *m, char *out, size_t n);
char **root_env(char **env);
char **root_args(int n, char **v);
bool root_hides_in(const char *m);
bool root_hides_finder_files(void);
const char *const *root_extra(const char *m, int *n);	/* names added to Mac folder m's listing */
bool root_gone(const char *m, const char *name);	/* a place in / whose Mac folder has gone */
bool root_noexec(const char *m);	/* Mac file m is outside RoMac's folders: no execute bits */
void root_show_hidden(bool show);	/* Show Hidden Mac Files, from now on */
size_t name_to_riscos(const char *in, char *out, size_t n);	/* a Mac name in RISC OS's characters */
const char *media_dir(void);			/* the host folder that is /riscos, or NULL */
void media_path(char *p, size_t n);
bool media_noexec(dev_t dev);			/* a file on the Mac discs: shown not executable */		/* /riscos/... to the host path, in place */
int media_at(int dirfd, char *p, size_t n);	/* the same for a path relative to dirfd; gives dirfd */
#endif
/* the next terminal (RiSH) starts in this host folder, if within 15 s
   (mac/cmd.c, win/cmd.c) */
void cmd_tty_dir(const char *host_dir);
/* readlink of /proc/self/exe and the like: the length, or -1 if not one. */
int procfs_readlink(const char *path, char *buf, size_t size);
extern const char *image_path_abs;
extern gaddr mem_stack_top;

/* ---- threads and the run loop (thread.c) ---- */

struct sfilter;
struct gtimer;

/* A 32-bit ARM siginfo: si_signo, si_errno, si_code, then the union's words
   (f[0] is at offset 12). */
struct siginfo32 {
	int32_t signo, errno_, code;
	uint32_t f[29];
};
_Static_assert(sizeof(struct siginfo32) == 128, "siginfo is 128 bytes");

struct sigq {
	struct sigq *next;
	struct siginfo32 info;
	struct gtimer *timer;		/* a POSIX timer's signal: its overrun is counted */
};
struct sigpend {
	uint64_t set;			/* bit n-1: signal n is queued */
	struct sigq *q[65];
};

/* what a fault's frame says besides the registers */
struct sigframe_extra {
	uint32_t trap_no, error_code, fault_address;
};

enum { INVAL_MAX = 256 };	/* code invalidations waiting for a thread: as many, and all its code goes instead */
struct gthread {
	int out_why;
	uint32_t out_nr;	/* (thread.c, RUNWAY_SVC_COUNTS: why the last run ended) */
	struct timespec out_t;
	tarmac *cpu;
	pid_t tid;
	pthread_t pthread;
	uint64_t sigmask;		/* blocked signals: bit n-1 is signal n */
	struct { gaddr sp; uint32_t size; uint32_t flags; } altstack;
	struct sfilter *filters;	/* seccomp filters, newest first */
	bool no_new_privs;
	gaddr clear_child_tid;
	char name[16];

	/* signals (signal.c) */
	struct sigpend pending;		/* thread-directed */
	int sig_check;			/* look at signals before the next run */
	int in_block;			/* in a host call a guest signal should end */
	uint64_t saved_mask;		/* the mask before a temporary one */
	bool has_saved_mask;

	/* code invalidations other threads have asked for (mem.c) */
	pthread_mutex_t inval_lock;
	struct inval { void *host; size_t len; } inval[INVAL_MAX];
	size_t inval_count;

	/* the host's way to wake it (host_*.c) */
	int wake_fd[2];			/* macOS: a pipe its blocking calls watch */
	void *futex_waiter;		/* macOS: its futex wait, if waiting */
	int wake_pending;

	struct gthread *next;
};

extern __thread struct gthread *cur;

tarmac *cpu_create(void);
void run_lock(struct gthread *t);
void run_unlock(void);
struct gthread *thread_new(void);
void code_stats_end(void);
void thread_run(struct gthread *t) __attribute__((noreturn));
void threads_invalidate_code(gaddr addr, uint32_t len);
extern uint64_t code_inval_pages, code_kept_pages;	/* pages a file mapping invalidated or kept (mem_packed.c) */
/* Exact Instruction Counting (thread.c): Tarmac counts loops' passes */
bool exactcount_on(void);
/* strict hardware mode (stricthw.c) */
bool stricthw_on(void);
/* native code's flat-map faults so far (macOS, Windows; mem_packed.c) */
uint64_t mem_flat_faults(void);
bool stricthw_exec_ok(uint32_t addr);
void stricthw_apply(tarmac *cpu);
bool stricthw_swi(tarmac_user_state *s, uint32_t insn, uint32_t pc_after);
void stricthw_unmapped(uint32_t base, uint32_t len);
int32_t stricthw_call(uint32_t what, uint32_t a, uint32_t b);
void threads_invalidate_host(void *host, uint32_t len);
void threads_lock_list(void);
void threads_unlock_list(void);
struct gthread *threads_first(void);
/* The thread with this tid, with the list locked (unlock it after), or NULL
   with the list unlocked. */
struct gthread *thread_find(pid_t tid);
void swi_stats(uint64_t *fast, uint64_t *slow);
extern uint64_t guest_insns, guest_run_ns;	/* instructions run (all threads), and the time running them */
void thread_exit(struct gthread *t, int status) __attribute__((noreturn));
int64_t thread_clone(struct gthread *t, tarmac_user_state *s, uint32_t flags,
		     gaddr newsp, gaddr ptid, gaddr tls, gaddr ctid);

/* ---- system calls (syscall.c) ---- */

void do_syscall(struct gthread *t, tarmac_user_state *s);

/* ---- seccomp (seccomp.c) ---- */

int seccomp_install(struct gthread *t, gaddr fprog);
struct sfilter *sfilter_ref(struct sfilter *f);
/* The filters' decision for an SVC at `pc_after` (the address after it): a
   SECCOMP_RET_* value. ALLOW when no filter is installed. */
uint32_t seccomp_check(struct gthread *t, const tarmac_user_state *s, gaddr pc_after);

/* ---- signals (signal.c) ---- */

#define GSIG_MAX 64
struct gsigaction {
	gaddr handler;
	uint32_t flags;
	gaddr restorer;
	uint64_t mask;
};
extern struct gsigaction sigactions[GSIG_MAX + 1];
extern pthread_mutex_t sigaction_lock;

extern int wake_signal;		/* the host signal that ends a blocked host call */

void sig_init_info(struct siginfo32 *i, int sig, int code);
void sig_send_thread(struct gthread *t, const struct siginfo32 *info, struct gtimer *timer);
void sig_send_process(const struct siginfo32 *info, struct gtimer *timer);
bool sig_deliverable(struct gthread *t);
void sig_deliver_pending(struct gthread *t);
void sig_force(struct gthread *t, tarmac_user_state *s, const struct siginfo32 *info,
	       const struct sigframe_extra *x);
bool sig_setup_frame(struct gthread *t, tarmac_user_state *s, int sig, const struct siginfo32 *info,
		     const struct sigframe_extra *x, bool full);
bool sig_temp_mask(struct gthread *t, gaddr set);
void sig_restore_temp_mask(struct gthread *t);
void sys_rt_sigreturn(struct gthread *t, tarmac_user_state *s);
int64_t sys_rt_sigaction(int sig, gaddr act, gaddr oact, uint32_t size);
int64_t sys_rt_sigprocmask(struct gthread *t, int how, gaddr set, gaddr oset, uint32_t size);
int64_t sys_rt_sigpending(struct gthread *t, gaddr set, uint32_t size);
int64_t sys_sigaltstack(struct gthread *t, gaddr ss, gaddr oss, uint32_t sp);
int64_t sys_kill(struct gthread *t, int32_t pid, int32_t tid, int sig, bool thread);

/* ---- timers and signal-driven I/O (events.c) ---- */

void events_init(void);
/* A timer's queued signal was taken (info to fill in si_overrun) or thrown
   away (info NULL). Called with the signal queues locked. */
void timer_dequeued(struct gtimer *timer, struct siginfo32 *info);
int64_t sys_timer_create(struct gthread *t, int32_t clock, gaddr sevp, gaddr idp);
int64_t sys_timer_settime(int32_t id, int32_t flags, gaddr nv, gaddr ov, bool time64);
int64_t sys_timer_gettime(int32_t id, gaddr cv, bool time64);
int64_t sys_timer_getoverrun(int32_t id);
int64_t sys_timer_delete(int32_t id);
/* fcntl's signal-driven I/O: O_ASYNC, F_SETOWN, F_SETSIG (fcntl(2)) */
int64_t async_set(int fd, bool on);
void async_note_full(int fd);
int64_t async_setown(int fd, int32_t owner);
int64_t async_getown(int fd);
int64_t async_setsig(int fd, int32_t sig);
int64_t async_getsig(int fd);
bool async_is_on(int fd);
void async_closed(int fd);
/* A blocking host call a guest signal can end: run with the wake signal
   let through, atomically where the call allows. Returns -EINTR when a
   guest signal is (or becomes) deliverable. */
int64_t blocking_epoll_pwait(struct gthread *t, int epfd, void *ev, int max, int timeout);
int64_t blocking_ppoll(struct gthread *t, void *fds, unsigned n, const struct timespec *timeout);

void fflush_all(void);

#endif
