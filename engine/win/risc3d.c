/*
 * risc3d.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RISC3D on the PC's GPU (RoWin): RISC OS on Linux's Linux3D driver
 * connects to the abstract sockets "rol-3d" (a context) and "rol-3d-info"
 * (what draws), where its Linux helper, Andy Youll's rol-3d, listens. Here
 * that helper is RoWin's build of it, rowin-3d.exe (apps/rowin/risc3d),
 * drawing with Windows's OpenGL. The guest's socket is a Windows AF_UNIX
 * socket (win/net.c), and its connect to either name is made to a socket
 * file in a folder of ours instead:
 *
 * - "rol-3d": a player process for the context, started for it: it
 *   listens at a file of its own, says so (a named event), takes the one
 *   connection and draws until RISC OS closes it. A process per context,
 *   as on Linux and the Mac, so a fault in 3D can't stop RISC OS (and
 *   rol-3d's state is per process).
 * - "rol-3d-info": one player started at the first ask, which found what
 *   draws and tells each connection.
 *
 * Windows's AF_UNIX sockets don't pass descriptors (SCM_RIGHTS), so the
 * shared area's section comes with a header ahead of the player's first
 * message, already duplicated into this process; win/net.c turns it into a
 * memfd for RISC OS (win_memfd_adopt). The players are in a job object
 * that ends them when RoWin ends, however it ends; risc3d_stop ends them
 * before a restart.
 *
 * The player is RUNWAY_3D_PLAYER, else resources\rowin-3d.exe beside
 * RoWin.exe (as packaged), else rowin-3d.exe beside it (a build folder).
 *
 * "rol-3d-stats" (Linux3D 0.07 on, for RISC3D_Statistics: the stats panel
 * in games and !RISC3DStats) is answered here, not by the player, from
 * what Windows counts of the GPU's work (the "GPU Engine" and "GPU ...
 * Memory" performance counters Task Manager shows): each engine's time on
 * the adapter with the most memory of its own, our players' share of it
 * (the processes in our job), the memory in use and the adapter's own as
 * the limit; on an NVIDIA card, its clock and temperature (NVIDIA's
 * nvml.dll). A thread samples them four times a second, so an answer
 * never waits on the counters.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <afunix.h>
#define COBJMACROS
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include "host.h"
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SRWLOCK lock = SRWLOCK_INIT;
static char dir[MAX_PATH];		/* our socket files' folder (ANSI) */
static HANDLE job;
static HANDLE info;			/* the info player's process */
static unsigned next;			/* for the contexts' names */

/* the player's program: RUNWAY_3D_PLAYER, else resources\rowin-3d.exe
   beside RoWin.exe (the package keeps it there, out of the way), else
   rowin-3d.exe beside it (a build folder) */
bool risc3d_player(wchar_t *p, size_t n)
{
	const char *e = rw_getenv("RUNWAY_3D_PLAYER");
	if (e && *e) {
		MultiByteToWideChar(CP_UTF8, 0, e, -1, p, (int)n);
		return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
	}
	GetModuleFileNameW(NULL, p, (DWORD)n);
	wchar_t *s = wcsrchr(p, L'\\');
	if (!s)
		return false;
	static const wchar_t *const where[] = { L"resources\\rowin-3d.exe", L"rowin-3d.exe" };
	for (int i = 0; i < 2; i++) {
		_snwprintf(s + 1, n - (size_t)(s + 1 - p), L"%ls", where[i]);
		if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES)
			return true;
	}
	return false;
}

/* folders an earlier RoWin left (one ended by force): gone, when the
   process that made one has ended */
static void sweep(const char *tmp)
{
	char pat[2 * MAX_PATH];
	snprintf(pat, sizeof pat, "%srowin-3d-*", tmp);
	WIN32_FIND_DATAA fd;
	HANDLE f = FindFirstFileA(pat, &fd);
	if (f == INVALID_HANDLE_VALUE)
		return;
	do {
		DWORD pid = (DWORD)strtoul(fd.cFileName + 9, NULL, 10);
		HANDLE p = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
		bool live = p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
		if (p)
			CloseHandle(p);
		if (live)
			continue;
		char d[2 * MAX_PATH], q[3 * MAX_PATH];
		snprintf(d, sizeof d, "%s%s", tmp, fd.cFileName);
		snprintf(pat, sizeof pat, "%s\\*", d);
		WIN32_FIND_DATAA e;
		HANDLE g = FindFirstFileA(pat, &e);
		if (g != INVALID_HANDLE_VALUE) {
			do {
				snprintf(q, sizeof q, "%s\\%s", d, e.cFileName);
				DeleteFileA(q);
			} while (FindNextFileA(g, &e));
			FindClose(g);
		}
		RemoveDirectoryA(d);
	} while (FindNextFileA(f, &fd));
	FindClose(f);
}

static void remove_dir(void)
{
	if (!dir[0])
		return;
	char pat[2 * MAX_PATH], q[2 * MAX_PATH];
	snprintf(pat, sizeof pat, "%s\\*", dir);
	WIN32_FIND_DATAA e;
	HANDLE g = FindFirstFileA(pat, &e);
	if (g != INVALID_HANDLE_VALUE) {
		do {
			snprintf(q, sizeof q, "%s\\%s", dir, e.cFileName);
			DeleteFileA(q);
		} while (FindNextFileA(g, &e));
		FindClose(g);
	}
	RemoveDirectoryA(dir);
	dir[0] = 0;
}

/* the players ended and our folder gone: at exit, before RoWin starts
   again (host_restart_self), and before an update replaces resources\
   (win/appupdate.c), which can't be renamed while a player in it runs: so
   this waits (up to 2 s) for them to have gone */
void risc3d_stop(void)
{
	AcquireSRWLockExclusive(&lock);
	if (job) {
		TerminateJobObject(job, 0);
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION a;
		for (int i = 0; i < 200; i++) {
			if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &a, sizeof a, NULL) ||
			    !a.ActiveProcesses)
				break;
			Sleep(10);
		}
	}
	if (info)
		CloseHandle(info);
	info = NULL;
	remove_dir();
	ReleaseSRWLockExclusive(&lock);
}

static void at_exit(void)
{
	risc3d_stop();
}

/* the folder and the job, once: true when they're there. A short path:
   a socket file's name has room for 107 characters */
static bool setup(void)
{
	if (dir[0])
		return true;
	char tmp[80];	/* (a longer one isn't used) */
	DWORD n = GetTempPathA(sizeof tmp, tmp);
	bool plain = n && n <= 60;
	for (DWORD i = 0; plain && i < n; i++)
		plain = (unsigned char)tmp[i] < 0x80 && tmp[i] != '?';	/* (a name Windows's ANSI can't spell) */
	if (!plain)
		snprintf(tmp, sizeof tmp, "C:\\Windows\\Temp\\");
	sweep(tmp);
	snprintf(dir, sizeof dir, "%srowin-3d-%lu", tmp, GetCurrentProcessId());
	if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
		rw_log("3d: no folder for the player's sockets (%lu)", GetLastError());
		dir[0] = 0;
		return false;
	}
	if (!job) {
		job = CreateJobObjectW(NULL, NULL);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = { 0 };
		li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (job)
			SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
		atexit(at_exit);
	}
	return true;
}

/* a player started with these arguments, listening at path once it has
   said so: its process handle, or NULL */
static HANDLE start(const char *mode, const char *path)
{
	wchar_t prog[MAX_PATH];
	if (!risc3d_player(prog, MAX_PATH)) {
		rw_log("3d: no player (rowin-3d.exe) to draw with");
		return NULL;
	}
	char ev[64];
	unsigned id = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
	snprintf(ev, sizeof ev, "Local\\rowin-3d-%lu-%u", GetCurrentProcessId(), id);
	HANDLE ready = CreateEventA(NULL, TRUE, FALSE, ev);
	if (!ready)
		return NULL;
	wchar_t cmd[3 * MAX_PATH];
	_snwprintf(cmd, sizeof cmd / sizeof *cmd, L"\"%ls\" %hs \"%hs\" %hs %lu", prog, mode, path, ev,
		   GetCurrentProcessId());
	/* only standard error passed on (its lines go in RoWin's log) */
	HANDLE err = NULL;
	DuplicateHandle(GetCurrentProcess(), (HANDLE)_get_osfhandle(2), GetCurrentProcess(), &err, 0, TRUE,
			DUPLICATE_SAME_ACCESS);
	STARTUPINFOEXW si = { 0 };
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdError = err;
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
	si.lpAttributeList = malloc(asz);
	bool attrs = si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
	if (attrs && err)
		UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &err, sizeof err,
					  NULL, NULL);
	PROCESS_INFORMATION pi;
	BOOL ok = attrs && CreateProcessW(prog, cmd, NULL, NULL, err != NULL,
					  CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
					  &si.StartupInfo, &pi);
	DWORD e = GetLastError();
	if (attrs)
		DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	if (err)
		CloseHandle(err);
	if (!ok) {
		rw_log("3d: the player didn't start (%lu)", e);
		CloseHandle(ready);
		return NULL;
	}
	if (job)
		AssignProcessToJobObject(job, pi.hProcess);
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	/* listening, within a few seconds (it finds Windows's OpenGL first
	   for --info) */
	HANDLE w[2] = { ready, pi.hProcess };
	DWORD r = WaitForMultipleObjects(2, w, FALSE, 15000);
	CloseHandle(ready);
	if (r != WAIT_OBJECT_0) {
		rw_log("3d: the player (%s) %s", mode, r == WAIT_OBJECT_0 + 1 ? "ended at once" : "didn't listen");
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hProcess);
		return NULL;
	}
	return pi.hProcess;
}

/* ---- "rol-3d-stats": the GPU's figures, for Linux3D 0.07 on ---- */

static SRWLOCK stats_lock = SRWLOCK_INIT;
static char stats_text[3072];		/* the latest answer, "" before the first sample */

static uint64_t now_ns(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

/* the adapter: the one with the most memory of its own (the card a game
   draws on), its LUID as the counters name it, its memory and maker */
static char luid_s[40];
static uint64_t vram;
static UINT vendor;

static void find_adapter(void)
{
	HMODULE d = LoadLibraryW(L"dxgi.dll");
	HRESULT (WINAPI *create)(REFIID, void **) =
		d ? (HRESULT (WINAPI *)(REFIID, void **))(void *)GetProcAddress(d, "CreateDXGIFactory1") : NULL;
	IDXGIFactory1 *f = NULL;
	if (!create || FAILED(create(&IID_IDXGIFactory1, (void **)&f)))
		return;
	IDXGIAdapter1 *a;
	for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
		DXGI_ADAPTER_DESC1 ds;
		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &ds)) && !(ds.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
		    ds.DedicatedVideoMemory > vram) {
			vram = ds.DedicatedVideoMemory;
			vendor = ds.VendorId;
			snprintf(luid_s, sizeof luid_s, "luid_0x%08lX_0x%08lX", (unsigned long)ds.AdapterLuid.HighPart,
				 (unsigned long)ds.AdapterLuid.LowPart);
		}
		IDXGIAdapter1_Release(a);
	}
	IDXGIFactory1_Release(f);
}

/* NVIDIA's management library (with its driver): the clock and temperature */
typedef void *nvdev;
static int (*nv_clock)(nvdev, int, unsigned *), (*nv_maxclock)(nvdev, int, unsigned *), (*nv_temp)(nvdev, int, unsigned *);
static nvdev nv;

static void find_nvml(void)
{
	if (vendor != 0x10DE)
		return;
	HMODULE m = LoadLibraryW(L"nvml.dll");
	if (!m)
		m = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
	if (!m)
		return;
	int (*init)(void) = (int (*)(void))(void *)GetProcAddress(m, "nvmlInit_v2");
	int (*byidx)(unsigned, nvdev *) = (int (*)(unsigned, nvdev *))(void *)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
	nv_clock = (int (*)(nvdev, int, unsigned *))(void *)GetProcAddress(m, "nvmlDeviceGetClockInfo");
	nv_maxclock = (int (*)(nvdev, int, unsigned *))(void *)GetProcAddress(m, "nvmlDeviceGetMaxClockInfo");
	nv_temp = (int (*)(nvdev, int, unsigned *))(void *)GetProcAddress(m, "nvmlDeviceGetTemperature");
	if (!init || !byidx || init() != 0 || byidx(0, &nv) != 0)
		nv = NULL;
}

/* the performance counters, through pdh.dll */
static PDH_STATUS (WINAPI *pdh_open)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
static PDH_STATUS (WINAPI *pdh_add)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
static PDH_STATUS (WINAPI *pdh_collect)(PDH_HQUERY);
static PDH_STATUS (WINAPI *pdh_raw)(PDH_HCOUNTER, LPDWORD, LPDWORD, PPDH_RAW_COUNTER_ITEM_W);
static PDH_HQUERY q;
static PDH_HCOUNTER c_eng, c_pmem, c_amem;

static bool open_counters(void)
{
	HMODULE m = LoadLibraryW(L"pdh.dll");
	if (!m)
		return false;
	pdh_open = (void *)GetProcAddress(m, "PdhOpenQueryW");
	pdh_add = (void *)GetProcAddress(m, "PdhAddEnglishCounterW");
	pdh_collect = (void *)GetProcAddress(m, "PdhCollectQueryData");
	pdh_raw = (void *)GetProcAddress(m, "PdhGetRawCounterArrayW");
	if (!pdh_open || !pdh_add || !pdh_collect || !pdh_raw || pdh_open(NULL, 0, &q) != ERROR_SUCCESS)
		return false;
	if (pdh_add(q, L"\\GPU Engine(*)\\Running Time", 0, &c_eng) != ERROR_SUCCESS)
		return false;
	pdh_add(q, L"\\GPU Process Memory(*)\\Dedicated Usage", 0, &c_pmem);
	pdh_add(q, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &c_amem);
	return true;
}

/* a wildcard counter's instances now: an array to free(), or NULL */
static PDH_RAW_COUNTER_ITEM_W *items(PDH_HCOUNTER c, DWORD *n)
{
	DWORD sz = 0;
	*n = 0;
	if (!c || pdh_raw(c, &sz, n, NULL) != (PDH_STATUS)PDH_MORE_DATA || !sz)
		return NULL;
	PDH_RAW_COUNTER_ITEM_W *it = malloc(sz);
	if (it && pdh_raw(c, &sz, n, it) != ERROR_SUCCESS) {
		free(it);
		it = NULL;
		*n = 0;
	}
	return it;
}

/* the processes in our job: the players */
static struct { DWORD pid; uint64_t busy; } pr[32];

/* our players' processes (pids, np of them) each have a place in pr;
   pid's, or -1 if it isn't one of ours */
static int pr_of(DWORD pid, const DWORD *pids, unsigned np)
{
	unsigned i = 0;
	while (i < np && pids[i] != pid)
		i++;
	if (i == np)
		return -1;
	int f = -1;
	for (int k = 0; k < 32; k++) {
		if (pr[k].pid == pid)
			return k;
		if (!pr[k].pid && f < 0)
			f = k;
	}
	if (f >= 0) {
		pr[f].pid = pid;
		pr[f].busy = 0;
	}
	return f;
}

/* the places of those that have ended, free again */
static void pr_sweep(const DWORD *pids, unsigned np)
{
	for (int k = 0; k < 32; k++) {
		unsigned i = 0;
		while (i < np && pids[i] != pr[k].pid)
			i++;
		if (i == np)
			pr[k].pid = 0;
	}
}

/* each engine instance's last time (by its name's hash), so that only
   what it added counts: processes come and go, the totals only go up */
#define MAXI 2048
static struct { uint64_t h, last; bool live; } seen_i[MAXI];
#define MAXE 16
static struct { char name[12]; uint64_t busy; } eng[MAXE];
static int neng;

static uint64_t hash_w(const wchar_t *s)
{
	uint64_t h = 1469598103934665603ull;
	for (; *s; s++)
		h = (h ^ (uint64_t)*s) * 1099511628211ull;
	return h;
}

static void stats_sample(void)
{
	static uint64_t last_ns;
	if (pdh_collect(q) != ERROR_SUCCESS)
		return;
	uint64_t now = now_ns(), dt = last_ns ? now - last_ns : 0;
	last_ns = now;
	/* (JOBOBJECT_BASIC_PROCESS_ID_LIST, with room for 256) */
	struct { DWORD assigned, n; ULONG_PTR ids[256]; } jl = { 0 };
	DWORD pids[256];
	unsigned np = 0;
	/* (job is made once, before the first sample, and kept: no lock, as the
	   first sample is taken with it held) */
	HANDLE jb = job;
	if (jb && QueryInformationJobObject(jb, JobObjectBasicProcessIdList, &jl, sizeof jl, NULL))
		np = jl.n < 256 ? jl.n : 256;
	for (unsigned i = 0; i < np; i++)
		pids[i] = (DWORD)jl.ids[i];
	pr_sweep(pids, np);
	wchar_t wl[40];
	MultiByteToWideChar(CP_UTF8, 0, luid_s, -1, wl, 40);

	/* engines: "pid_1234_luid_0x..._phys_0_eng_0_engtype_3D", Running
	   Time in 100 ns */
	uint64_t add[MAXE] = { 0 }, add_pr[32] = { 0 }, mem_pr[32] = { 0 };
	DWORD n;
	PDH_RAW_COUNTER_ITEM_W *it = items(c_eng, &n);
	for (unsigned k = 0; k < MAXI; k++)
		seen_i[k].live = false;
	for (DWORD i = 0; it && i < n; i++) {
		const wchar_t *nm = it[i].szName, *ty = wcsstr(nm, L"_engtype_");
		if (!ty || (wl[0] && !wcsstr(nm, wl)))
			continue;
		uint64_t t = (uint64_t)it[i].RawValue.FirstValue * 100, h = hash_w(nm);
		unsigned k = (unsigned)(h % MAXI), tries = 0;
		while (seen_i[k].h && seen_i[k].h != h && tries++ < MAXI)
			k = (k + 1) % MAXI;
		if (tries >= MAXI)
			continue;
		bool fresh = seen_i[k].h != h;
		uint64_t d = !fresh && t > seen_i[k].last ? t - seen_i[k].last : 0;
		seen_i[k].h = h, seen_i[k].last = t, seen_i[k].live = true;
		/* the engine's kind: "3D", "Copy", "VideoDecode", "Compute_0" ->
		   "Compute" ... */
		char kind[12];
		int j = 0;
		for (ty += 9; *ty && *ty != L'_' && j < 11; ty++)
			kind[j++] = (char)(*ty < 128 && *ty > ' ' ? *ty : '?');
		kind[j] = 0;
		int e;
		for (e = 0; e < neng && strcmp(eng[e].name, kind); e++)
			;
		if (e == neng && neng < MAXE)
			snprintf(eng[neng++].name, sizeof eng[0].name, "%s", kind);
		if (e < neng)
			add[e] += d;
		int q = wcsncmp(nm, L"pid_", 4) || strcmp(kind, "3D") ? -1 : pr_of((DWORD)wcstoul(nm + 4, NULL, 10), pids, np);
		if (q >= 0)
			add_pr[q] += d;
	}
	free(it);
	for (unsigned k = 0; k < MAXI; k++)	/* (gone: its place free again) */
		if (!seen_i[k].live)
			seen_i[k].h = 0;
	/* each kind's work since the last sample, at most the time that
	   passed (processes' work on one engine overlaps in the counts) */
	for (int e = 0; e < neng; e++)
		eng[e].busy += add[e] < dt ? add[e] : dt;
	for (int k = 0; k < 32; k++)
		pr[k].busy += add_pr[k] < dt ? add_pr[k] : dt;

	/* memory: ours (our processes' own on the adapter) and all of it */
	uint64_t mine = 0, all = 0;
	it = items(c_pmem, &n);
	for (DWORD i = 0; it && i < n; i++)
		if ((!wl[0] || wcsstr(it[i].szName, wl)) && !wcsncmp(it[i].szName, L"pid_", 4)) {
			int q = pr_of((DWORD)wcstoul(it[i].szName + 4, NULL, 10), pids, np);
			if (q >= 0) {
				mem_pr[q] += (uint64_t)it[i].RawValue.FirstValue;
				mine += (uint64_t)it[i].RawValue.FirstValue;
			}
		}
	free(it);
	it = items(c_amem, &n);
	for (DWORD i = 0; it && i < n; i++)
		if (!wl[0] || wcsstr(it[i].szName, wl))
			all += (uint64_t)it[i].RawValue.FirstValue;
	free(it);

	char t[sizeof stats_text];
	int o = snprintf(t, sizeof t, "rol-3d-stats 1\nnow %llu\n", (unsigned long long)now);
	unsigned mhz, max, deg;
	if (nv && nv_clock && nv_clock(nv, 0 /* graphics */, &mhz) == 0)
		o += snprintf(t + o, sizeof t - (size_t)o, "clock %u %u\n", mhz,
			      nv_maxclock && nv_maxclock(nv, 0, &max) == 0 ? max : mhz);
	if (nv && nv_temp && nv_temp(nv, 0 /* the GPU */, &deg) == 0)
		o += snprintf(t + o, sizeof t - (size_t)o, "temp %u\n", deg * 1000);
	if (vram)
		o += snprintf(t + o, sizeof t - (size_t)o, "memlimit %llu\n", (unsigned long long)vram);
	/* the engines: 3D first, then the others that have done any work
	   (an NVIDIA card lists Security, VR, JPEG, OFA ... mostly idle) */
	for (int pass = 0; pass < 2; pass++)
		for (int e = 0; e < neng; e++)
			if (pass == 0 ? !strcmp(eng[e].name, "3D") : strcmp(eng[e].name, "3D") && eng[e].busy)
				o += snprintf(t + o, sizeof t - (size_t)o, "engine %s %llu\n", eng[e].name,
					      (unsigned long long)eng[e].busy);
	/* each player's process, which Linux3D has the contexts of (rol-3d
	   0.20 on sends its number); client 1, not one of ours: the rest of
	   the memory in use */
	for (int k = 0; k < 32; k++)
		if (pr[k].pid)
			o += snprintf(t + o, sizeof t - (size_t)o, "client %lu %llu %llu\n", pr[k].pid,
				      (unsigned long long)pr[k].busy, (unsigned long long)mem_pr[k]);
	o += snprintf(t + o, sizeof t - (size_t)o, "client 1 0 %llu\n", (unsigned long long)(all > mine ? all - mine : 0));
	snprintf(t + o, sizeof t - (size_t)o, "end\n");
	AcquireSRWLockExclusive(&stats_lock);
	memcpy(stats_text, t, sizeof t);
	ReleaseSRWLockExclusive(&stats_lock);
}

static DWORD WINAPI stats_sampler(void *arg)
{
	(void)arg;
	for (;;) {
		stats_sample();
		Sleep(250);
	}
	return 0;
}

static DWORD WINAPI stats_server(void *arg)
{
	SOCKET l = (SOCKET)(uintptr_t)arg;
	for (;;) {
		SOCKET c = accept(l, NULL, NULL);
		if (c == INVALID_SOCKET) {
			if (WSAGetLastError() == WSAEINTR)
				continue;
			break;
		}
		char t[sizeof stats_text];
		AcquireSRWLockShared(&stats_lock);
		memcpy(t, stats_text, sizeof t);
		ReleaseSRWLockShared(&stats_lock);
		if (t[0]) {
			int len = (int)strlen(t) + 1, done = 0;	/* (with its 0: Linux3D reads to it) */
			while (done < len) {
				int w = send(c, t + done, len - done, 0);
				if (w <= 0)
					break;
				done += w;
			}
		}
		closesocket(c);	/* (no sample yet: nothing, which Linux3D takes as no figures) */
	}
	closesocket(l);
	return 0;
}

/* the socket file "rol-3d-stats" in our folder, served by a thread of
   ours, and the sampler: at the first ask (lock held) */
static bool stats_listen(const char *path)
{
	static SOCKET listening = INVALID_SOCKET;
	static bool sampling;
	if (listening != INVALID_SOCKET && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
		return true;
	if (listening != INVALID_SOCKET)
		closesocket(listening);	/* (its folder was made again: its thread ends) */
	listening = INVALID_SOCKET;
	if (!sampling) {
		find_adapter();
		find_nvml();
		if (!open_counters()) {
			rw_log("3d: no GPU figures (Windows's performance counters didn't open)");
			return false;
		}
		pdh_collect(q);
		stats_sample();
		HANDLE t = CreateThread(NULL, 0, stats_sampler, NULL, 0, NULL);
		if (!t)
			return false;
		CloseHandle(t);
		sampling = true;
	}
	SOCKET l = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	DeleteFileA(path);
	if (l == INVALID_SOCKET || bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 8)) {
		if (l != INVALID_SOCKET)
			closesocket(l);
		return false;
	}
	HANDLE t = CreateThread(NULL, 0, stats_server, (void *)(uintptr_t)l, 0, NULL);
	if (!t) {
		closesocket(l);
		return false;
	}
	CloseHandle(t);
	listening = l;
	rw_log("3d: the GPU's figures for RISC3D_Statistics (rol-3d-stats; %s, %llu MB%s)", luid_s[0] ? luid_s : "all adapters",
	       (unsigned long long)(vram >> 20), nv ? ", NVIDIA's clock and temperature" : "");
	return true;
}

/* A guest's connect of an AF_UNIX socket to an abstract name: for one of
   RISC3D's, *out is the socket file to connect to instead and the result
   0 (or -errno); *ctx says it's a context's (win/net.c reads the header
   ahead of its first message). -ENOENT for other names. */
int64_t risc3d_win_connect(const char *name, size_t len, struct sockaddr_un *out, bool *ctx)
{
	bool is_ctx = len == 6 && !memcmp(name, "rol-3d", 6);
	bool is_info = len == 11 && !memcmp(name, "rol-3d-info", 11);
	bool is_stats = len == 12 && !memcmp(name, "rol-3d-stats", 12);
	/* "rol-3d-<pid>": a context sharing the objects of one that player
	   process has (rol-3d 0.20 on), a thread of it; it listens there */
	bool is_share = len > 7 && len < 18 && !memcmp(name, "rol-3d-", 7);
	for (size_t i = 7; is_share && i < len; i++)
		is_share = name[i] >= '0' && name[i] <= '9';
	*ctx = is_ctx || is_share;
	if (!is_ctx && !is_info && !is_stats && !is_share)
		return -ECONNREFUSED;
	memset(out, 0, sizeof *out);
	out->sun_family = AF_UNIX;
	AcquireSRWLockExclusive(&lock);
	int64_t r = -ECONNREFUSED;
	if (!setup())
		goto done;
	if (is_share) {
		snprintf(out->sun_path, sizeof out->sun_path, "%s\\share-%.*s", dir, (int)(len - 7), name + 7);
		r = 0;
	} else if (is_stats) {
		snprintf(out->sun_path, sizeof out->sun_path, "%s\\rol-3d-stats", dir);
		r = stats_listen(out->sun_path) ? 0 : -ECONNREFUSED;
	} else if (is_info) {
		snprintf(out->sun_path, sizeof out->sun_path, "%s\\rol-3d-info", dir);
		if (info && WaitForSingleObject(info, 0) == WAIT_TIMEOUT)
			r = 0;
		else {
			if (info)
				CloseHandle(info);
			info = start("--info", out->sun_path);
			r = info ? 0 : -ECONNREFUSED;
		}
	} else {
		unsigned n = __atomic_load_n(&next, __ATOMIC_RELAXED);
		snprintf(out->sun_path, sizeof out->sun_path, "%s\\ctx-%u", dir, n);
		HANDLE p = start("--serve", out->sun_path);
		if (p) {
			static bool said;
			if (!said)
				rw_log("3d: drawing with rowin-3d (process %lu)", GetProcessId(p));
			said = true;
			CloseHandle(p);	/* (the job keeps it; it ends when RISC OS closes the socket) */
			r = 0;
		}
	}
done:
	ReleaseSRWLockExclusive(&lock);
	return r;
}
