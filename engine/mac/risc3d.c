/*
 * risc3d.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RISC3D on the Mac's GPU: RISC OS on Linux's Linux3D driver connects to
 * the abstract sockets "rol-3d" (a context) and "rol-3d-info" (what
 * draws), where its Linux helper, Andy Youll's rol-3d, listens. Here that
 * helper is RoMac's build of it, romac-3d (apps/romac/risc3d), drawing with
 * the Mac's OpenGL. macOS has no abstract names, so it listens on socket
 * files in a folder of ours, and a guest's connect to either name is made
 * to the file instead. Everything after that (the shared memory's file
 * descriptor coming back with recvmsg, mmap2 of it, the wake and wait
 * bytes) is the ordinary system calls.
 *
 * The player is started at the first connection, from RUNWAY_3D_PLAYER or
 * the app's Resources (ROMAC_RESOURCES/romac-3d), and ends when RoMac does
 * (it watches for its parent going). Each context is a process of its own,
 * so a fault in 3D can't stop RISC OS.
 *
 * "rol-3d-stats" (Linux3D 0.07 on, for RISC3D_Statistics: the stats panel
 * in games and !RISC3DStats) is answered here, not by the player: from
 * what macOS publishes of the GPU's work (the I/O registry's accelerator:
 * each of its clients' GPU time, as Activity Monitor's GPU history counts
 * it, romac-3d's among them, and the memory in use; its "Device
 * Utilization %" stays at 0 for OpenGL's work) and Metal's recommended
 * working set as the
 * memory limit. macOS gives no clock or temperature. A thread samples it
 * four times a second, so an answer never waits on the registry.
 */
#include "runway.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <objc/message.h>
#include <objc/runtime.h>

extern char **environ;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char dir[PATH_MAX];
static pid_t player;

/* the player's program: RUNWAY_3D_PLAYER, else the app's */
static bool player_path(char *p, size_t n)
{
	const char *e = getenv("RUNWAY_3D_PLAYER");
	if (e && *e)
		snprintf(p, n, "%s", e);
	else if ((e = getenv("ROMAC_RESOURCES")) && *e)
		snprintf(p, n, "%s/romac-3d", e);
	else
		return false;
	return access(p, X_OK) == 0;
}

/* what the player puts in its folder, taken away: its sockets ("rol-3d",
   "rol-3d-info", "rol-3d-stats", and "rol-3d-<pid>" for each context
   others can share with) and its log */
static void empty_dir(const char *f)
{
	DIR *d = opendir(f);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d)))
		if (!strncmp(e->d_name, "rol-3d", 6) || !strcmp(e->d_name, "log")) {
			char p[PATH_MAX];
			snprintf(p, sizeof p, "%s/%s", f, e->d_name);
			unlink(p);
		}
	closedir(d);
}

/* A folder an earlier RoMac left (one stopped by force, or that crashed):
   gone, when no player answers at its socket. Not one made in the last
   minute: another RoMac's player may be about to make its sockets there
   (its folder taken away, it could never draw). */
static void sweep(const char *t)
{
	DIR *d = opendir(t);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d)))
		if (!strncmp(e->d_name, "romac-3d.", 9)) {
			char p[PATH_MAX];
			struct stat st;
			snprintf(p, sizeof p, "%s/%s", t, e->d_name);
			if (stat(p, &st) || time(NULL) - st.st_mtime < 60)
				continue;
			struct sockaddr_un sa = { .sun_family = AF_UNIX };
			snprintf(sa.sun_path, sizeof sa.sun_path, "%s/%s/rol-3d-info", t, e->d_name);
			int fd = socket(AF_UNIX, SOCK_STREAM, 0);
			bool live = fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
			if (fd >= 0)
				close(fd);
			if (live)
				continue;
			snprintf(p, sizeof p, "%s/%s", t, e->d_name);
			empty_dir(p);
			rmdir(p);	/* (only when empty: anything else in it stays) */
		}
	closedir(d);
}

/* the folder of the player's sockets, made once, or again if it has gone
   (an earlier version of RoMac takes a new one away); a short path, as a
   socket file's name has room for 103 characters */
static bool make_dir(void)
{
	if (dir[0] && access(dir, F_OK) == 0)
		return true;
	if (player > 0)		/* (one with nowhere to listen) */
		kill(player, SIGTERM);
	player = 0;
	dir[0] = 0;
	const char *t = getenv("TMPDIR");
	sweep(t && *t && strlen(t) < 60 ? t : "/tmp");
	snprintf(dir, sizeof dir, "%s/romac-3d.XXXXXX", t && *t && strlen(t) < 60 ? t : "/tmp");
	/* (TMPDIR ends with a slash on macOS: the double one is harmless) */
	if (!mkdtemp(dir)) {
		rw_log("3d: no folder for the player's sockets (%s)", strerror(errno));
		dir[0] = 0;
		return false;
	}
	return true;
}

/* the player stopped, its folder gone: at exit, and before RoMac restarts
   RISC OS (an exec, which runs no atexit handlers and keeps the process
   id, so the player wouldn't see its parent go) */
void risc3d_stop(void)
{
	if (player > 0)
		kill(player, SIGTERM);
	player = 0;
	if (dir[0]) {
		empty_dir(dir);
		rmdir(dir);
		dir[0] = 0;
	}
}

static void stop_player(void)
{
	risc3d_stop();
}

/* the player running, its sockets there: true when they are */
static bool start_player(void)
{
	char sock[PATH_MAX], prog[PATH_MAX];
	if (!make_dir())
		return false;
	snprintf(sock, sizeof sock, "%s/rol-3d", dir);
	if (player > 0 && kill(player, 0) == 0 && access(sock, F_OK) == 0)
		return true;
	if (!player_path(prog, sizeof prog)) {
		rw_log("3d: no player (romac-3d) to draw with");
		return false;
	}
	setenv("ROMAC_3D_DIR", dir, 1);
	char *argv[] = { prog, NULL };
	/* A clean start: only standard input, output and error (its log lines
	   go with RoMac's), not the guest's files and sockets open now, which
	   would stay open in the player; signals as a new process has them,
	   not this thread's mask (Runway's threads block some), so SIGTERM
	   stops it */
	posix_spawnattr_t at;
	posix_spawn_file_actions_t fa;
	sigset_t none, all;
	sigemptyset(&none);
	sigfillset(&all);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setsigdefault(&at, &all);
	posix_spawn_file_actions_init(&fa);
	for (int i = 0; i < 3; i++)
		posix_spawn_file_actions_addinherit_np(&fa, i);
	int e = posix_spawn(&player, prog, &fa, &at, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	if (e != 0) {
		rw_log("3d: the player didn't start (%s)", strerror(e));
		player = 0;
		return false;
	}
	static bool once;
	if (!once) {
		atexit(stop_player);
		once = true;
	}
	/* its sockets, within a few seconds */
	for (int i = 0; i < 300; i++) {
		if (access(sock, F_OK) == 0) {
			rw_log("3d: drawing with the Mac's GPU (romac-3d, process %d)", (int)player);
			return true;
		}
		usleep(10000);
	}
	rw_log("3d: the player started but made no socket");
	return false;
}

/* ---- "rol-3d-stats": the GPU's figures, for Linux3D 0.07 on ---- */

static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static char stats_text[2048];		/* the latest answer, "" before the first sample */

static uint64_t now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}

static int64_t dict_num(CFDictionaryRef d, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
	int64_t n = -1;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n);
	if (k)
		CFRelease(k);
	return n;
}

/* Metal's recommended working set: the most GPU memory a program should
   use (MTLDevice's recommendedMaxWorkingSetSize), once */
extern void *MTLCreateSystemDefaultDevice(void);
static uint64_t gpu_mem_limit(void)
{
	static uint64_t limit;
	static bool asked;
	if (!asked) {
		asked = true;
		void *dev = MTLCreateSystemDefaultDevice();
		if (dev) {
			limit = ((uint64_t (*)(void *, SEL))objc_msgSend)(dev, sel_registerName("recommendedMaxWorkingSetSize"));
			((void (*)(void *, SEL))objc_msgSend)(dev, sel_registerName("release"));
		}
	}
	return limit;
}

/* the GPU's time so far, all programs' and our players': each client of
   the accelerator (a program's Metal or OpenGL connection), its
   AppUsage's accumulatedGPUTime summed; ours are those romac-3d made (the
   player, or a context's process forked from it). Clients come and go,
   so each one's last value is kept and only what it added is counted. */
#define MAXCL 512
static struct { uint64_t id; uint64_t last; bool live; } seen_cl[MAXCL];
static uint64_t add_all;		/* added since the last sample */
/* our players' processes, one for each context (or contexts that share),
   and the GPU's time for each: Linux3D has the process numbers (rol-3d
   0.20 on), and finds a program's own figures by them */
#define MAXPR 32
static struct { int pid; bool live; uint64_t add, tot, out, ring[9]; } pr[MAXPR];
static int pr_of(int pid)
{
	int f = -1;
	for (int k = 0; k < MAXPR; k++) {
		if (pr[k].pid == pid)
			return k;
		if (!pr[k].pid && f < 0)
			f = k;
	}
	if (f >= 0) {
		memset(&pr[f], 0, sizeof pr[f]);
		pr[f].pid = pid;
	}
	return f;
}

static bool our_process(int pid)
{
	if (pid <= 0)
		return false;
	struct proc_bsdinfo bi;
	if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof bi) != (int)sizeof bi)
		return false;
	int pp = (int)bi.pbi_ppid;
	return pp == getpid() || (player > 0 && (pid == player || pp == player));
}

static void count_clients(io_registry_entry_t acc)
{
	io_iterator_t it;
	if (IORegistryEntryGetChildIterator(acc, kIOServicePlane, &it) != KERN_SUCCESS)
		return;
	for (int k = 0; k < MAXCL; k++)
		seen_cl[k].live = false;
	for (int k = 0; k < MAXPR; k++)
		pr[k].live = false;
	io_registry_entry_t c;
	while ((c = IOIteratorNext(it))) {
		CFTypeRef who = IORegistryEntryCreateCFProperty(c, CFSTR("IOUserClientCreator"), NULL, 0);
		char w[64] = "";
		if (who && CFGetTypeID(who) == CFStringGetTypeID())
			CFStringGetCString((CFStringRef)who, w, sizeof w, kCFStringEncodingUTF8);
		if (who)
			CFRelease(who);
		int pid = 0;
		/* "pid 1234, romac-3d" */
		bool ours = sscanf(w, "pid %d,", &pid) == 1 && strstr(w, "romac-3d") && our_process(pid);
		{
			uint64_t t = 0;
			CFTypeRef u = IORegistryEntryCreateCFProperty(c, CFSTR("AppUsage"), NULL, 0);
			if (u && CFGetTypeID(u) == CFArrayGetTypeID())
				for (CFIndex i = 0; i < CFArrayGetCount((CFArrayRef)u); i++) {
					CFTypeRef e = CFArrayGetValueAtIndex((CFArrayRef)u, i);
					int64_t g = e && CFGetTypeID(e) == CFDictionaryGetTypeID() ? dict_num((CFDictionaryRef)e, "accumulatedGPUTime") : -1;
					if (g > 0)
						t += (uint64_t)g;
				}
			if (u)
				CFRelease(u);
			uint64_t id = 0;
			IORegistryEntryGetRegistryEntryID(c, &id);
			int k, free_k = -1;
			for (k = 0; k < MAXCL && seen_cl[k].id != id; k++)
				if (!seen_cl[k].id && free_k < 0)
					free_k = k;
			if (k == MAXCL && free_k >= 0) {
				k = free_k;
				seen_cl[k].id = id;
				seen_cl[k].last = 0;
			}
			if (k < MAXCL) {
				if (t > seen_cl[k].last) {
					add_all += t - seen_cl[k].last;
					int q = ours ? pr_of(pid) : -1;
					if (q >= 0)
						pr[q].add += t - seen_cl[k].last;
				}
				seen_cl[k].last = t;
				seen_cl[k].live = true;
				int q = ours ? pr_of(pid) : -1;
				if (q >= 0)
					pr[q].live = true;
			}
		}
		IOObjectRelease(c);
	}
	IOObjectRelease(it);
	for (int k = 0; k < MAXCL; k++)	/* (gone: its place free again) */
		if (!seen_cl[k].live)
			seen_cl[k].id = 0;
	for (int k = 0; k < MAXPR; k++)
		if (!pr[k].live)
			pr[k].pid = 0;
}

/* one sample: the accelerator's PerformanceStatistics and our clients */
static void stats_sample(void)
{
	/* macOS adds to a client's GPU time in steps about a second apart, so
	   the totals given out grow at the rate of the last 2 seconds (a ring
	   of quarter-second samples), not in those steps: Linux3D's readers
	   (twice a second) would see the GPU busy and idle by turns */
	static uint64_t last_ns, busy_ns, all_tot;
	static struct { uint64_t t, all; } ring[9];
	static unsigned ri, rn;
	static bool primed;
	io_iterator_t it;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS)
		return;
	io_registry_entry_t acc = IOIteratorNext(it);
	IOObjectRelease(it);
	if (!acc)
		return;
	int64_t inuse = -1;
	CFTypeRef ps = IORegistryEntryCreateCFProperty(acc, CFSTR("PerformanceStatistics"), NULL, 0);
	if (ps && CFGetTypeID(ps) == CFDictionaryGetTypeID()) {
		inuse = dict_num((CFDictionaryRef)ps, "In use system memory");
	}
	if (ps)
		CFRelease(ps);
	count_clients(acc);
	IOObjectRelease(acc);
	uint64_t now = now_ns();
	/* the GPU's work since the last sample, at most the time that passed
	   (clients' work overlaps); the first sample only notes where each
	   client is */
	if (primed)
		all_tot += add_all;
	for (int k = 0; k < MAXPR; k++) {
		if (primed)
			pr[k].tot += pr[k].add;
		pr[k].add = 0;
		pr[k].ring[ri] = pr[k].tot;
	}
	primed = true;
	add_all = 0;
	ring[ri].t = now, ring[ri].all = all_tot;
	unsigned old = rn < 9 ? 0 : (ri + 1) % 9;
	ri = (ri + 1) % 9;
	if (rn < 9)
		rn++;
	if (last_ns && now > ring[old].t) {
		double span = (double)(now - ring[old].t), dt = (double)(now - last_ns);
		double fa = (double)(all_tot - ring[old].all) / span;
		if (fa > 1)
			fa = 1;			/* (clients' work overlaps) */
		busy_ns += (uint64_t)(fa * dt);
		for (int k = 0; k < MAXPR; k++) {
			double fo = (double)(pr[k].tot - pr[k].ring[old]) / span;
			pr[k].out += (uint64_t)((fo > fa ? fa : fo) * dt);
		}
	}
	last_ns = now;
	uint64_t limit = gpu_mem_limit();
	char t[sizeof stats_text];
	int n = snprintf(t, sizeof t, "rol-3d-stats 1\nnow %llu\n", (unsigned long long)now);
	if (limit)
		n += snprintf(t + n, sizeof t - (size_t)n, "memlimit %llu\n", (unsigned long long)limit);
	n += snprintf(t + n, sizeof t - (size_t)n, "engine GPU %llu\n", (unsigned long long)busy_ns);
	/* each player's process, which Linux3D has the contexts of, with no
	   memory of its own known; client 1, not one of ours: the memory in
	   use */
	for (int k = 0; k < MAXPR; k++)
		if (pr[k].pid)
			n += snprintf(t + n, sizeof t - (size_t)n, "client %d %llu 0\n", pr[k].pid, (unsigned long long)pr[k].out);
	if (inuse >= 0)
		n += snprintf(t + n, sizeof t - (size_t)n, "client 1 0 %llu\n", (unsigned long long)inuse);
	snprintf(t + n, sizeof t - (size_t)n, "end\n");
	pthread_mutex_lock(&stats_lock);
	memcpy(stats_text, t, sizeof t);
	pthread_mutex_unlock(&stats_lock);
}

static void *stats_sampler(void *arg)
{
	(void)arg;
	for (;;) {
		stats_sample();
		usleep(250000);
	}
	return NULL;
}

static void *stats_server(void *arg)
{
	int l = (int)(intptr_t)arg;
	for (;;) {
		int c = accept(l, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			break;
		}
		char t[sizeof stats_text];
		pthread_mutex_lock(&stats_lock);
		memcpy(t, stats_text, sizeof t);
		pthread_mutex_unlock(&stats_lock);
		if (t[0]) {
			size_t len = strlen(t) + 1, done = 0;	/* (with its 0: Linux3D reads to it) */
			while (done < len) {
				ssize_t w = write(c, t + done, len - done);
				if (w <= 0)
					break;
				done += (size_t)w;
			}
		}
		close(c);	/* (no sample yet: nothing, which Linux3D takes as no figures) */
	}
	close(l);
	return NULL;
}

/* the socket file "rol-3d-stats" in our folder, served by a thread of
   ours, and the sampler: started at the first ask (with lock held) */
static bool stats_listen(void)
{
	static int listening = -1;
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/rol-3d-stats", dir);
	if (listening >= 0 && access(p, F_OK) == 0)
		return true;
	if (listening >= 0)
		close(listening);	/* (its folder was made again: its thread ends) */
	listening = -1;
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
	unlink(p);
	if (l < 0 || bind(l, (struct sockaddr *)&a, (socklen_t)SUN_LEN(&a)) || listen(l, 8)) {
		if (l >= 0)
			close(l);
		return false;
	}
	fcntl(l, F_SETFD, FD_CLOEXEC);
	static bool sampling;
	pthread_t t;
	if (!sampling && pthread_create(&t, NULL, stats_sampler, NULL) == 0) {
		pthread_detach(t);
		sampling = true;
		stats_sample();	/* (the first answer ready at once) */
	}
	if (pthread_create(&t, NULL, stats_server, (void *)(intptr_t)l) != 0) {
		close(l);
		return false;
	}
	pthread_detach(t);
	listening = l;
	rw_log("3d: the GPU's figures for RISC3D_Statistics (rol-3d-stats)");
	return true;
}

/* A guest's connect of host socket fd to an abstract name: true if it was
   one of RISC3D's (*r is then the result). */
/* "rol-3d-<pid>": where a context sharing another's objects is opened,
   the pid that context's process (rol-3d 0.20 on) */
static bool share_name(const char *name, size_t len, char *out, size_t n)
{
	if (len < 8 || len >= n || memcmp(name, "rol-3d-", 7))
		return false;
	for (size_t i = 7; i < len; i++)
		if (name[i] < '0' || name[i] > '9')
			return false;
	memcpy(out, name, len);
	out[len] = 0;
	return true;
}

bool risc3d_connect(int fd, const char *name, size_t len, int64_t *r)
{
	const char *file;
	char shared[24];
	if (len == 6 && !memcmp(name, "rol-3d", 6))
		file = "rol-3d";
	else if (len == 11 && !memcmp(name, "rol-3d-info", 11))
		file = "rol-3d-info";
	else if (len == 12 && !memcmp(name, "rol-3d-stats", 12))
		file = "rol-3d-stats";
	else if (share_name(name, len, shared, sizeof shared))
		file = shared;
	else
		return false;
	pthread_mutex_lock(&lock);
	bool up = start_player();
	if (up && file[7] == 's')
		up = stats_listen();
	pthread_mutex_unlock(&lock);
	if (!up) {
		*r = -ECONNREFUSED;
		return true;
	}
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", dir, file);
	*r = connect(fd, (struct sockaddr *)&a, (socklen_t)SUN_LEN(&a)) == 0 ? 0 : -errno;
	return true;
}
