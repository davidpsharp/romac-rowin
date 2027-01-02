/*
 * events.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Timers and signal-driven I/O on Windows (RoWin): POSIX timers
 * (timer_create(2)) whose expiries send the guest its signals, from a timer
 * thread on a high-resolution waitable timer, as the Mac's kqueue thread
 * does (mac/events.c, whose timer rules this follows); and fcntl's
 * O_ASYNC bookkeeping (the signals themselves come with stage 2's I/O
 * thread). The blocking waits are win/syscall.c's, with the descriptors.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#include "host.h"
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static pthread_once_t ev_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;
static HANDLE changed, wtimer;

/* ---- timers ---- */

#define NTIMERS 64
#define A_SIGEV_SIGNAL 0
#define A_SIGEV_NONE 1
#define A_SIGEV_THREAD_ID 4
#define A_SIGALRM 14
#define A_SI_TIMER (-2)

struct gtimer {
	bool used;
	int id;
	int signo;
	uint32_t value;
	int notify;
	pid_t tid;
	int queued;
	uint64_t overrun_acc;
	int32_t last_overrun;
	int clock;		/* Linux's clock ID */
	uint64_t due;		/* the next expiry, monotonic ns; 0: disarmed */
	uint64_t interval;
	uint64_t taken;		/* the expiry whose signal the guest last took, on the
				   timer's schedule; 0: none since it was set */
};
static struct gtimer timers[NTIMERS];

void events_init(void)
{
	timeBeginPeriod(1);
}

static uint64_t now_ns(void) { return win_clock_ns(1); }

static void send_timer_signal(struct gtimer *tm)
{
	struct siginfo32 info;
	sig_init_info(&info, tm->signo, A_SI_TIMER);
	info.f[0] = (uint32_t)tm->id;
	info.f[1] = 0;
	info.f[2] = tm->value;
	if (tm->notify & A_SIGEV_THREAD_ID) {
		struct gthread *t = thread_find(tm->tid);
		if (t) {
			sig_send_thread(t, &info, tm);
			threads_unlock_list();
		} else
			__atomic_store_n(&tm->queued, 0, __ATOMIC_RELEASE);
	} else
		sig_send_process(&info, tm);
}

void timer_dequeued(struct gtimer *tm, struct siginfo32 *info)
{
	uint64_t over = __atomic_exchange_n(&tm->overrun_acc, 0, __ATOMIC_ACQ_REL);
	int32_t o = over > 0x7fffffff ? 0x7fffffff : (int32_t)over;
	if (info) {
		info->f[1] = (uint32_t)o;
		tm->last_overrun = o;
	}
	/* the guest has this tick now: the countdown may start on the next
	   (current()); the timer thread has moved due past every expiry it
	   has signalled, so the latest is a period before it */
	uint64_t d = __atomic_load_n(&tm->due, __ATOMIC_ACQUIRE);
	if (d && tm->interval)
		__atomic_store_n(&tm->taken, d - tm->interval, __ATOMIC_RELEASE);
	__atomic_store_n(&tm->queued, 0, __ATOMIC_RELEASE);
}

/* the timer thread: sleeps until the next expiry or a change */
static void *timer_thread(void *arg)
{
	(void)arg;
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	HANDLE w[2] = { changed, wtimer };
	for (;;) {
		struct gtimer *fire[NTIMERS];
		uint64_t counts[NTIMERS];
		int nf = 0;
		uint64_t next = 0;
		pthread_mutex_lock(&ev_lock);
		uint64_t n = now_ns();
		for (int i = 0; i < NTIMERS; i++) {
			struct gtimer *tm = &timers[i];
			if (!tm->used || !tm->due)
				continue;
			if (tm->due <= n) {
				uint64_t c = 1;
				if (tm->interval) {
					c += (n - tm->due) / tm->interval;
					tm->due += c * tm->interval;
				} else
					tm->due = 0;
				if (tm->notify != A_SIGEV_NONE) {
					fire[nf] = tm;
					counts[nf++] = c;
				}
			}
			if (tm->due && (!next || tm->due < next))
				next = tm->due;
		}
		pthread_mutex_unlock(&ev_lock);
		for (int i = 0; i < nf; i++) {
			struct gtimer *tm = fire[i];
			if (__atomic_exchange_n(&tm->queued, 1, __ATOMIC_ACQ_REL))
				__atomic_add_fetch(&tm->overrun_acc, counts[i], __ATOMIC_ACQ_REL);
			else {
				__atomic_store_n(&tm->overrun_acc, counts[i] - 1, __ATOMIC_RELEASE);
				send_timer_signal(tm);
			}
		}
		if (next) {
			uint64_t now = now_ns();
			LARGE_INTEGER due;
			due.QuadPart = next > now ? -(LONGLONG)((next - now + 99) / 100) : -1;
			SetWaitableTimer(wtimer, &due, 0, NULL, NULL, FALSE);
			WaitForMultipleObjects(2, w, FALSE, INFINITE);
		} else
			WaitForSingleObject(changed, INFINITE);
	}
	return NULL;
}

static void start_events_thread(void)
{
	changed = CreateEventW(NULL, FALSE, FALSE, NULL);
	wtimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!wtimer)
		wtimer = CreateWaitableTimerW(NULL, FALSE, NULL);
	pthread_t th;
	if (pthread_create(&th, NULL, timer_thread, NULL))
		rw_fatal("can't start the timer thread");
	pthread_detach(th);
}

int64_t sys_timer_create(struct gthread *t, int32_t clock, gaddr sevp, gaddr idp)
{
	if (clock != 0 && clock != 1 && clock != 7)	/* REALTIME, MONOTONIC, BOOTTIME */
		return -EINVAL;
	uint32_t ev[4] = { 0, A_SIGALRM, A_SIGEV_SIGNAL, 0 };
	if (sevp) {
		if (!mem_ok(sevp, 16, false))
			return -EFAULT;
		mem_copy_in(ev, sevp, 16);
	}
	if (!mem_ok(idp, 4, true))
		return -EFAULT;
	int notify = (int)ev[2];
	if (notify != A_SIGEV_SIGNAL && notify != A_SIGEV_NONE && notify != A_SIGEV_THREAD_ID &&
	    notify != (A_SIGEV_SIGNAL | A_SIGEV_THREAD_ID))
		return -EINVAL;
	if (notify != A_SIGEV_NONE && (ev[1] < 1 || ev[1] > GSIG_MAX))
		return -EINVAL;
	pthread_once(&ev_once, start_events_thread);
	pthread_mutex_lock(&ev_lock);
	int id = 0;
	while (id < NTIMERS && timers[id].used)
		id++;
	if (id == NTIMERS) {
		pthread_mutex_unlock(&ev_lock);
		return -EAGAIN;
	}
	struct gtimer *tm = &timers[id];
	memset(tm, 0, sizeof *tm);
	tm->used = true;
	tm->id = id;
	tm->clock = clock;
	tm->signo = (int)ev[1];
	tm->value = sevp ? ev[0] : (uint32_t)id;
	tm->notify = notify;
	tm->tid = (notify & A_SIGEV_THREAD_ID) ? (pid_t)ev[3] : t->tid;
	pthread_mutex_unlock(&ev_lock);
	mem_copy_out(idp, &id, 4);
	return 0;
}

static struct gtimer *timer_get(int32_t id)
{
	return id >= 0 && id < NTIMERS && timers[id].used ? &timers[id] : NULL;
}

/* struct itimerspec: interval then value, 32- or 64-bit words */
static bool its_in(gaddr g, int64_t w[4], bool time64)
{
	if (!mem_ok(g, time64 ? 32 : 16, false))
		return false;
	if (time64)
		mem_copy_in(w, g, 32);
	else {
		int32_t v[4];
		mem_copy_in(v, g, 16);
		for (int i = 0; i < 4; i++)
			w[i] = v[i];
	}
	return true;
}

static bool its_out(gaddr g, const int64_t w[4], bool time64)
{
	if (!mem_ok(g, time64 ? 32 : 16, true))
		return false;
	if (time64)
		mem_copy_out(g, w, 32);
	else {
		int32_t v[4] = { (int32_t)w[0], (int32_t)w[1], (int32_t)w[2], (int32_t)w[3] };
		mem_copy_out(g, v, 16);
	}
	return true;
}

static void current(const struct gtimer *tm, int64_t w[4])
{
	uint64_t n = now_ns();
	/* RISC OS on Linux's HAL counter is timer 0's countdown, and the fine
	   clock (UnixLib's CLOCK_MONOTONIC, games' own) is the centisecond count
	   plus the time gone in this centisecond. The count goes up only when
	   the guest takes the tick's signal, which reaches it a little after the
	   expiry here. So the countdown runs to the expiry after the last one the
	   guest has taken, and stays at 1 ns once that has passed until the
	   guest takes it: the fine clock waits at the centisecond's end rather
	   than stepping back by up to a centisecond (Quake 3 slept out each
	   step back: 120-128 -> 198-206 fps on RoMac once it clamped its clock,
	   23 Dec 2026). Linux restarts the countdown at the expiry itself,
	   which is the same while signals are delivered at once. Before the
	   first tick is taken, the timer's own schedule. */
	uint64_t taken = __atomic_load_n(&tm->taken, __ATOMIC_ACQUIRE);
	uint64_t left;
	if (tm->due && tm->interval && taken) {
		uint64_t next = taken + tm->interval;
		left = next > n ? next - n : 1;
	} else {
		left = tm->due > n ? tm->due - n : 0;
		if (tm->due && tm->due <= n)
			left = tm->interval ? tm->interval - (n - tm->due) % tm->interval : 1;
	}
	w[0] = (int64_t)(tm->interval / 1000000000ull);
	w[1] = (int64_t)(tm->interval % 1000000000ull);
	w[2] = (int64_t)(left / 1000000000ull);
	w[3] = (int64_t)(left % 1000000000ull);
}

int64_t sys_timer_settime(int32_t id, int32_t flags, gaddr nv, gaddr ov, bool time64)
{
	pthread_mutex_lock(&ev_lock);
	struct gtimer *tm = timer_get(id);
	if (!tm) {
		pthread_mutex_unlock(&ev_lock);
		return -EINVAL;
	}
	int64_t w[4], o[4];
	if (!its_in(nv, w, time64)) {
		pthread_mutex_unlock(&ev_lock);
		return -EFAULT;
	}
	if (w[1] < 0 || w[1] >= 1000000000 || w[3] < 0 || w[3] >= 1000000000) {
		pthread_mutex_unlock(&ev_lock);
		return -EINVAL;
	}
	current(tm, o);
	uint64_t value = (uint64_t)w[2] * 1000000000ull + (uint64_t)w[3];
	tm->interval = (uint64_t)w[0] * 1000000000ull + (uint64_t)w[1];
	__atomic_store_n(&tm->taken, 0, __ATOMIC_RELEASE);
	if (value == 0)
		tm->due = 0;
	else {
		if (flags & 1) {	/* TIMER_ABSTIME: on the timer's clock */
			uint64_t cn = win_clock_ns(tm->clock == 0 ? 0 : 1);
			value = value > cn ? value - cn : 1;
		}
		tm->due = now_ns() + value;
	}
	pthread_mutex_unlock(&ev_lock);
	SetEvent(changed);
	if (opt.strace)
		rw_log("timer %d: value %lld.%09lld interval %lld.%09lld flags %d", id, (long long)w[2], (long long)w[3],
		       (long long)w[0], (long long)w[1], flags);
	if (ov && !its_out(ov, o, time64))
		return -EFAULT;
	return 0;
}

int64_t sys_timer_gettime(int32_t id, gaddr cv, bool time64)
{
	pthread_mutex_lock(&ev_lock);
	struct gtimer *tm = timer_get(id);
	if (!tm) {
		pthread_mutex_unlock(&ev_lock);
		return -EINVAL;
	}
	int64_t w[4];
	current(tm, w);
	pthread_mutex_unlock(&ev_lock);
	return its_out(cv, w, time64) ? 0 : -EFAULT;
}

int64_t sys_timer_getoverrun(int32_t id)
{
	struct gtimer *tm = timer_get(id);
	return tm ? tm->last_overrun : -EINVAL;
}

int64_t sys_timer_delete(int32_t id)
{
	pthread_mutex_lock(&ev_lock);
	struct gtimer *tm = timer_get(id);
	if (!tm) {
		pthread_mutex_unlock(&ev_lock);
		return -EINVAL;
	}
	tm->due = 0;
	tm->used = false;
	pthread_mutex_unlock(&ev_lock);
	if (changed)
		SetEvent(changed);
	return 0;
}

/* ---- signal-driven I/O: the bookkeeping (stage 2 sends the signals) ---- */

#define NFDS 4096	/* as in win/syscall.c */
static struct {
	bool on;
	bool full;
	int32_t owner;
	int32_t sig;
} afd[NFDS];

bool async_is_on(int fd) { return fd >= 0 && fd < NFDS && afd[fd].on; }

void async_note_full(int fd)
{
	if (fd >= 0 && fd < NFDS && afd[fd].on)
		__atomic_store_n(&afd[fd].full, true, __ATOMIC_RELEASE);
}

int64_t async_set(int fd, bool on)
{
	if (fd < 0 || fd >= NFDS)
		return on ? -EINVAL : 0;
	afd[fd].on = on;
	return 0;
}

void async_closed(int fd)
{
	if (fd >= 0 && fd < NFDS)
		memset(&afd[fd], 0, sizeof afd[fd]);
}

int64_t async_setown(int fd, int32_t owner)
{
	if (fd < 0 || fd >= NFDS)
		return -EBADF;
	afd[fd].owner = owner;
	return 0;
}

int64_t async_getown(int fd) { return fd >= 0 && fd < NFDS ? afd[fd].owner : -EBADF; }

int64_t async_setsig(int fd, int32_t sig)
{
	if (fd < 0 || fd >= NFDS)
		return -EBADF;
	if (sig < 0 || sig > GSIG_MAX)
		return -EINVAL;
	afd[fd].sig = sig;
	return 0;
}

int64_t async_getsig(int fd) { return fd >= 0 && fd < NFDS ? afd[fd].sig : -EBADF; }

void fflush_all(void) { fflush(NULL); }
