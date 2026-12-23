/*
 * events.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's asynchronous signal sources: POSIX timers (timer_create(2)),
 * signal-driven I/O (fcntl(2) O_ASYNC, F_SETOWN, F_SETSIG), and the host
 * calls a guest signal must end (epoll_pwait, ppoll, sleeps).
 *
 * Linux back end: each guest timer is a host timerfd, and one host thread
 * waits on every timerfd and O_ASYNC descriptor with epoll, turning each
 * expiry or readiness into a guest signal. A guest thread blocked in a host
 * call is woken with a host signal of Runway's own (wake_signal), which it
 * lets through only inside the call: atomically, for epoll_pwait and ppoll.
 */
#include "runway.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

int wake_signal;
static int ev_fd = -1;			/* the events thread's epoll */
static pthread_once_t ev_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;

#define KIND_TIMER 1ull
#define KIND_ASYNC 2ull

/* ---- timers ---- */

#define NTIMERS 64
#define A_SIGEV_SIGNAL 0
#define A_SIGEV_NONE 1
#define A_SIGEV_THREAD 2
#define A_SIGEV_THREAD_ID 4
#define A_SIGALRM 14
#define A_SI_TIMER (-2)

struct gtimer {
	bool used;
	int id;
	int tfd;
	int signo;
	uint32_t value;		/* sigev_value: si_value */
	int notify;
	pid_t tid;		/* SIGEV_THREAD_ID */
	int queued;		/* its signal is queued, not yet taken */
	uint64_t overrun_acc;	/* expiries since it was queued, beyond the first */
	int32_t last_overrun;	/* timer_getoverrun */
};
static struct gtimer timers[NTIMERS];

static void handler_nothing(int s) { (void)s; }

void events_init(void)
{
	wake_signal = SIGRTMIN + 4;
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = handler_nothing;	/* no SA_RESTART: the call ends with EINTR */
	sigaction(wake_signal, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);		/* the guest's SIGPIPE is its own (syscall.c) */
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, wake_signal);
	pthread_sigmask(SIG_BLOCK, &s, NULL);	/* every thread made from now on too */
}

static void deliver_event(uint64_t data, uint32_t events);

static void *events_thread(void *arg)
{
	(void)arg;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	struct epoll_event ev[32];
	for (;;) {
		int n = epoll_wait(ev_fd, ev, 32, -1);
		for (int i = 0; i < n; i++)
			deliver_event(ev[i].data.u64, ev[i].events);
	}
	return NULL;
}

static void start_events_thread(void)
{
	ev_fd = epoll_create1(EPOLL_CLOEXEC);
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
	info.f[0] = (uint32_t)tm->id;	/* si_tid */
	info.f[1] = 0;			/* si_overrun: filled in when taken */
	info.f[2] = tm->value;		/* si_value */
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
	__atomic_store_n(&tm->queued, 0, __ATOMIC_RELEASE);
}

static void deliver_event(uint64_t data, uint32_t events)
{
	uint32_t kind = (uint32_t)(data >> 32), idx = (uint32_t)data;
	if (kind == KIND_TIMER) {
		struct gtimer *tm = &timers[idx];
		uint64_t n = 0;
		if (read(tm->tfd, &n, 8) != 8 || n == 0)
			return;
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
		int sig = (int)async_getsig(fd);
		struct siginfo32 info;
		if (sig) {
			/* F_SETSIG: the signal says what happened (fcntl(2), sigaction(2)) */
			int code = (events & EPOLLIN) ? 1 /* POLL_IN */ : (events & EPOLLOUT) ? 2 /* POLL_OUT */ :
				   (events & (EPOLLHUP | EPOLLRDHUP)) ? 6 /* POLL_HUP */ : 4 /* POLL_ERR */;
			uint32_t band = 0;
			if (events & EPOLLIN) band |= POLLIN | POLLRDNORM;
			if (events & EPOLLOUT) band |= POLLOUT | POLLWRNORM | POLLWRBAND;
			if (events & EPOLLERR) band |= POLLERR;
			if (events & (EPOLLHUP | EPOLLRDHUP)) band |= POLLHUP;
			sig_init_info(&info, sig, code);
			info.f[0] = band;	/* si_band */
			info.f[1] = (uint32_t)fd;	/* si_fd */
		} else
			sig_init_info(&info, 29 /* SIGIO */, 0x80 /* SI_KERNEL */);
		sig_send_process(&info, NULL);
	}
}

/* The ARM struct sigevent: sigev_value, sigev_signo, sigev_notify, then the
   union (the thread ID first). */
int64_t sys_timer_create(struct gthread *t, int32_t clock, gaddr sevp, gaddr idp)
{
	if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME)
		return -EINVAL;
	uint32_t ev[4] = { 0, A_SIGALRM, A_SIGEV_SIGNAL, 0 };
	if (sevp) {
		if (!mem_ok(sevp, 16, false))
			return -EFAULT;
		memcpy(ev, G(sevp), 16);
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
	int tfd = timerfd_create(clock, TFD_CLOEXEC | TFD_NONBLOCK);
	if (tfd < 0) {
		int e = errno;
		pthread_mutex_unlock(&ev_lock);
		return -e;
	}
	struct gtimer *tm = &timers[id];
	memset(tm, 0, sizeof *tm);
	tm->used = true;
	tm->id = id;
	tm->tfd = tfd;
	tm->signo = (int)ev[1];
	tm->value = sevp ? ev[0] : (uint32_t)id;
	tm->notify = notify;
	tm->tid = (notify & A_SIGEV_THREAD_ID) ? (pid_t)ev[3] : t->tid;
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = KIND_TIMER << 32 | (uint32_t)id };
	epoll_ctl(ev_fd, EPOLL_CTL_ADD, tfd, &e);
	pthread_mutex_unlock(&ev_lock);
	static bool logged;
	if (!logged) {
		logged = true;
		rw_log("timer_create: sigev_notify %d, signal %u (question Q3)", notify, ev[1]);
	}
	memcpy(G(idp), &id, 4);
	return 0;
}

static struct gtimer *timer_get(int32_t id)
{
	return id >= 0 && id < NTIMERS && timers[id].used ? &timers[id] : NULL;
}

/* struct itimerspec: the 32-bit one (4 words) or the 64-bit one (4 doublewords) */
static bool its_in(gaddr g, struct itimerspec *v, bool time64)
{
	if (!mem_ok(g, time64 ? 32 : 16, false))
		return false;
	if (time64) {
		int64_t w[4];
		memcpy(w, G(g), 32);
		*v = (struct itimerspec){ { w[0], w[1] }, { w[2], w[3] } };
	} else {
		int32_t w[4];
		memcpy(w, G(g), 16);
		*v = (struct itimerspec){ { w[0], w[1] }, { w[2], w[3] } };
	}
	return true;
}

static bool its_out(gaddr g, const struct itimerspec *v, bool time64)
{
	if (!mem_ok(g, time64 ? 32 : 16, true))
		return false;
	if (time64) {
		int64_t w[4] = { v->it_interval.tv_sec, v->it_interval.tv_nsec, v->it_value.tv_sec, v->it_value.tv_nsec };
		memcpy(G(g), w, 32);
	} else {
		int32_t w[4] = { (int32_t)v->it_interval.tv_sec, (int32_t)v->it_interval.tv_nsec,
				 (int32_t)v->it_value.tv_sec, (int32_t)v->it_value.tv_nsec };
		memcpy(G(g), w, 16);
	}
	return true;
}

int64_t sys_timer_settime(int32_t id, int32_t flags, gaddr nv, gaddr ov, bool time64)
{
	struct gtimer *tm = timer_get(id);
	if (!tm)
		return -EINVAL;
	struct itimerspec n, o;
	if (!its_in(nv, &n, time64))
		return -EFAULT;
	if (timerfd_settime(tm->tfd, (flags & 1) ? TFD_TIMER_ABSTIME : 0, &n, &o))
		return -errno;
	if (ov && !its_out(ov, &o, time64))
		return -EFAULT;
	return 0;
}

int64_t sys_timer_gettime(int32_t id, gaddr cv, bool time64)
{
	struct gtimer *tm = timer_get(id);
	if (!tm)
		return -EINVAL;
	struct itimerspec c;
	if (timerfd_gettime(tm->tfd, &c))
		return -errno;
	return its_out(cv, &c, time64) ? 0 : -EFAULT;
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
	epoll_ctl(ev_fd, EPOLL_CTL_DEL, tm->tfd, NULL);
	close(tm->tfd);
	tm->used = false;
	pthread_mutex_unlock(&ev_lock);
	return 0;
}

/* ---- signal-driven I/O ---- */

#define NFDS 1024
static struct {
	bool on;
	int32_t owner;
	int32_t sig;
} afd[NFDS];

bool async_is_on(int fd)
{
	return fd >= 0 && fd < NFDS && afd[fd].on;
}

int64_t async_set(int fd, bool on)
{
	if (fd < 0 || fd >= NFDS)
		return on ? -EINVAL : 0;
	pthread_once(&ev_once, start_events_thread);
	pthread_mutex_lock(&ev_lock);
	if (on && !afd[fd].on) {
		/* edge-triggered: a signal when input arrives or output space
		   appears, as F_SETSIG describes */
		struct epoll_event e = { .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
					 .data.u64 = KIND_ASYNC << 32 | (uint32_t)fd };
		if (epoll_ctl(ev_fd, EPOLL_CTL_ADD, fd, &e) && errno != EEXIST) {
			int err = errno;
			pthread_mutex_unlock(&ev_lock);
			return -err;
		}
	} else if (!on && afd[fd].on)
		epoll_ctl(ev_fd, EPOLL_CTL_DEL, fd, NULL);
	afd[fd].on = on;
	pthread_mutex_unlock(&ev_lock);
	return 0;
}

void async_closed(int fd)
{
	if (fd >= 0 && fd < NFDS) {
		afd[fd].on = false;
		afd[fd].owner = 0;
		afd[fd].sig = 0;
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

static void unblocked_mask(sigset_t *m)
{
	pthread_sigmask(SIG_SETMASK, NULL, m);
	sigdelset(m, wake_signal);
}

static int64_t ms_left(const struct timespec *deadline)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t ms = (deadline->tv_sec - now.tv_sec) * 1000 + (deadline->tv_nsec - now.tv_nsec) / 1000000;
	return ms < 0 ? 0 : ms;
}

int64_t blocking_epoll_pwait(struct gthread *t, int epfd, void *ev, int max, int timeout)
{
	sigset_t m;
	unblocked_mask(&m);
	struct timespec deadline;
	if (timeout > 0) {
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += timeout / 1000;
		deadline.tv_nsec += (timeout % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
	}
	int64_t r;
	__atomic_store_n(&t->in_block, 1, __ATOMIC_SEQ_CST);
	for (;;) {
		if (sig_deliverable(t)) {
			r = -EINTR;
			break;
		}
		long rr = syscall(SYS_epoll_pwait, epfd, ev, max, timeout, &m, 8);
		r = rr == -1 ? -errno : rr;
		if (r != -EINTR || sig_deliverable(t))
			break;
		if (timeout > 0)
			timeout = (int)ms_left(&deadline);	/* woken for nothing: wait the rest */
	}
	__atomic_store_n(&t->in_block, 0, __ATOMIC_SEQ_CST);
	return r;
}

int64_t blocking_ppoll(struct gthread *t, void *fds, unsigned n, const struct timespec *timeout)
{
	sigset_t m;
	unblocked_mask(&m);
	struct timespec deadline, left;
	if (timeout) {
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += timeout->tv_sec;
		deadline.tv_nsec += timeout->tv_nsec;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
		left = *timeout;
	}
	int64_t r;
	__atomic_store_n(&t->in_block, 1, __ATOMIC_SEQ_CST);
	for (;;) {
		if (sig_deliverable(t)) {
			r = -EINTR;
			break;
		}
		long rr = syscall(SYS_ppoll, fds, n, timeout ? &left : NULL, &m, 8);
		r = rr == -1 ? -errno : rr;
		if (r != -EINTR || sig_deliverable(t))
			break;
		if (timeout) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			int64_t ns = (deadline.tv_sec - now.tv_sec) * 1000000000LL + (deadline.tv_nsec - now.tv_nsec);
			if (ns < 0)
				ns = 0;
			left.tv_sec = ns / 1000000000LL;
			left.tv_nsec = ns % 1000000000LL;
		}
	}
	__atomic_store_n(&t->in_block, 0, __ATOMIC_SEQ_CST);
	return r;
}

void fflush_all(void)
{
	fflush(NULL);
}
