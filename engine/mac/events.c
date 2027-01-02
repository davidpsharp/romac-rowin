/*
 * events.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's asynchronous signal sources on macOS: POSIX timers
 * (timer_create(2)), signal-driven I/O (fcntl(2) O_ASYNC, F_SETOWN,
 * F_SETSIG), and the host calls a guest signal must end (epoll_pwait, ppoll,
 * sleeps).
 *
 * One host thread waits on a kqueue holding every guest timer (EVFILT_TIMER)
 * and every O_ASYNC descriptor (EVFILT_READ and EVFILT_WRITE, edge-triggered),
 * turning each into a guest signal. A guest thread blocked in a host call
 * also watches its own wake pipe, which host_wake_thread writes to.
 */
#include "host.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

int wake_signal;			/* unused here: wakes go through pipes */
static int kq = -1;
static pthread_once_t ev_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;

#define KIND_TIMER 1ull
#define KIND_ASYNC 2ull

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
	/* the timer's state, in CLOCK_MONOTONIC nanoseconds */
	uint64_t due;		/* the next expiry; 0: disarmed */
	uint64_t interval;
	bool first;		/* armed for the first expiry, before the interval */
	uint64_t taken;		/* the expiry whose signal the guest last took, on the
				   timer's schedule; 0: none since it was set */
};
static struct gtimer timers[NTIMERS];

void events_init(void)
{
	signal(SIGPIPE, SIG_IGN);
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void deliver_event(const struct kevent *k);

static void *events_thread(void *arg)
{
	(void)arg;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	struct kevent ev[32];
	for (;;) {
		int n = kevent(kq, NULL, 0, ev, 32, NULL);
		for (int i = 0; i < n; i++)
			deliver_event(&ev[i]);
	}
	return NULL;
}

static void start_events_thread(void)
{
	kq = kqueue();
	int hi = fcntl(kq, F_DUPFD_CLOEXEC, 900);
	if (hi >= 0) {
		close(kq);
		kq = hi;
	}
	pthread_t th;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&th, &a, events_thread, NULL))
		rw_fatal("can't start the events thread");
	pthread_attr_destroy(&a);
}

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

/* (Re)arm the kqueue timer for tm's next expiry. With ev_lock held. */
static void arm(struct gtimer *tm)
{
	struct kevent k;
	if (!tm->due) {
		EV_SET(&k, tm->id, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
		kevent(kq, &k, 1, NULL, 0, NULL);
		return;
	}
	uint64_t n = now_ns();
	int64_t first = tm->due > n ? (int64_t)(tm->due - n) : 1;
	if (tm->interval && !tm->first) {
		EV_SET(&k, tm->id, EVFILT_TIMER, EV_ADD | EV_ENABLE, NOTE_NSECONDS | NOTE_CRITICAL, (intptr_t)tm->interval,
		       (void *)(uintptr_t)(KIND_TIMER << 32 | (uint32_t)tm->id));
	} else {
		EV_SET(&k, tm->id, EVFILT_TIMER, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, (intptr_t)first,
		       (void *)(uintptr_t)(KIND_TIMER << 32 | (uint32_t)tm->id));
	}
	kevent(kq, &k, 1, NULL, 0, NULL);
}

static bool async_take_full(int fd);

/* fcntl(2)'s signal for an O_ASYNC descriptor: SIGIO, or F_SETSIG's with what happened */
static void async_signal(int fd, bool in, bool out, bool hup)
{
	int sig = (int)async_getsig(fd);
	struct siginfo32 info;
	if (sig) {
		int code = in ? 1 : out ? 2 : hup ? 6 : 4;
		uint32_t band = 0;
		if (in) band |= 0x001 | 0x040;			/* POLLIN | POLLRDNORM */
		if (out) band |= 0x004 | 0x100 | 0x200;		/* POLLOUT | POLLWRNORM | POLLWRBAND */
		if (hup) band |= 0x010;				/* POLLHUP */
		sig_init_info(&info, sig, code);
		info.f[0] = band;
		info.f[1] = (uint32_t)fd;
	} else
		sig_init_info(&info, 29 /* SIGIO */, 0x80 /* SI_KERNEL */);
	sig_send_process(&info, NULL);
}

static void deliver_event(const struct kevent *k)
{
	uint64_t data = (uint64_t)(uintptr_t)k->udata;
	uint32_t kind = (uint32_t)(data >> 32), idx = (uint32_t)data;
	if (kind == KIND_TIMER && k->filter == EVFILT_TIMER) {
		pthread_mutex_lock(&ev_lock);
		struct gtimer *tm = &timers[idx];
		if (!tm->used || !tm->due) {
			pthread_mutex_unlock(&ev_lock);
			return;
		}
		uint64_t n = k->data > 0 ? (uint64_t)k->data : 1;
		if (tm->first) {
			n = 1;
			tm->first = false;
			if (tm->interval) {
				tm->due += tm->interval;
				arm(tm);	/* now periodic */
			} else
				tm->due = 0;
		} else if (tm->interval)
			tm->due += n * tm->interval;
		pthread_mutex_unlock(&ev_lock);
		if (tm->notify == A_SIGEV_NONE)
			return;
		if (__atomic_exchange_n(&tm->queued, 1, __ATOMIC_ACQ_REL))
			__atomic_add_fetch(&tm->overrun_acc, n, __ATOMIC_ACQ_REL);
		else {
			__atomic_store_n(&tm->overrun_acc, n - 1, __ATOMIC_RELEASE);
			send_timer_signal(tm);
		}
	} else if (kind == KIND_ASYNC) {
		int fd = (int)idx;
		if (!async_is_on(fd))
			return;
		if (k->filter == EVFILT_WRITE && !(k->flags & EV_EOF) &&
		    !async_take_full(fd))
			return;
		if (opt.strace)
			rw_log("fd %d ready (filter %d, %ld bytes): signal %d", fd, k->filter, (long)k->data,
			       (int)async_getsig(fd));
		async_signal(fd, k->filter == EVFILT_READ, k->filter == EVFILT_WRITE, (k->flags & EV_EOF) != 0);
	}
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
			struct timespec c;
			clock_gettime(tm->clock == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &c);
			uint64_t cn = (uint64_t)c.tv_sec * 1000000000ull + (uint64_t)c.tv_nsec;
			value = value > cn ? value - cn : 1;
		}
		tm->due = now_ns() + value;
		tm->first = true;
	}
	arm(tm);
	pthread_mutex_unlock(&ev_lock);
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
	arm(tm);
	tm->used = false;
	pthread_mutex_unlock(&ev_lock);
	return 0;
}

/* ---- signal-driven I/O ---- */

#define NFDS 1024
static struct {
	bool on;
	bool full;	/* a write found no room: say when there is (Linux's rule) */
	int32_t owner;
	int32_t sig;
} afd[NFDS];

bool async_is_on(int fd) { return fd >= 0 && fd < NFDS && afd[fd].on; }

static bool async_take_full(int fd)
{
	return fd >= 0 && fd < NFDS && __atomic_exchange_n(&afd[fd].full, false, __ATOMIC_ACQ_REL);
}

/* A write to fd returned EAGAIN, or a connect EINPROGRESS. Linux signals an
   O_ASYNC socket or pipe that it can be written to only after that; kqueue
   reports every change in the room left, which would signal the guest after
   each write. The room, or the connection (one to this computer is often up
   by now), can have come between the call and here: its event found nothing
   asked for and was dropped, and being edge-triggered won't come again. So
   look, and if it has come, signal now. */
void async_note_full(int fd)
{
	if (fd < 0 || fd >= NFDS || !afd[fd].on)
		return;
	__atomic_store_n(&afd[fd].full, true, __ATOMIC_SEQ_CST);
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	if (poll(&p, 1, 0) > 0 && !(p.revents & POLLNVAL) && async_take_full(fd))
		async_signal(fd, false, true, (p.revents & (POLLHUP | POLLERR)) != 0);
}

int64_t async_set(int fd, bool on)
{
	if (fd < 0 || fd >= NFDS)
		return on ? -EINVAL : 0;
	pthread_once(&ev_once, start_events_thread);
	pthread_mutex_lock(&ev_lock);
	if (on != afd[fd].on) {
		struct kevent k[2];
		void *ud = (void *)(uintptr_t)(KIND_ASYNC << 32 | (uint32_t)fd);
		uint16_t f = on ? EV_ADD | EV_ENABLE | EV_CLEAR : EV_DELETE;
		EV_SET(&k[0], fd, EVFILT_READ, f, 0, 0, ud);
		EV_SET(&k[1], fd, EVFILT_WRITE, f, 0, 0, ud);
		if (kevent(kq, k, 2, NULL, 0, NULL) && on) {
			int err = errno;
			pthread_mutex_unlock(&ev_lock);
			return -err;
		}
	}
	afd[fd].on = on;
	pthread_mutex_unlock(&ev_lock);
	return 0;
}

void async_closed(int fd)
{
	if (fd >= 0 && fd < NFDS) {
		if (afd[fd].on)
			async_set(fd, false);	/* closing removes it from the kqueue anyway */
		afd[fd].owner = 0;
		afd[fd].sig = 0;
		afd[fd].full = false;
	}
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

/* ---- blocking host calls a guest signal ends ---- */

static void drain(int fd)
{
	char buf[64];
	while (read(fd, buf, sizeof buf) > 0)
		;
}

/* poll(2) on fds (the last is the thread's wake pipe) until one is ready,
   the deadline passes (deadline 0: none), or a guest signal is
   deliverable (-EINTR). */
static int64_t wait_fds(struct gthread *t, struct pollfd *p, unsigned n, uint64_t deadline, bool has_deadline)
{
	int64_t r;
	__atomic_store_n(&t->in_block, 1, __ATOMIC_SEQ_CST);
	for (;;) {
		if (sig_deliverable(t)) {
			r = -EINTR;
			break;
		}
		int ms = -1;
		if (has_deadline) {
			uint64_t now = now_ns();
			ms = deadline > now ? (int)((deadline - now + 999999) / 1000000) : 0;
		}
		int k = poll(p, n, ms);
		if (k < 0 && errno != EINTR) {
			r = -errno;
			break;
		}
		if (k > 0 && (p[n - 1].revents & POLLIN)) {
			drain(p[n - 1].fd);
			p[n - 1].revents = 0;
			k--;
			if (sig_deliverable(t)) {
				r = -EINTR;
				break;
			}
		}
		if (k > 0) {
			r = k;
			break;
		}
		if (k == 0 && has_deadline && now_ns() >= deadline) {
			r = 0;
			break;
		}
	}
	__atomic_store_n(&t->in_block, 0, __ATOMIC_SEQ_CST);
	return r;
}

int64_t epoll_collect(int ep, gaddr gev, int max);	/* mac/syscall.c */

int64_t blocking_epoll_pwait(struct gthread *t, int epfd, void *ev, int max, int timeout)
{
	gaddr gev = (gaddr)(uintptr_t)ev;
	int64_t r = epoll_collect(epfd, gev, max);
	if (r != 0 || timeout == 0)
		return r;
	struct pollfd p[2] = { { epfd, POLLIN, 0 }, { t->wake_fd[0], POLLIN, 0 } };
	uint64_t deadline = timeout > 0 ? now_ns() + (uint64_t)timeout * 1000000ull : 0;
	for (;;) {
		r = wait_fds(t, p, 2, deadline, timeout > 0);
		if (r <= 0)
			return r;
		r = epoll_collect(epfd, gev, max);
		if (r != 0)
			return r;
		if (timeout > 0 && now_ns() >= deadline)
			return 0;
	}
}

/* Linux's struct pollfd is Darwin's, but some event bits differ */
static short pev_in(uint16_t e)
{
	short h = (short)(e & 0x3f);			/* IN PRI OUT ERR HUP NVAL */
	if (e & 0x040) h |= POLLRDNORM;
	if (e & 0x080) h |= POLLRDBAND;
	if (e & 0x100) h |= POLLWRNORM;
	if (e & 0x200) h |= POLLWRBAND;
	return h;
}
static uint16_t pev_out(short h, uint16_t asked)
{
	uint16_t e = (uint16_t)(h & 0x3f);
	if (h & POLLRDNORM) e |= 0x040;
	if (h & POLLRDBAND) e |= 0x080;
	if ((h & POLLWRNORM) && (asked & 0x100)) e |= 0x100;
	if (h & POLLWRBAND) e |= 0x200;
	return e;
}

int64_t blocking_ppoll(struct gthread *t, void *fds, unsigned n, const struct timespec *timeout)
{
	gaddr g = (gaddr)(uintptr_t)fds;
	if (n > 1024)
		return -EINVAL;
	if (n && !mem_ok(g, n * 8, true))
		return -EFAULT;
	struct pollfd *p = calloc(n + 1, sizeof *p);
	uint32_t (*gp)[2] = calloc(n ? n : 1, 8);
	if (n)
		mem_copy_in(gp, g, n * 8);
	for (unsigned i = 0; i < n; i++) {
		p[i].fd = (int)gp[i][0];
		p[i].events = pev_in((uint16_t)gp[i][1]);
	}
	p[n].fd = t->wake_fd[0];
	p[n].events = POLLIN;
	uint64_t deadline = 0;
	if (timeout)
		deadline = now_ns() + (uint64_t)timeout->tv_sec * 1000000000ull + (uint64_t)timeout->tv_nsec;
	int64_t r = wait_fds(t, p, n + 1, deadline, timeout != NULL);
	if (r >= 0 && n) {
		r = 0;
		for (unsigned i = 0; i < n; i++) {
			uint16_t ev = pev_out(p[i].revents, (uint16_t)gp[i][1]);
			gp[i][1] = (gp[i][1] & 0xffff) | (uint32_t)ev << 16;
			if (ev)
				r++;
		}
		mem_copy_out(g, gp, n * 8);
	}
	free(p);
	free(gp);
	return r;
}

void fflush_all(void) { fflush(NULL); }
