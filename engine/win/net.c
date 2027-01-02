/*
 * net.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The guest's network sockets on Windows (RoWin), through Winsock.
 *
 * Each guest socket (win/syscall.c's K_SOCK) is a Winsock socket registered
 * with WSAEventSelect, so Windows keeps it non-blocking: a guest call that
 * should block waits through win/syscall.c's wait (a guest signal ends it,
 * EINTR). A watcher thread turns the sockets' events into the guest's
 * O_ASYNC signals (fcntl F_SETSIG, POLL_IN and POLL_OUT), which RISC OS's
 * Internet module waits on: FD_READ, FD_ACCEPT and FD_CLOSE as input;
 * FD_WRITE (which Windows sends only after a send found no room, Linux's
 * rule for SIGIO) and FD_CONNECT as output. A connect's result comes with
 * FD_CONNECT, kept for SO_ERROR (Windows doesn't keep it there itself).
 *
 * Linux's structures and numbers (sockaddr families, SOL_SOCKET options,
 * MSG_ flags, errno) are translated here; the layouts are Linux's UAPI ones.
 * RISC OS's name servers (Inet$Resolvers) and its /etc/resolv.conf and
 * /etc/hosts come from Windows's own settings at start.
 *
 * Linux's ping sockets (AF_INET, SOCK_DGRAM, IPPROTO_ICMP: icmp(7)), which
 * RISC OS 5.31-32's Ping uses: Windows has none a user may open, so each is
 * a UDP socket on 127.0.0.1 (its inbox, so waiting and signals work as for
 * any socket). An echo request sent on it goes out through IcmpSendEcho2 on
 * a thread of its own, and the reply comes back to that socket's inbox as
 * Linux gives it: the ICMP message without an IP header, from the address
 * that answered. So a socket sees only the replies to its own requests, and
 * a request nobody answers just goes unanswered.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <afunix.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <pthread.h>
#include <windows.h>
#include "host.h"
#include "sharefs.h"
#include "win.h"
#include "arm_unistd.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#define L_AF_UNIX 1
#define L_AF_INET 2
#define L_AF_INET6 10
#define L_SOL_SOCKET 1
#define L_MSG_OOB 1
#define L_MSG_PEEK 2
#define L_MSG_TRUNC 0x20
#define L_MSG_DONTWAIT 0x40
#define L_MSG_WAITALL 0x100
#define L_MSG_NOSIGNAL 0x4000
#define L_O_NONBLOCK 04000
#define L_POLLIN 0x001
#define L_POLLPRI 0x002
#define L_POLLOUT 0x004
#define L_POLLERR 0x008
#define L_POLLHUP 0x010

struct wsock {
	SOCKET s;
	WSAEVENT ev;
	int type;			/* SOCK_STREAM or SOCK_DGRAM */
	volatile int afd;		/* the guest's descriptor while O_ASYNC is on, else -1 */
	volatile bool connecting;	/* a connect in progress */
	volatile int conn_err;		/* its result (a WSA error), for SO_ERROR */
	volatile bool listening;
	uint32_t rcvtimeo, sndtimeo;	/* ms, 0: none */
	int reuseaddr;			/* kept for getsockopt only */
	bool dead;			/* closed: the watcher frees it */
	struct gthread *volatile waiter;	/* a guest thread blocked on it (block), woken by its events */
	/* a RISC3D context's connection (win/risc3d.c): the player's header
	   still to come (r3d_got of it read), then the section it brought,
	   until recvmsg gives it to RISC OS */
	bool r3d_head;
	uint8_t r3d_got, r3d_buf[16];
	HANDLE r3d_sec;
	uint32_t r3d_size;
	/* a ping socket: where it's connected, and its inbox's address */
	bool icmp;
	struct sockaddr_in icmp_to, icmp_inbox;
	struct wsock *next;
};

static struct wsock *socks;	/* the watcher's list */
static SRWLOCK lock = SRWLOCK_INIT;
static HANDLE changed;		/* the list has changed */
static bool watcher_up;

/* ---- errors ---- */

static int wsa_errno(int e)
{
	switch (e) {
	case WSAEWOULDBLOCK: return EAGAIN;
	case WSAEINPROGRESS: return EINPROGRESS;
	case WSAEALREADY: return EALREADY;
	case WSAENOTSOCK: return ENOTSOCK;
	case WSAEDESTADDRREQ: return EDESTADDRREQ;
	case WSAEMSGSIZE: return EMSGSIZE;
	case WSAEPROTOTYPE: return EPROTOTYPE;
	case WSAENOPROTOOPT: return ENOPROTOOPT;
	case WSAEPROTONOSUPPORT:
	case WSAESOCKTNOSUPPORT:
		return EPROTONOSUPPORT;
	case WSAEOPNOTSUPP: return EOPNOTSUPP;
	case WSAEPFNOSUPPORT:
	case WSAEAFNOSUPPORT:
		return EAFNOSUPPORT;
	case WSAEADDRINUSE: return EADDRINUSE;
	case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
	case WSAENETDOWN: return ENETDOWN;
	case WSAENETUNREACH: return ENETUNREACH;
	case WSAENETRESET: return ECONNRESET;
	case WSAECONNABORTED: return ECONNABORTED;
	case WSAECONNRESET: return ECONNRESET;
	case WSAENOBUFS: return ENOBUFS;
	case WSAEISCONN: return EISCONN;
	case WSAENOTCONN: return ENOTCONN;
	case WSAESHUTDOWN: return EPIPE;
	case WSAETIMEDOUT: return ETIMEDOUT;
	case WSAECONNREFUSED: return ECONNREFUSED;
	case WSAEHOSTDOWN:
	case WSAEHOSTUNREACH:
		return EHOSTUNREACH;
	case WSAEACCES: return EACCES;
	case WSAEFAULT: return EFAULT;
	case WSAEINVAL: return EINVAL;
	case WSAEMFILE: return EMFILE;
	case WSAEINTR: return EINTR;
	case 0: return 0;
	default: return EIO;
	}
}

static int64_t fail(void) { return -wsa_errno(WSAGetLastError()); }

/* ---- the watcher: Winsock's events as the guest's signals ---- */

static void async_signal(int fd, bool in, bool out, bool hup)
{
	if (fd < 0 || !async_is_on(fd))
		return;
	int sig = (int)async_getsig(fd);
	struct siginfo32 info;
	if (sig > 0) {
		uint32_t band = 0;
		if (in) band |= 0x001 | 0x040;			/* POLLIN | POLLRDNORM */
		if (out) band |= 0x004 | 0x100 | 0x200;		/* POLLOUT | POLLWRNORM | POLLWRBAND */
		if (hup) band |= 0x010;				/* POLLHUP */
		sig_init_info(&info, sig, in ? 1 : out ? 2 : 6);	/* POLL_IN, POLL_OUT, POLL_HUP */
		info.f[0] = band;
		info.f[1] = (uint32_t)fd;
	} else
		sig_init_info(&info, 29 /* SIGIO */, 0x80 /* SI_KERNEL */);
	sig_send_process(&info, NULL);
}

static void note(struct wsock *k)
{
	WSANETWORKEVENTS ne;
	if (WSAEnumNetworkEvents(k->s, k->ev, &ne))
		return;
	long e = ne.lNetworkEvents;
	if (!e)
		return;
	/* a thread waiting for this socket goes on now, not at its next look
	   (a millisecond on): RISC3D's waits are a round trip each */
	struct gthread *w = k->waiter;
	if (w)
		host_wake_thread(w);
	win_ready_changed();	/* (and any poll or epoll_wait) */
	if (e & FD_CONNECT) {
		k->conn_err = ne.iErrorCode[FD_CONNECT_BIT];
		k->connecting = false;
	}
	bool in = (e & (FD_READ | FD_ACCEPT | FD_OOB | FD_CLOSE)) != 0;
	bool out = (e & (FD_WRITE | FD_CONNECT)) != 0;
	bool hup = (e & FD_CLOSE) != 0 || ((e & FD_CONNECT) && k->conn_err);
	if (opt.strace)
		rw_log("socket %d: events %lx (signal %d)", k->afd, e, k->afd >= 0 ? (int)async_getsig(k->afd) : 0);
	if (in)
		async_signal(k->afd, true, false, hup);
	if (out)
		async_signal(k->afd, false, true, hup && !in);
}

static void *watcher(void *arg)
{
	(void)arg;
	for (;;) {
		HANDLE h[MAXIMUM_WAIT_OBJECTS];
		struct wsock *ks[MAXIMUM_WAIT_OBJECTS];
		int n = 0;
		h[n++] = changed;
		AcquireSRWLockExclusive(&lock);
		for (struct wsock **pp = &socks; *pp;) {
			struct wsock *k = *pp;
			if (k->dead) {
				*pp = k->next;
				WSACloseEvent(k->ev);
				free(k);
				continue;
			}
			if (n < MAXIMUM_WAIT_OBJECTS) {
				ks[n] = k;
				h[n++] = k->ev;
			}
			pp = &k->next;
		}
		ReleaseSRWLockExclusive(&lock);
		DWORD w = WaitForMultipleObjects((DWORD)n, h, FALSE, 250);
		if (w == WAIT_OBJECT_0 || w == WAIT_TIMEOUT || w >= WAIT_OBJECT_0 + (DWORD)n)
			continue;
		/* any of them may be set: look at each (WSAEnumNetworkEvents resets) */
		AcquireSRWLockShared(&lock);
		for (int i = 1; i < n; i++)
			if (!ks[i]->dead && WaitForSingleObject(ks[i]->ev, 0) == WAIT_OBJECT_0)
				note(ks[i]);
		ReleaseSRWLockShared(&lock);
	}
	return NULL;
}

void net_init(void)
{
	static bool done;
	if (done)
		return;
	done = true;
	WSADATA wd;
	if (WSAStartup(MAKEWORD(2, 2), &wd))
		rw_log("net: no Winsock (%d)", WSAGetLastError());
	changed = CreateEventW(NULL, FALSE, FALSE, NULL);
}

static bool add(struct wsock *k)
{
	if (WSAEventSelect(k->s, k->ev, FD_READ | FD_WRITE | FD_OOB | FD_ACCEPT | FD_CONNECT | FD_CLOSE))
		return false;
	AcquireSRWLockExclusive(&lock);
	k->next = socks;
	socks = k;
	if (!watcher_up) {
		pthread_t th;
		pthread_create(&th, NULL, watcher, NULL);
		pthread_detach(th);
		watcher_up = true;
	}
	ReleaseSRWLockExclusive(&lock);
	SetEvent(changed);
	return true;
}

static struct wsock *wrap(SOCKET s, int type)
{
	struct wsock *k = calloc(1, sizeof *k);
	k->s = s;
	k->type = type;
	k->afd = -1;
	k->ev = WSACreateEvent();
	if (!add(k)) {
		WSACloseEvent(k->ev);
		free(k);
		return NULL;
	}
	return k;
}

void net_close(void *sk)
{
	struct wsock *k = sk;
	closesocket(k->s);
	if (k->r3d_sec)
		CloseHandle(k->r3d_sec);
	AcquireSRWLockExclusive(&lock);
	k->dead = true;
	ReleaseSRWLockExclusive(&lock);
	SetEvent(changed);
}

void net_set_async(void *sk, int fd) { ((struct wsock *)sk)->afd = fd; }

/* ---- readiness and waiting ---- */

uint32_t net_ready(void *sk, uint32_t want)
{
	struct wsock *k = sk;
	uint32_t r = 0;
	if (k->connecting)
		return 0;
	if (k->conn_err)
		return L_POLLERR | L_POLLOUT | L_POLLHUP;
	WSAPOLLFD p = { .fd = k->s, .events = POLLRDNORM | POLLWRNORM };
	if (WSAPoll(&p, 1, 0) > 0) {
		if (p.revents & (POLLRDNORM | POLLRDBAND))
			r |= L_POLLIN;
		if (p.revents & POLLWRNORM)
			r |= L_POLLOUT;
		if (p.revents & POLLERR)
			r |= L_POLLERR;
		if (p.revents & POLLHUP)
			r |= L_POLLHUP | L_POLLIN;
	}
	return r & (want | L_POLLERR | L_POLLHUP);
}

struct waitarg {
	struct wsock *k;
	uint32_t want;
};
static int64_t ready_fn(void *arg)
{
	struct waitarg *w = arg;
	return net_ready(w->k, w->want) != 0;
}

/* a call found no data or no room: -EAGAIN for a non-blocking one, else
   wait (a guest signal: -EINTR; the timeout: -EAGAIN), 0 to try again */
static int64_t block(struct gthread *t, struct wsock *k, bool nb, uint32_t want, uint32_t timeo)
{
	if (nb)
		return -EAGAIN;
	struct waitarg w = { k, want };
	uint64_t dl = timeo ? win_clock_ns(1) + (uint64_t)timeo * 1000000ull : 0;
	k->waiter = t;
	int64_t r = win_wait_for(t, dl, ready_fn, &w);
	k->waiter = NULL;
	if (r < 0)
		return r;
	return r ? 0 : -EAGAIN;
}

/* ---- addresses: Linux's sockaddr (a 16-bit family first) and Windows's ---- */

static int64_t sa_in(gaddr g, uint32_t len, struct sockaddr_storage *h, int *hlen)
{
	uint8_t b[sizeof(struct sockaddr_storage)];
	if (len > sizeof b || len < 2 || !mem_ok(g, len, false))
		return -EINVAL;
	mem_copy_in(b, g, len);
	uint16_t fam;
	memcpy(&fam, b, 2);
	memset(h, 0, sizeof *h);
	if (fam == L_AF_INET && len >= 8) {
		struct sockaddr_in *in = (struct sockaddr_in *)h;
		in->sin_family = AF_INET;
		memcpy(&in->sin_port, b + 2, 2);
		memcpy(&in->sin_addr, b + 4, 4);
		*hlen = sizeof *in;
	} else if (fam == L_AF_INET6 && len >= 24) {
		struct sockaddr_in6 *in = (struct sockaddr_in6 *)h;
		in->sin6_family = AF_INET6;
		memcpy(&in->sin6_port, b + 2, 2);
		memcpy(&in->sin6_flowinfo, b + 4, 4);
		memcpy(&in->sin6_addr, b + 8, 16);
		if (len >= 28)
			memcpy(&in->sin6_scope_id, b + 24, 4);
		*hlen = sizeof *in;
	} else if (fam == 0) {	/* AF_UNSPEC: a datagram socket's connect undone */
		h->ss_family = AF_UNSPEC;
		*hlen = sizeof(struct sockaddr);
	} else
		return -EAFNOSUPPORT;
	return 0;
}

/* An AF_UNIX address: only RISC3D's abstract names, connected to its
   player's socket files (win/risc3d.c); nothing else listens */
static int64_t unix_addr(struct wsock *k, uint32_t nr, gaddr g, uint32_t len, struct sockaddr_storage *h, int *hlen)
{
	char b[110];
	if (nr == ARM_NR_bind)
		return -EADDRNOTAVAIL;
	if (len < 3 || len > sizeof b || !mem_ok(g, len, false))
		return -EINVAL;
	mem_copy_in(b, g, len);
	if (b[2])
		return -ENOENT;		/* a socket file: none */
	bool ctx = false;
	int64_t e = risc3d_win_connect(b + 3, len - 3, (struct sockaddr_un *)h, &ctx);
	if (e)
		return e;
	*hlen = sizeof(struct sockaddr_un);
	k->r3d_head = ctx;
	k->r3d_got = 0;
	return 0;
}

static void sa_out(const struct sockaddr_storage *h, gaddr g, gaddr glen)
{
	uint32_t room;
	if (!g || !glen || !mem_ok(glen, 4, true))
		return;
	mem_copy_in(&room, glen, 4);
	uint8_t b[28] = { 0 };
	uint32_t n = 2;
	uint16_t fam = 0;
	if (h->ss_family == AF_INET) {
		const struct sockaddr_in *in = (const struct sockaddr_in *)h;
		fam = L_AF_INET;
		memcpy(b + 2, &in->sin_port, 2);
		memcpy(b + 4, &in->sin_addr, 4);
		n = 16;
	} else if (h->ss_family == AF_INET6) {
		const struct sockaddr_in6 *in = (const struct sockaddr_in6 *)h;
		fam = L_AF_INET6;
		memcpy(b + 2, &in->sin6_port, 2);
		memcpy(b + 4, &in->sin6_flowinfo, 4);
		memcpy(b + 8, &in->sin6_addr, 16);
		memcpy(b + 24, &in->sin6_scope_id, 4);
		n = 28;
	}
	memcpy(b, &fam, 2);
	uint32_t k = n < room ? n : room;
	if (k && mem_ok(g, k, true))
		mem_copy_out(g, b, k);
	mem_copy_out(glen, &n, 4);
}

/* ---- socket options ---- */

/* Linux's level and name as Windows's; false: not known (*fake: accepted
   and ignored, as Windows has nothing like it) */
static bool opt_in(int *level, int *name, bool *fake)
{
	*fake = false;
	switch (*level) {
	case L_SOL_SOCKET:
		*level = SOL_SOCKET;
		switch (*name) {
		case 2: *fake = true; return true;	/* SO_REUSEADDR: Windows's means something else */
		case 3: *name = SO_TYPE; return true;
		case 4: *name = SO_ERROR; return true;
		case 5: *name = SO_DONTROUTE; return true;
		case 6: *name = SO_BROADCAST; return true;
		case 7: *name = SO_SNDBUF; return true;
		case 8: *name = SO_RCVBUF; return true;
		case 9: *name = SO_KEEPALIVE; return true;
		case 10: *name = SO_OOBINLINE; return true;
		case 13: *name = SO_LINGER; return true;
		case 15: *fake = true; return true;	/* SO_REUSEPORT */
		case 20: *name = SO_RCVTIMEO; return true;	/* kept here: see setsockopt */
		case 21: *name = SO_SNDTIMEO; return true;
		case 30: *name = SO_ACCEPTCONN; return true;
		default: return false;
		}
	case IPPROTO_TCP:
		switch (*name) {
		case 1: *name = TCP_NODELAY; return true;
		case 4: *name = TCP_KEEPIDLE; return true;
		case 5: *name = TCP_KEEPINTVL; return true;
		case 6: *name = TCP_KEEPCNT; return true;
		default: *fake = true; return true;
		}
	case IPPROTO_IP:
		switch (*name) {
		case 1: *name = IP_TOS; return true;
		case 2: *name = IP_TTL; return true;
		case 32: *name = IP_MULTICAST_IF; return true;
		case 33: *name = IP_MULTICAST_TTL; return true;
		case 34: *name = IP_MULTICAST_LOOP; return true;
		case 35: *name = IP_ADD_MEMBERSHIP; return true;
		case 36: *name = IP_DROP_MEMBERSHIP; return true;
		default: *fake = true; return true;
		}
	case IPPROTO_IPV6:
		switch (*name) {
		case 26: *name = IPV6_V6ONLY; return true;
		case 16: *name = IPV6_UNICAST_HOPS; return true;
		default: *fake = true; return true;
		}
	default:
		return false;
	}
}

static int64_t do_setsockopt(struct wsock *k, int level, int name, gaddr v, uint32_t len)
{
	bool fake;
	int lname = name;
	if (!opt_in(&level, &name, &fake))
		return -ENOPROTOOPT;
	uint8_t b[64];
	if (len > sizeof b || !mem_ok(v, len, false))
		return -EFAULT;
	mem_copy_in(b, v, len);
	if (fake) {
		if (level == SOL_SOCKET && lname == 2 && len >= 4)
			memcpy(&k->reuseaddr, b, 4);
		return 0;
	}
	if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
		/* a 32-bit struct timeval: RoWin times blocking calls itself */
		uint32_t tv[2] = { 0, 0 };
		memcpy(tv, b, len < 8 ? len : 8);
		uint32_t ms = tv[0] * 1000u + tv[1] / 1000u;
		*(name == SO_RCVTIMEO ? &k->rcvtimeo : &k->sndtimeo) = ms;
		return 0;
	}
	if (level == SOL_SOCKET && name == SO_LINGER && len >= 8) {
		int32_t l[2];
		memcpy(l, b, 8);
		struct linger wl = { (u_short)(l[0] != 0), (u_short)l[1] };
		return setsockopt(k->s, level, name, (const char *)&wl, sizeof wl) ? fail() : 0;
	}
	if (level == IPPROTO_IP && (name == IP_MULTICAST_TTL || name == IP_MULTICAST_LOOP || name == IP_TOS || name == IP_TTL) &&
	    len == 1) {
		DWORD d = b[0];	/* Linux takes a byte or an int; Windows an int */
		return setsockopt(k->s, level, name, (const char *)&d, sizeof d) ? fail() : 0;
	}
	return setsockopt(k->s, level, name, (const char *)b, (int)len) ? fail() : 0;
}

static int64_t do_getsockopt(struct wsock *k, int level, int name, gaddr v, gaddr vlen)
{
	bool fake;
	int lname = name;
	uint32_t len;
	if (!mem_ok(vlen, 4, true))
		return -EFAULT;
	mem_copy_in(&len, vlen, 4);
	if (!opt_in(&level, &name, &fake))
		return -ENOPROTOOPT;
	int32_t out[2] = { 0, 0 };
	uint32_t n = 4;
	if (fake) {
		if (level != SOL_SOCKET)
			return -ENOPROTOOPT;
		out[0] = lname == 2 ? k->reuseaddr : 0;
	} else if (level == SOL_SOCKET && name == SO_ERROR) {
		/* a connect's result is in its FD_CONNECT; then the socket's own */
		int e = k->conn_err;
		k->conn_err = 0;
		if (!e) {
			int sz = sizeof e;
			getsockopt(k->s, SOL_SOCKET, SO_ERROR, (char *)&e, &sz);
		}
		out[0] = e ? wsa_errno(e) : 0;
		if (out[0] == EAGAIN)
			out[0] = 0;
	} else if (level == SOL_SOCKET && name == SO_TYPE)
		out[0] = k->type;
	else if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
		uint32_t ms = name == SO_RCVTIMEO ? k->rcvtimeo : k->sndtimeo;
		out[0] = (int32_t)(ms / 1000);
		out[1] = (int32_t)(ms % 1000 * 1000);
		n = 8;
	} else if (level == SOL_SOCKET && name == SO_LINGER) {
		struct linger wl;
		int sz = sizeof wl;
		if (getsockopt(k->s, level, name, (char *)&wl, &sz))
			return fail();
		out[0] = wl.l_onoff;
		out[1] = wl.l_linger;
		n = 8;
	} else {
		DWORD d = 0;
		int sz = sizeof d;
		if (getsockopt(k->s, level, name, (char *)&d, &sz))
			return fail();
		out[0] = (int32_t)d;
		if (level == SOL_SOCKET && name == SO_ACCEPTCONN)
			out[0] = k->listening;
	}
	if (n > len)
		n = len;
	if (n && !mem_ok(v, n, true))
		return -EFAULT;
	mem_copy_out(v, out, n);
	mem_copy_out(vlen, &n, 4);
	return 0;
}

/* ---- data ---- */

struct gvec {
	uint8_t *p;
	size_t len;
	uint32_t niov;
	uint32_t iov[64][2];
};

static bool vec_get(struct gvec *v, gaddr iov, uint32_t niov, bool gather)
{
	if (niov > 64 || (niov && !mem_ok(iov, niov * 8, false)))
		return false;
	v->niov = niov;
	v->len = 0;
	if (niov)
		mem_copy_in(v->iov, iov, niov * 8);
	for (uint32_t i = 0; i < niov; i++) {
		if (v->iov[i][1] && !mem_ok(v->iov[i][0], v->iov[i][1], !gather))
			return false;
		v->len += v->iov[i][1];
	}
	v->p = malloc(v->len ? v->len : 1);
	if (gather)
		for (size_t at = 0, i = 0; i < niov; at += v->iov[i][1], i++)
			if (v->iov[i][1])
				mem_copy_in(v->p + at, v->iov[i][0], v->iov[i][1]);
	return true;
}

static void vec_scatter(struct gvec *v, size_t n)
{
	for (size_t at = 0, i = 0; i < v->niov && at < n; i++) {
		size_t k = v->iov[i][1] < n - at ? v->iov[i][1] : n - at;
		if (k)
			mem_copy_out(v->iov[i][0], v->p + at, (uint32_t)k);
		at += k;
	}
}

static int64_t epipe(struct gthread *t, int64_t r, uint32_t flags)
{
	if (r == -EPIPE && !(flags & L_MSG_NOSIGNAL)) {
		struct siginfo32 info;
		sig_init_info(&info, 13 /* SIGPIPE */, 0 /* SI_USER */);
		threads_lock_list();
		sig_send_thread(t, &info, NULL);
		threads_unlock_list();
	}
	return r;
}

/* ---- ping sockets ---- */

static SOCKET icmp_out = INVALID_SOCKET;	/* sends replies to the inboxes */
static struct sockaddr_in icmp_out_addr;
static SRWLOCK icmp_lock = SRWLOCK_INIT;

struct echo {
	struct sockaddr_in to, inbox;
	uint16_t id, seq;
	size_t len;
	uint8_t data[];
};

static uint16_t icmp_sum(const uint8_t *p, size_t n)
{
	uint32_t s = 0;
	for (size_t i = 0; i + 1 < n; i += 2)
		s += (uint32_t)(p[i] << 8 | p[i + 1]);
	if (n & 1)
		s += (uint32_t)(p[n - 1] << 8);
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

static void *echo_thread(void *arg)
{
	struct echo *e = arg;
	HANDLE h = IcmpCreateFile();
	if (h != INVALID_HANDLE_VALUE) {
		DWORD room = (DWORD)(sizeof(ICMP_ECHO_REPLY) + e->len + 8 + 64);
		uint8_t *rb = malloc(room);
		DWORD n = IcmpSendEcho2(h, NULL, NULL, NULL, e->to.sin_addr.s_addr, e->data, (WORD)e->len, NULL, rb, room,
					4000);
		ICMP_ECHO_REPLY *r = (ICMP_ECHO_REPLY *)rb;
		if (n > 0 && r->Status == IP_SUCCESS) {
			/* the inbox's datagram: the address that answered, then
			   the echo reply as Linux gives it */
			size_t dl = r->DataSize <= e->len + 64 ? r->DataSize : 0;
			uint8_t *m = malloc(4 + 8 + dl);
			memcpy(m, &r->Address, 4);
			uint8_t *c = m + 4;
			c[0] = 0, c[1] = 0, c[2] = 0, c[3] = 0;
			c[4] = (uint8_t)(e->id >> 8), c[5] = (uint8_t)e->id;
			c[6] = (uint8_t)(e->seq >> 8), c[7] = (uint8_t)e->seq;
			if (dl)
				memcpy(c + 8, r->Data, dl);
			uint16_t sum = icmp_sum(c, 8 + dl);
			c[2] = (uint8_t)(sum >> 8), c[3] = (uint8_t)sum;
			sendto(icmp_out, (const char *)m, (int)(4 + 8 + dl), 0, (const struct sockaddr *)&e->inbox, sizeof e->inbox);
			free(m);
		}
		free(rb);
		IcmpCloseHandle(h);
	}
	free(e);
	return NULL;
}

static SOCKET icmp_inbox(struct sockaddr_in *addr)
{
	AcquireSRWLockExclusive(&icmp_lock);
	if (icmp_out == INVALID_SOCKET) {
		icmp_out = socket(AF_INET, SOCK_DGRAM, 0);
		struct sockaddr_in a = { .sin_family = AF_INET };
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		int al = sizeof a;
		if (icmp_out != INVALID_SOCKET && (bind(icmp_out, (struct sockaddr *)&a, sizeof a) ||
						    getsockname(icmp_out, (struct sockaddr *)&icmp_out_addr, &al))) {
			closesocket(icmp_out);
			icmp_out = INVALID_SOCKET;
		}
	}
	bool ok = icmp_out != INVALID_SOCKET;
	ReleaseSRWLockExclusive(&icmp_lock);
	if (!ok)
		return INVALID_SOCKET;
	SOCKET s = WSASocketW(AF_INET, SOCK_DGRAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	if (s == INVALID_SOCKET)
		return s;
	struct sockaddr_in a = { .sin_family = AF_INET };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int al = sizeof *addr;
	if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)addr, &al)) {
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

/* a message sent on a ping socket: an echo request goes out on a thread;
   anything else is taken and dropped */
static int64_t icmp_send(struct wsock *k, const uint8_t *p, size_t n, const struct sockaddr_storage *to)
{
	const struct sockaddr_in *d = to ? (const struct sockaddr_in *)to : k->icmp_to.sin_family ? &k->icmp_to : NULL;
	if (!d)
		return -EDESTADDRREQ;
	if (d->sin_family != AF_INET)
		return -EAFNOSUPPORT;
	if (n < 8)
		return -EINVAL;
	if (p[0] != 8 || n - 8 > 65500)
		return (int64_t)n;
	struct echo *e = malloc(sizeof *e + n - 8);
	e->to = *d;
	e->inbox = k->icmp_inbox;
	e->id = (uint16_t)(p[4] << 8 | p[5]);
	e->seq = (uint16_t)(p[6] << 8 | p[7]);
	e->len = n - 8;
	memcpy(e->data, p + 8, n - 8);
	pthread_t th;
	if (pthread_create(&th, NULL, echo_thread, e)) {
		free(e);
		return -ENOBUFS;
	}
	pthread_detach(th);
	return (int64_t)n;
}

/* ShareFS while another RoWin has its ports (sharefs.h) */
static bool sharefs_drop(const struct sockaddr_storage *to)
{
	return sharefs_unplugged && to && to->ss_family == AF_INET &&
	       sharefs_port(ntohs(((const struct sockaddr_in *)to)->sin_port));
}

static int64_t bind_guest(struct wsock *k, const struct sockaddr_storage *sa, int sl)
{
	if (!bind(k->s, (const struct sockaddr *)sa, sl))
		return 0;
	int e = WSAGetLastError();
	if (e != WSAEADDRINUSE || k->type != SOCK_DGRAM || sa->ss_family != AF_INET ||
	    !sharefs_port(ntohs(((const struct sockaddr_in *)sa)->sin_port)))
		return -wsa_errno(e);
	struct sockaddr_in lo = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (bind(k->s, (struct sockaddr *)&lo, sizeof lo))
		return -wsa_errno(e);
	if (!atomic_exchange(&sharefs_unplugged, true))
		fprintf(stderr, "runway: ShareFS: another program (another RoWin?) has its ports, so this one sees no shared discs\n");
	return 0;
}

static int64_t send_buf(struct gthread *t, struct wsock *k, const uint8_t *p, size_t n, uint32_t flags,
			const struct sockaddr_storage *to, int tolen, bool nb)
{
	if (k->icmp)
		return icmp_send(k, p, n, to);
	if (sharefs_drop(to))
		return (int64_t)n;
	nb = nb || (flags & L_MSG_DONTWAIT);
	int wf = (flags & L_MSG_OOB) ? MSG_OOB : 0;
	size_t done = 0;
	for (;;) {
		int r = to ? sendto(k->s, (const char *)p + done, (int)(n - done), wf, (const struct sockaddr *)to, tolen)
			   : send(k->s, (const char *)p + done, (int)(n - done), wf);
		if (r >= 0) {
			done += (size_t)r;
			if (done >= n || k->type != SOCK_STREAM || nb)
				return (int64_t)done;
			continue;
		}
		int e = WSAGetLastError();
		/* a stream socket still connecting: Linux says EAGAIN (or waits) */
		if (e == WSAEWOULDBLOCK || (e == WSAENOTCONN && k->connecting)) {
			int64_t b = block(t, k, nb, L_POLLOUT, k->sndtimeo);
			if (b < 0)
				return done ? (int64_t)done : b;
			continue;
		}
		return done ? (int64_t)done : epipe(t, -wsa_errno(e), flags);
	}
}

/* RISC3D: the header ahead of the player's first message on a context's
   connection (apps/rowin/risc3d/compat/win_compat.h's struct r3dw_head:
   "R3DW", the area's length, its section's handle here): 1 once read, 0
   at the end of the connection, or -errno */
static int64_t r3d_header(struct gthread *t, struct wsock *k, bool nb)
{
	while (k->r3d_got < 16) {
		int r = recv(k->s, (char *)k->r3d_buf + k->r3d_got, 16 - k->r3d_got, 0);
		if (r > 0) {
			k->r3d_got += (uint8_t)r;
			continue;
		}
		if (r == 0)
			return 0;
		int e = WSAGetLastError();
		if (e != WSAEWOULDBLOCK)
			return -wsa_errno(e);
		int64_t b = block(t, k, nb, L_POLLIN, k->rcvtimeo);
		if (b < 0)
			return b;
	}
	uint32_t magic, size;
	uint64_t sec;
	memcpy(&magic, k->r3d_buf, 4);
	memcpy(&size, k->r3d_buf + 4, 4);
	memcpy(&sec, k->r3d_buf + 8, 8);
	k->r3d_head = false;
	if (magic != 0x57443352u) {
		rw_log("3d: the player's first message had no header");
		return -EIO;
	}
	k->r3d_sec = (HANDLE)(uintptr_t)sec;
	k->r3d_size = size;
	return 1;
}

static int64_t recv_buf(struct gthread *t, struct wsock *k, uint8_t *p, size_t n, uint32_t flags,
			struct sockaddr_storage *from, int *fromlen, bool nb, uint32_t *mflags)
{
	nb = nb || (flags & L_MSG_DONTWAIT);
	if (k->r3d_head) {
		int64_t h = r3d_header(t, k, nb);
		if (h <= 0) {
			*mflags = 0;
			return h;
		}
	}
	int wf = 0;
	if (flags & L_MSG_PEEK) wf |= MSG_PEEK;
	if (flags & L_MSG_OOB) wf |= MSG_OOB;
	size_t done = 0;
	*mflags = 0;
	if (k->icmp) {
		/* from the inbox: the answering address, then the message */
		uint8_t *tmp = malloc(n + 4 + 64);
		for (;;) {
			struct sockaddr_in src;
			int sl = sizeof src;
			int r = recvfrom(k->s, (char *)tmp, (int)(n + 4 + 64), wf, (struct sockaddr *)&src, &sl);
			if (r >= 0) {
				/* only the replies sent here (not a stray datagram) */
				if (r < 4 || src.sin_addr.s_addr != icmp_out_addr.sin_addr.s_addr ||
				    src.sin_port != icmp_out_addr.sin_port) {
					if (wf & MSG_PEEK)
						recvfrom(k->s, (char *)tmp, 1, 0, NULL, NULL);
					continue;
				}
				size_t m = (size_t)r - 4;
				if (m > n) {
					m = n;
					*mflags |= L_MSG_TRUNC;
				}
				memcpy(p, tmp + 4, m);
				if (from) {
					struct sockaddr_in *f = (struct sockaddr_in *)from;
					memset(f, 0, sizeof *f);
					f->sin_family = AF_INET;
					memcpy(&f->sin_addr, tmp, 4);
					if (fromlen)
						*fromlen = sizeof *f;
				}
				free(tmp);
				return (int64_t)m;
			}
			int e = WSAGetLastError();
			if (e == WSAEWOULDBLOCK || e == WSAEMSGSIZE) {
				if (e == WSAEMSGSIZE)
					continue;
				int64_t b = block(t, k, nb, L_POLLIN, k->rcvtimeo);
				if (b < 0) {
					free(tmp);
					return b;
				}
				continue;
			}
			free(tmp);
			return -wsa_errno(e);
		}
	}
	for (;;) {
		int fl = fromlen ? *fromlen : 0;
		int r = from ? recvfrom(k->s, (char *)p + done, (int)(n - done), wf, (struct sockaddr *)from, &fl)
			     : recv(k->s, (char *)p + done, (int)(n - done), wf);
		if (r >= 0) {
			if (fromlen)
				*fromlen = fl;
			done += (size_t)r;
			if (r == 0 || done >= n || !(flags & L_MSG_WAITALL) || k->type != SOCK_STREAM)
				return (int64_t)done;
			continue;
		}
		int e = WSAGetLastError();
		if (e == WSAEMSGSIZE) {	/* a datagram cut short: Linux gives what fitted */
			*mflags |= L_MSG_TRUNC;
			return (int64_t)n;
		}
		if (e == WSAEWOULDBLOCK || (e == WSAENOTCONN && k->connecting)) {
			if (done)
				return (int64_t)done;
			int64_t b = block(t, k, nb, L_POLLIN, k->rcvtimeo);
			if (b < 0)
				return b;
			continue;
		}
		if (e == WSAESHUTDOWN)
			return (int64_t)done;	/* read after shutdown: end of file */
		return done ? (int64_t)done : -wsa_errno(e);
	}
}

static int64_t do_sendmsg(struct gthread *t, struct wsock *k, gaddr gm, uint32_t flags, bool nb)
{
	uint32_t m[7];
	if (!mem_ok(gm, 28, false))
		return -EFAULT;
	mem_copy_in(m, gm, 28);
	struct sockaddr_storage to;
	int tl = 0;
	if (m[0] && m[1]) {
		int64_t e = sa_in(m[0], m[1], &to, &tl);
		if (e)
			return e;
	}
	struct gvec v;
	if (!vec_get(&v, m[2], m[3], true))
		return -EFAULT;
	int64_t r = send_buf(t, k, v.p, v.len, flags, tl ? &to : NULL, tl, nb);
	free(v.p);
	return r;
}

static int64_t do_recvmsg(struct gthread *t, struct wsock *k, gaddr gm, uint32_t flags, bool nb)
{
	uint32_t m[7];
	if (!mem_ok(gm, 28, true))
		return -EFAULT;
	mem_copy_in(m, gm, 28);
	struct gvec v;
	if (!vec_get(&v, m[2], m[3], false))
		return -EFAULT;
	struct sockaddr_storage from;
	int fl = sizeof from;
	uint32_t mf;
	bool want_from = m[0] && k->type != SOCK_STREAM;
	int64_t r = recv_buf(t, k, v.p, v.len, flags, want_from ? &from : NULL, want_from ? &fl : NULL, nb, &mf);
	if (r > 0)
		vec_scatter(&v, (size_t)r);
	free(v.p);
	if (r >= 0) {
		if (m[0]) {
			if (want_from)
				sa_out(&from, m[0], gm + 4);
			else {
				uint32_t z = 0;
				mem_copy_out(gm + 4, &z, 4);
			}
		}
		uint32_t z = 0;
		/* RISC3D's shared area, as a memfd (SCM_RIGHTS), with the
		   player's first message */
		if (k->r3d_sec) {
			bool room = m[4] && m[5] >= 16 && mem_ok(m[4], 16, true);
			int fd = room ? win_memfd_adopt(k->r3d_sec, k->r3d_size, (flags & 0x40000000) != 0) : -1;
			if (!room)
				CloseHandle(k->r3d_sec);
			k->r3d_sec = NULL;
			if (fd >= 0) {
				uint32_t c[4] = { 16, L_SOL_SOCKET, 1 /* SCM_RIGHTS */, (uint32_t)fd };
				mem_copy_out(m[4], c, 16);
				z = 16;
			}
		}
		mem_copy_out(gm + 20, &z, 4);	/* the control messages' length */
		mem_copy_out(gm + 24, &mf, 4);
	}
	return r;
}

/* ---- the calls ---- */

int64_t net_socket(uint32_t af, uint32_t type, uint32_t proto)
{
	net_init();
	int waf = af == L_AF_INET ? AF_INET : af == L_AF_INET6 ? AF_INET6 : -1;
	int wt = (int)(type & 0xf);
	/* AF_UNIX: stream sockets, as Windows has them, for RISC3D's player
	   (win/risc3d.c) */
	if (af == L_AF_UNIX && wt == SOCK_STREAM)
		waf = AF_UNIX, proto = 0;
	if (waf < 0)
		return -EAFNOSUPPORT;
	if (wt != SOCK_STREAM && wt != SOCK_DGRAM)
		return wt == SOCK_RAW ? -EPERM : -EPROTONOSUPPORT;
	if (waf == AF_INET && wt == SOCK_DGRAM && proto == 1) {	/* a ping socket */
		struct sockaddr_in in;
		SOCKET s = icmp_inbox(&in);
		if (s == INVALID_SOCKET)
			return fail();
		struct wsock *k = wrap(s, SOCK_DGRAM);
		if (!k) {
			closesocket(s);
			return -ENOBUFS;
		}
		k->icmp = true;
		k->icmp_inbox = in;
		int fd = win_fd_new_sock(k, (type & 02000000) != 0, (type & L_O_NONBLOCK) != 0);
		if (fd < 0)
			net_close(k);
		return fd;
	}
	SOCKET s = WSASocketW(waf, wt, (int)proto, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	if (s == INVALID_SOCKET)
		return fail();
	if (wt == SOCK_DGRAM) {
		/* Linux ignores ICMP port unreachable on UDP; Windows would fail the next recv */
		BOOL off = FALSE;
		DWORD got;
		WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
	}
	struct wsock *k = wrap(s, wt);
	if (!k) {
		closesocket(s);
		return -ENOBUFS;
	}
	int fd = win_fd_new_sock(k, (type & 02000000) != 0, (type & L_O_NONBLOCK) != 0);
	if (fd < 0)
		net_close(k);
	return fd;
}

int64_t net_call(struct gthread *t, uint32_t nr, const uint32_t *a, void *sk, uint32_t oflags)
{
	struct wsock *k = sk;
	bool nb = (oflags & L_O_NONBLOCK) != 0;
	switch (nr) {
	case ARM_NR_bind:
	case ARM_NR_connect: {
		struct sockaddr_storage sa;
		int sl;
		uint16_t fam = 0;
		if (a[2] >= 2 && mem_ok(a[1], 2, false))
			mem_copy_in(&fam, a[1], 2);
		int64_t e = fam == L_AF_UNIX ? unix_addr(k, nr, a[1], a[2], &sa, &sl) : sa_in(a[1], a[2], &sa, &sl);
		if (e)
			return e;
		if (k->icmp) {	/* a ping socket: bound to its inbox already */
			if (nr == ARM_NR_connect) {
				if (sa.ss_family != AF_INET)
					return -EAFNOSUPPORT;
				k->icmp_to = *(struct sockaddr_in *)&sa;
			}
			return 0;
		}
		if (nr == ARM_NR_bind)
			return bind_guest(k, &sa, sl);
		if (k->connecting)
			return -EALREADY;
		if (fam == L_AF_UNIX) {
			/* to a socket file that's listening: done at once, as
			   on Linux (not EINTR from a wait for FD_CONNECT, which
			   Linux3D wouldn't try again); blocking for it */
			WSAEventSelect(k->s, NULL, 0);
			u_long nbio = 0;
			ioctlsocket(k->s, FIONBIO, &nbio);
			int cr = connect(k->s, (struct sockaddr *)&sa, sl);
			int we = cr ? WSAGetLastError() : 0;
			WSAEventSelect(k->s, k->ev, FD_READ | FD_WRITE | FD_OOB | FD_ACCEPT | FD_CONNECT | FD_CLOSE);
			return cr ? -wsa_errno(we) : 0;
		}
		k->conn_err = 0;
		k->connecting = k->type == SOCK_STREAM;
		if (!connect(k->s, (struct sockaddr *)&sa, sl)) {
			k->connecting = false;
			return 0;
		}
		int we = WSAGetLastError();
		if (we != WSAEWOULDBLOCK) {
			k->connecting = false;
			return -wsa_errno(we);
		}
		if (nb)
			return -EINPROGRESS;
		/* a blocking connect: until FD_CONNECT */
		while (k->connecting) {
			int64_t r = block(t, k, false, L_POLLOUT, 0);
			if (r == -EINTR)
				return r;
		}
		int ce = k->conn_err;
		k->conn_err = 0;
		return ce ? -wsa_errno(ce) : 0;
	}
	case ARM_NR_listen:
		if (listen(k->s, (int)a[1] > 0 ? (int)a[1] : SOMAXCONN))
			return fail();
		k->listening = true;
		return 0;
	case ARM_NR_accept:
	case ARM_NR_accept4: {
		for (;;) {
			struct sockaddr_storage sa;
			int sl = sizeof sa;
			SOCKET s = accept(k->s, (struct sockaddr *)&sa, &sl);
			if (s != INVALID_SOCKET) {
				/* it has the listening socket's events: its own instead */
				WSAEventSelect(s, NULL, 0);
				struct wsock *n = wrap(s, SOCK_STREAM);
				if (!n) {
					closesocket(s);
					return -ENOBUFS;
				}
				uint32_t fl = nr == ARM_NR_accept4 ? a[3] : 0;
				int fd = win_fd_new_sock(n, (fl & 02000000) != 0, (fl & L_O_NONBLOCK) != 0);
				if (fd < 0) {
					net_close(n);
					return fd;
				}
				if (a[1])
					sa_out(&sa, a[1], a[2]);
				return fd;
			}
			int we = WSAGetLastError();
			if (we != WSAEWOULDBLOCK)
				return -wsa_errno(we);
			int64_t b = block(t, k, nb, L_POLLIN, 0);
			if (b < 0)
				return b;
		}
	}
	case ARM_NR_getsockname:
	case ARM_NR_getpeername: {
		struct sockaddr_storage sa;
		int sl = sizeof sa;
		memset(&sa, 0, sizeof sa);
		if (k->icmp) {	/* a ping socket: 0.0.0.0, and where it's connected */
			if (nr == ARM_NR_getpeername && !k->icmp_to.sin_family)
				return -ENOTCONN;
			if (nr == ARM_NR_getpeername)
				memcpy(&sa, &k->icmp_to, sizeof k->icmp_to);
			else
				sa.ss_family = AF_INET;
			sa_out(&sa, a[1], a[2]);
			return 0;
		}
		int r = nr == ARM_NR_getsockname ? getsockname(k->s, (struct sockaddr *)&sa, &sl)
						 : getpeername(k->s, (struct sockaddr *)&sa, &sl);
		if (r) {
			int we = WSAGetLastError();
			/* Windows: an unbound socket has no name; Linux gives 0.0.0.0:0 */
			if (nr == ARM_NR_getsockname && we == WSAEINVAL)
				sa.ss_family = AF_INET;
			else
				return -wsa_errno(we);
		}
		sa_out(&sa, a[1], a[2]);
		return 0;
	}
	case ARM_NR_send:
	case ARM_NR_sendto:
	case ARM_NR_write: {
		uint32_t flags = nr == ARM_NR_write ? 0 : a[3];
		struct sockaddr_storage to;
		int tl = 0;
		if (nr == ARM_NR_sendto && a[4]) {
			int64_t e = sa_in(a[4], a[5], &to, &tl);
			if (e)
				return e;
		}
		if (a[2] && !mem_ok(a[1], a[2], false))
			return -EFAULT;
		uint8_t *p = malloc(a[2] ? a[2] : 1);
		mem_copy_in(p, a[1], a[2]);
		int64_t r = send_buf(t, k, p, a[2], flags, tl ? &to : NULL, tl, nb);
		free(p);
		return r;
	}
	case ARM_NR_recv:
	case ARM_NR_recvfrom:
	case ARM_NR_read: {
		uint32_t flags = nr == ARM_NR_read ? 0 : a[3];
		if (a[2] && !mem_ok(a[1], a[2], true))
			return -EFAULT;
		uint8_t *p = malloc(a[2] ? a[2] : 1);
		struct sockaddr_storage from;
		int fl = sizeof from;
		bool want = nr == ARM_NR_recvfrom && a[4];
		uint32_t mf;
		int64_t r = recv_buf(t, k, p, a[2], flags, want ? &from : NULL, want ? &fl : NULL, nb, &mf);
		if (r > 0)
			mem_copy_out(a[1], p, (uint32_t)r);
		free(p);
		if (r >= 0 && want)
			sa_out(&from, a[4], a[5]);
		return r;
	}
	case ARM_NR_writev:
	case ARM_NR_readv: {
		struct gvec v;
		bool w = nr == ARM_NR_writev;
		if (!vec_get(&v, a[1], a[2], w))
			return -EFAULT;
		uint32_t mf;
		int64_t r = w ? send_buf(t, k, v.p, v.len, 0, NULL, 0, nb) : recv_buf(t, k, v.p, v.len, 0, NULL, NULL, nb, &mf);
		if (!w && r > 0)
			vec_scatter(&v, (size_t)r);
		free(v.p);
		return r;
	}
	case ARM_NR_sendmsg: return do_sendmsg(t, k, a[1], a[2], nb);
	case ARM_NR_recvmsg: return do_recvmsg(t, k, a[1], a[2], nb);
	case ARM_NR_shutdown:
		return shutdown(k->s, (int)a[1]) ? fail() : 0;
	case ARM_NR_setsockopt: return do_setsockopt(k, (int)a[1], (int)a[2], a[3], a[4]);
	case ARM_NR_getsockopt: return do_getsockopt(k, (int)a[1], (int)a[2], a[3], a[4]);
	default:
		return -ENOTSUP;
	}
}

int net_fionread(void *sk)
{
	u_long n = 0;
	struct wsock *k = sk;
	ioctlsocket(k->s, FIONREAD, &n);
	if (k->icmp && n >= 4)	/* (the answering address ahead of each reply) */
		n -= 4;
	return (int)n;
}

/* ---- RISC OS's name servers ---- */

/* Inet$Resolvers (RISC OS makes RISC_OS_Inet_Resolvers a system variable at
   start), and ROOT/etc/resolv.conf and hosts for programs that read them,
   from Windows's settings */
static bool lan_interface(char *name, size_t size);
static char **env_add(char **envp, const char *name, const char *value)
{
	size_t n = 0, l = strlen(name);
	for (; envp[n]; n++)
		if (!strncmp(envp[n], name, l) && envp[n][l] == '=')
			return envp;	/* (already set: kept) */
	char **e = malloc((n + 2) * sizeof *e);
	char *v = malloc(l + strlen(value) + 2);
	memcpy(e, envp, n * sizeof *e);
	sprintf(v, "%s=%s", name, value);
	e[n] = v;
	e[n + 1] = NULL;
	return e;
}
char **net_env(char **envp, const char *root)
{
	net_init();
	/* Inet$EtherType, which RISC OS on Linux sets too: the interface
	   LanManFS takes its address from */
	char lan[32];
	if (lan_interface(lan, sizeof lan)) {
		envp = env_add(envp, "RISC_OS_Inet_EtherType", lan);
		rw_log("net: Inet$EtherType %s", lan);
	}
	char list[256] = "";
	ULONG len = 0;
	GetNetworkParams(NULL, &len);
	FIXED_INFO *fi = len ? malloc(len) : NULL;
	if (fi && GetNetworkParams(fi, &len) == NO_ERROR)
		for (IP_ADDR_STRING *a = &fi->DnsServerList; a; a = a->Next) {
			const char *ns = a->IpAddress.String;
			if (*ns && strcmp(ns, "0.0.0.0") && strlen(list) + strlen(ns) + 2 < sizeof list) {
				if (*list)
					strcat(list, " ");
				strcat(list, ns);
			}
		}
	free(fi);
	if (root && *root) {
		char p[1100];
		snprintf(p, sizeof p, "%s/etc", root);
		CreateDirectoryA(p, NULL);
		snprintf(p, sizeof p, "%s/etc/resolv.conf", root);
		FILE *f = fopen(p, "w");
		if (f) {
			char tmp[256];
			snprintf(tmp, sizeof tmp, "%s", list);
			for (char *ns = strtok(tmp, " "); ns; ns = strtok(NULL, " "))
				fprintf(f, "nameserver %s\n", ns);
			fclose(f);
		}
		snprintf(p, sizeof p, "%s/etc/hosts", root);
		char sys[MAX_PATH];
		UINT n = GetSystemDirectoryA(sys, sizeof sys);
		if (n && n < sizeof sys - 32) {
			strcat(sys, "\\drivers\\etc\\hosts");
			if (!CopyFileA(sys, p, FALSE)) {
				FILE *h = fopen(p, "w");
				if (h) {
					fputs("127.0.0.1 localhost\n::1 localhost\n", h);
					fclose(h);
				}
			}
		}
	}
	if (!*list)
		return envp;
	rw_log("net: name servers %s", list);
	return env_add(envp, "RISC_OS_Inet_Resolvers", list);
}

/* ---- the network's state for Configure (as RoMac's mac/net.m) ----
   RISC OS on Linux's network daemon rewrites /riscos/net/status every two
   seconds (key=value lines), which Configure's Linux network panel shows
   and !NetWatch follows. Windows runs the network here, so this writes the
   same file from what Windows says: the adapter it routes the Internet
   through (GetBestInterfaceEx), its address, mask, router, name servers,
   hardware address, DHCP lease and byte counts (GetAdaptersAddresses,
   GetIfEntry2), and for Wi-Fi the network's name, signal and frequency
   (WLAN API). Settings written to /riscos/net/config are left: Windows's
   own are used, as the message says. A Wi-Fi scan request gets an empty
   list. Interface names are Windows's ("Ethernet", "Wi-Fi"), spaces as _. */
#include <wlanapi.h>

static wchar_t net_dir[MAX_PATH];

static void net_put(const wchar_t *leaf, const char *text)
{
	wchar_t p[MAX_PATH], t[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\%ls", net_dir, leaf);
	_snwprintf(t, MAX_PATH, L"%ls\\.%ls", net_dir, leaf);
	HANDLE f = CreateFileW(t, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	DWORD put;
	WriteFile(f, text, (DWORD)strlen(text), &put, NULL);
	CloseHandle(f);
	if (!MoveFileExW(t, p, MOVEFILE_REPLACE_EXISTING))
		DeleteFileW(t);
}

static void ifname(const wchar_t *friendly, char *out, size_t n)
{
	WideCharToMultiByte(CP_UTF8, 0, friendly, -1, out, (int)n, NULL, NULL);
	for (char *c = out; *c; c++)
		if (*c == ' ')
			*c = '_';
}

/* the Wi-Fi connection on adapter guid: its name, signal (dBm, from
   Windows's 0-100 quality) and centre frequency (MHz) */
static void wifi_state(const GUID *guid, char *ssid, size_t sn, char *sig, size_t gn, char *freq, size_t fn)
{
	static HANDLE wl;
	DWORD ver;
	if (!wl && WlanOpenHandle(2, NULL, &ver, &wl) != ERROR_SUCCESS) {
		wl = NULL;
		return;
	}
	DWORD sz;
	WLAN_CONNECTION_ATTRIBUTES *c = NULL;
	if (WlanQueryInterface(wl, guid, wlan_intf_opcode_current_connection, NULL, &sz, (void **)&c, NULL) ==
	    ERROR_SUCCESS && c) {
		if (c->isState == wlan_interface_state_connected) {
			DOT11_SSID *s = &c->wlanAssociationAttributes.dot11Ssid;
			size_t l = s->uSSIDLength < sn - 1 ? s->uSSIDLength : sn - 1;
			memcpy(ssid, s->ucSSID, l);
			ssid[l] = 0;
			snprintf(sig, gn, "%ld", (long)c->wlanAssociationAttributes.wlanSignalQuality / 2 - 100);
		}
		WlanFreeMemory(c);
	}
	ULONG *ch = NULL;
	if (ssid[0] && WlanQueryInterface(wl, guid, wlan_intf_opcode_channel_number, NULL, &sz, (void **)&ch, NULL) ==
			       ERROR_SUCCESS && ch) {
		long n = (long)*ch, mhz = n == 14 ? 2484 : n <= 13 ? 2407 + 5 * n : 5000 + 5 * n;
		snprintf(freq, fn, "%ld", mhz);
		WlanFreeMemory(ch);
	}
}

static void net_status(void)
{
	char ifn[64] = "", type[16] = "", mac[32] = "00:00:00:00:00:00", addr[64] = "", mask[64] = "", gw[64] = "",
	     dns[256] = "", all[256] = "", ssid[100] = "", sig[16] = "", freq[16] = "", domain[256] = "";
	unsigned long long rx = 0, tx = 0;
	long lease = 0;
	bool up = false;
	/* the adapter Windows sends the Internet's traffic through */
	DWORD best = 0;
	struct sockaddr_in to = { .sin_family = AF_INET };
	to.sin_addr.s_addr = htonl(0x08080808);
	bool have_best = GetBestInterfaceEx((struct sockaddr *)&to, &best) == NO_ERROR;
	ULONG len = 32768;
	IP_ADAPTER_ADDRESSES *aa = malloc(len);
	ULONG fl = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_ANYCAST;
	if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &len) == ERROR_BUFFER_OVERFLOW) {
		free(aa);
		aa = malloc(len);
	}
	if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &len) == NO_ERROR)
		for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
			bool wifi = a->IfType == IF_TYPE_IEEE80211, eth = a->IfType == IF_TYPE_ETHERNET_CSMACD;
			if ((!wifi && !eth) || a->OperStatus != IfOperStatusUp)
				continue;
			char nm[64];
			ifname(a->FriendlyName, nm, sizeof nm);
			if (strlen(all) + strlen(nm) + 2 < sizeof all) {
				if (*all)
					strcat(all, " ");
				strcat(all, nm);
			}
			if (*ifn || !have_best || a->IfIndex != best)
				continue;
			snprintf(ifn, sizeof ifn, "%s", nm);
			snprintf(type, sizeof type, "%s", wifi ? "wifi" : "wired");
			/* the network's domain name (DHCP's, or one set for the adapter):
			   NetWatch puts it in Inet$LocalDomain, as RISC OS's own DHCP does */
			if (a->DnsSuffix)
				WideCharToMultiByte(CP_UTF8, 0, a->DnsSuffix, -1, domain, sizeof domain, NULL, NULL);
			up = true;
			if (a->PhysicalAddressLength == 6) {
				const BYTE *m = a->PhysicalAddress;
				snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
			}
			for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u && !*addr; u = u->Next) {
				struct sockaddr_in *s = (struct sockaddr_in *)u->Address.lpSockaddr;
				inet_ntop(AF_INET, &s->sin_addr, addr, sizeof addr);
				ULONG m = 0;
				ConvertLengthToIpv4Mask(u->OnLinkPrefixLength, &m);
				struct in_addr mi = { .s_addr = m };
				inet_ntop(AF_INET, &mi, mask, sizeof mask);
				if (a->Flags & IP_ADAPTER_DHCP_ENABLED && u->ValidLifetime != 0xFFFFFFFF)
					lease = (long)u->ValidLifetime;
			}
			for (IP_ADAPTER_GATEWAY_ADDRESS *g = a->FirstGatewayAddress; g && !*gw; g = g->Next)
				inet_ntop(AF_INET, &((struct sockaddr_in *)g->Address.lpSockaddr)->sin_addr, gw, sizeof gw);
			for (IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d; d = d->Next) {
				char s[64];
				if (d->Address.lpSockaddr->sa_family != AF_INET)
					continue;
				inet_ntop(AF_INET, &((struct sockaddr_in *)d->Address.lpSockaddr)->sin_addr, s, sizeof s);
				if (strlen(dns) + strlen(s) + 2 < sizeof dns) {
					if (*dns)
						strcat(dns, " ");
					strcat(dns, s);
				}
			}
			MIB_IF_ROW2 row = { .InterfaceIndex = a->IfIndex };
			if (GetIfEntry2(&row) == NO_ERROR) {
				rx = row.InOctets;
				tx = row.OutOctets;
			}
			if (wifi) {
				/* the adapter's GUID, from its name "{...}" */
				GUID g;
				wchar_t w[64];
				MultiByteToWideChar(CP_ACP, 0, a->AdapterName, -1, w, 64);
				if (CLSIDFromString(w, &g) == NOERROR)
					wifi_state(&g, ssid, sizeof ssid, sig, sizeof sig, freq, sizeof freq);
			}
		}
	free(aa);
	char host[64] = "riscos";
	DWORD hl = sizeof host;
	GetComputerNameExA(ComputerNameDnsHostname, host, &hl);
	char s[2048];
	snprintf(s, sizeof s,
		 "interface=%s\ntype=%s\nmac=%s\nlink=%s\nstate=%s\nmode=dhcp\naddress=%s\nnetmask=%s\n"
		 "gateway=%s\ndns=%s\nlease=%ld\nrx=%llu\ntx=%llu\nssid=%s\nsignal=%s\nfreq=%s\n"
		 "interfaces=%s\nhostname=%s\ndomain=%s\nmessage=%s\ntime=%lld\n",
		 ifn, type, mac, up ? "up" : "down", !*ifn ? "nolink" : *addr ? "configured" : "dhcp", addr,
		 *addr ? mask : "", gw, dns, lease, rx, tx, ssid, sig, freq, all, host, domain,
		 "Windows runs the network: set it up in Windows's Settings", (long long)time(NULL));
	net_put(L"status", s);
}

static void *net_watch(void *arg)
{
	(void)arg;
	wchar_t req[MAX_PATH];
	_snwprintf(req, MAX_PATH, L"%ls\\request", net_dir);
	for (;;) {
		net_status();
		/* a Wi-Fi scan: Windows chooses the network */
		if (DeleteFileW(req))
			net_put(L"scan", "# 0 networks\n");
		Sleep(2000);
	}
	return NULL;
}

/* riscos: ROOT\riscos (win/media.c's) */
void net_status_init(const wchar_t *riscos)
{
	_snwprintf(net_dir, MAX_PATH, L"%ls\\net", riscos);
	CreateDirectoryW(net_dir, NULL);
	wchar_t cfg[MAX_PATH];
	_snwprintf(cfg, MAX_PATH, L"%ls\\config", net_dir);
	if (GetFileAttributesW(cfg) == INVALID_FILE_ATTRIBUTES)
		net_put(L"config", "interface=auto\nmode=dhcp\nhostname=riscos\nwifi_country=GB\n");
	net_status();
	rw_log("net: Configure's status from Windows (%ls\\status)", net_dir);
	pthread_t th;
	if (pthread_create(&th, NULL, net_watch, NULL) == 0)
		pthread_detach(th);
}

/* ---- network interfaces (Linux's SIOCGIF* calls) ----
   As RoMac's do_ifioctl (mac/syscall.c), from GetAdaptersAddresses: on
   32-bit ARM, struct ifreq is 32 bytes (a 16-byte name, then a 16-byte
   union). Names are the status file's (Windows's friendly names, spaces as
   _), and the loopback adapter is "lo", as on Linux. IPv4 only. RISC OS
   5.31-32's Freeway (ShareFS's Discs icon) asks for these. */

struct ifent {
	char name[16];
	uint32_t index, addr, mask, flags, mtu;	/* (addresses in network order) */
	uint8_t mac[6];
	bool has_addr, loop;
};

static int if_list(struct ifent *e, int max)
{
	ULONG len = 32768;
	IP_ADAPTER_ADDRESSES *aa = malloc(len);
	ULONG fl = GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER;
	if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &len) == ERROR_BUFFER_OVERFLOW) {
		free(aa);
		aa = malloc(len);
	}
	int n = 0;
	if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &len) == NO_ERROR)
		for (IP_ADAPTER_ADDRESSES *a = aa; a && n < max; a = a->Next) {
			struct ifent *f = &e[n];
			memset(f, 0, sizeof *f);
			f->loop = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
			char nm[64];
			if (f->loop)
				strcpy(nm, "lo");
			else
				ifname(a->FriendlyName, nm, sizeof nm);
			snprintf(f->name, sizeof f->name, "%s", nm);
			f->index = a->IfIndex;
			f->mtu = a->Mtu > 0 && a->Mtu < 0x10000 ? (uint32_t)a->Mtu : 1500;
			bool up = a->OperStatus == IfOperStatusUp;
			/* UP, BROADCAST, LOOPBACK, RUNNING, MULTICAST */
			f->flags = (up ? 0x1 | 0x40 : 0) | (f->loop ? 0x8 : 0x2 | 0x1000);
			if (a->PhysicalAddressLength == 6)
				memcpy(f->mac, a->PhysicalAddress, 6);
			IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress;
			if (u && u->Address.lpSockaddr->sa_family == AF_INET) {
				f->addr = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr;
				ULONG m = 0;
				ConvertLengthToIpv4Mask(u->OnLinkPrefixLength, &m);
				f->mask = m;
				f->has_addr = true;
			}
			n++;
		}
	free(aa);
	return n;
}

/* The local network's interface: the one traffic for elsewhere leaves by, or
   else the first that's up. Nothing is sent. */
static bool lan_interface(char *name, size_t size)
{
	struct ifent e[32];
	int n = if_list(e, 32), best = -1;
	DWORD out = 0;
	if (GetBestInterface(inet_addr("192.0.2.1"), &out) != NO_ERROR)	/* (an address for documentation) */
		out = 0;
	for (int i = 0; i < n; i++) {
		if (e[i].loop || !e[i].has_addr || !(e[i].flags & 1))
			continue;
		if (best < 0 || (out && e[i].index == out))
			best = i;
	}
	if (best >= 0)
		snprintf(name, size, "%s", e[best].name);
	return best >= 0;
}

static void sin_put(uint8_t *g, uint32_t a)
{
	memset(g, 0, 16);
	g[0] = 2;		/* AF_INET, little-endian u16 */
	memcpy(g + 4, &a, 4);
}

int net_ifconf(uint8_t *out, int max_entries)
{
	struct ifent e[32];
	int n = if_list(e, 32), k = 0;
	for (int i = 0; i < n; i++) {
		if (!e[i].has_addr || !(e[i].flags & 1))
			continue;
		if (out && k < max_entries) {
			uint8_t *q = out + 32 * k;
			memset(q, 0, 32);
			memcpy(q, e[i].name, 15);
			sin_put(q + 16, e[i].addr);
		}
		k++;
	}
	return k;
}

int net_ifreq(uint32_t cmd, uint8_t q[32])
{
	struct ifent e[32];
	int n = if_list(e, 32);
	struct ifent *f = NULL;
	if (cmd == 0x8910) {				/* SIOCGIFNAME: by index */
		uint32_t ix;
		memcpy(&ix, q + 16, 4);
		for (int i = 0; i < n && !f; i++)
			if (e[i].index == ix)
				f = &e[i];
		if (!f)
			return -ENODEV;
		memset(q, 0, 16);
		memcpy(q, f->name, 15);
		return 0;
	}
	char name[17] = { 0 };
	memcpy(name, q, 16);
	for (int i = 0; i < n && !f; i++)
		if (!strcmp(e[i].name, name))
			f = &e[i];
	if (!f)
		return -ENODEV;
	uint8_t *u = q + 16;
	memset(u, 0, 16);
	switch (cmd) {
	case 0x8913: {					/* SIOCGIFFLAGS */
		uint16_t fl = (uint16_t)f->flags;
		memcpy(u, &fl, 2);
		return 0;
	}
	case 0x8915: case 0x8917: case 0x8919: case 0x891b:	/* ADDR, DSTADDR, BRDADDR, NETMASK */
		if (!f->has_addr)
			return -EADDRNOTAVAIL;
		sin_put(u, cmd == 0x8915 ? f->addr : cmd == 0x891b ? f->mask :
			   cmd == 0x8919 ? (f->addr | ~f->mask) : 0);
		return 0;
	case 0x8921:					/* SIOCGIFMTU */
		memcpy(u, &f->mtu, 4);
		return 0;
	case 0x8927: {					/* SIOCGIFHWADDR */
		uint16_t fam = f->loop ? 772 : 1;	/* ARPHRD_LOOPBACK, ARPHRD_ETHER */
		memcpy(u, &fam, 2);
		memcpy(u + 2, f->mac, 6);
		return 0;
	}
	case 0x8933:					/* SIOCGIFINDEX */
		memcpy(u, &f->index, 4);
		return 0;
	}
	return -ENOTTY;
}
