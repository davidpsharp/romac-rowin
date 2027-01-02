/*
 * cmd.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Windows commands for RISC OS (*Linux, *LinuxUser, *IXRun, RiSH's
 * terminal), as mac/cmd.c serves them on macOS.
 *
 * RISC OS on Linux's rol-cmd runs commands for RISC OS through files in
 * /riscos/cmd: RISC OS writes NAME.req (the command line, after header
 * lines), and gets the output in NAME.out and the exit status in NAME.rc;
 * NAME.kill stops it. A request starting "@tty COLUMNS ROWS [TERM]" gets a
 * terminal: NAME.in is typed into it, what it shows goes on the end of
 * NAME.out, NAME.size resizes it (NAME.trim, how much RISC OS has read, is
 * taken and ignored). With no command a terminal job is an interactive
 * shell. "@user", "@password" and the like are taken as on macOS: commands
 * run as the Windows user running RoWin, and a password is given a token.
 *
 * Here a command runs through cmd.exe /c, with no window, in the user's
 * home folder, with Windows's environment less RoWin's own variables. A
 * terminal is a Windows pseudo console (ConPTY, Windows 10 1809 and later),
 * whose output is VT text as a Linux terminal's is, running PowerShell or
 * Command Prompt, as chosen in RoWin's window menu (RUNWAY_SHELL: another
 * command line). Requests are looked for every
 * 100 ms, a terminal's traffic carried every 10 ms while there is one.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "host.h"
#include "win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

typedef void *HPCON_;
static HRESULT (WINAPI *create_pc)(COORD, HANDLE, HANDLE, DWORD, HPCON_ *);
static HRESULT (WINAPI *resize_pc)(HPCON_, COORD);
static void (WINAPI *close_pc)(HPCON_);

#define MAXJOBS 16

static wchar_t dir[MAX_PATH];
static struct job {
	HANDLE proc;
	char name[64];
	HPCON_ pc;		/* a terminal job's pseudo console */
	HANDLE to_pc, from_pc;	/* its input (ours to write) and output (ours to read) */
	HANDLE out;		/* NAME.out, a terminal's output appended */
	uint64_t inpos;		/* how much of NAME.in has been typed */
	bool killed;
} jobs[MAXJOBS];
static wchar_t *child_env;	/* the commands' environment block */

static void wpath(wchar_t *p, size_t n, const char *name, const char *ext)
{
	_snwprintf(p, n, L"%ls\\%hs.%hs", dir, name, ext);
}

/* Updates' command (apt-get through stdbuf, or "" for "@info") as RoWin's
   updater's command line: RoWin.exe --rowin-update DATA WHAT; false if it
   isn't one of Updates' or RoWin has no updates folder (not started as the
   app) */
static bool updates_line(const char *req, wchar_t *out, size_t n)
{
	static const char apt[] = "stdbuf -oL -eL apt-get -o APT::Status-Fd=1 ";
	const char *root = rw_getenv("RUNWAY_ROOT");
	if (!root || !*root)
		return false;
	wchar_t data[MAX_PATH], u[MAX_PATH + 16], exe[MAX_PATH];
	MultiByteToWideChar(CP_UTF8, 0, root, -1, data, MAX_PATH);
	for (wchar_t *p = data; *p; p++)
		if (*p == L'/')
			*p = L'\\';
	_snwprintf(u, MAX_PATH + 16, L"%ls\\updates", data);
	DWORD a = GetFileAttributesW(u);
	if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
		return false;
	char what[96];
	if (!*req)
		strcpy(what, "info");
	else if (strncmp(req, apt, sizeof apt - 1))
		return false;
	else if (strstr(req, "full-upgrade"))
		strcpy(what, "install");
	else if (!strncmp(req + sizeof apt - 1, "update", 6))
		strcpy(what, "check");
	else {
		const char *v = strstr(req, " riscos-rom=");
		if (!v)
			return false;
		v += 12;
		size_t l = strcspn(v, " \t\r\n&;|");
		if (!l || l > 64 || strspn(v, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.+~:-") < l)
			return false;
		snprintf(what, sizeof what, "rollback %.*s", (int)l, v);
	}
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	_snwprintf(out, n, L"\"%ls\" --rowin-update \"%ls\" %hs", exe, data, what);
	return true;
}

static void write_file(const char *name, const char *ext, const char *text)
{
	wchar_t p[MAX_PATH], tmp[MAX_PATH + 8];
	wpath(p, MAX_PATH, name, ext);
	_snwprintf(tmp, MAX_PATH + 8, L"%ls.tmp", p);
	HANDLE f = CreateFileW(tmp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	DWORD w;
	WriteFile(f, text, (DWORD)strlen(text), &w, NULL);
	CloseHandle(f);
	MoveFileExW(tmp, p, MOVEFILE_REPLACE_EXISTING);
}

static void answer(const char *name, int rc)
{
	char t[16];
	snprintf(t, sizeof t, "%d\n", rc);
	write_file(name, "rc", t);
}

/* "NAME.EXT" or "NAME.EXT,xxx" (RISC OS's file type) -> NAME */
static bool job_name(const char *f, const char *ext, char *name, size_t n)
{
	const char *e = strrchr(f, '.');
	size_t el = strlen(ext);
	if (!e || strncmp(e + 1, ext, el) || (e[1 + el] && e[1 + el] != ','))
		return false;
	size_t l = (size_t)(e - f);
	if (!l || l >= n)
		return false;
	memcpy(name, f, l);
	name[l] = 0;
	return true;
}

/* Windows's environment without RoWin's own variables (RISC_OS_, RUNWAY_,
   ROMAC_, ROL_), as a block for CreateProcessW */
static void make_env(void)
{
	wchar_t *all = GetEnvironmentStringsW();
	size_t n = 0;
	for (wchar_t *e = all; *e; e += wcslen(e) + 1)
		n += wcslen(e) + 1;
	child_env = calloc(n + 2, sizeof(wchar_t));
	wchar_t *o = child_env;
	for (wchar_t *e = all; *e; e += wcslen(e) + 1) {
		if (!wcsncmp(e, L"RISC_OS_", 8) || !wcsncmp(e, L"RUNWAY_", 7) || !wcsncmp(e, L"ROMAC_", 6) ||
		    !wcsncmp(e, L"ROL_", 4) || !wcsncmp(e, L"TERM=", 5))
			continue;
		size_t l = wcslen(e) + 1;
		memcpy(o, e, l * sizeof(wchar_t));
		o += l;
	}
	*o = 0;
	FreeEnvironmentStringsW(all);
}

/* the shell for a terminal: RoWin's window menu keeps the choice in
   HKCU\Software\RoWin RiSHShell (0 PowerShell, 1 Command Prompt) */
static DWORD shell_choice(void)
{
	DWORD v = 0, sz = sizeof v;
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"RiSHShell", RRF_RT_REG_DWORD, NULL, &v, &sz))
		return 0;
	return v;
}

static void home_dir(wchar_t *h, size_t n)
{
	if (!GetEnvironmentVariableW(L"USERPROFILE", h, (DWORD)n))
		wcscpy(h, L"C:\\");
}

/* the folder the next terminal's shell starts in, once (RoWin's Alt+Menu
   "Open RiSH here" on a Filer window, UTF-8), if asked for in the last
   15 s; else the home folder */
static SRWLOCK tty_dir_lock = SRWLOCK_INIT;
static char tty_dir[MAX_PATH * 3];
static ULONGLONG tty_dir_at;

void cmd_tty_dir(const char *host_dir)
{
	AcquireSRWLockExclusive(&tty_dir_lock);
	snprintf(tty_dir, sizeof tty_dir, "%s", host_dir ? host_dir : "");
	tty_dir_at = GetTickCount64();
	ReleaseSRWLockExclusive(&tty_dir_lock);
}

static bool tty_dir_take(wchar_t *out, size_t n)
{
	bool got = false;
	AcquireSRWLockExclusive(&tty_dir_lock);
	if (tty_dir[0] && GetTickCount64() - tty_dir_at <= 15000)
		got = MultiByteToWideChar(CP_UTF8, 0, tty_dir, -1, out, (int)n) > 0 &&
		      (GetFileAttributesW(out) & (FILE_ATTRIBUTE_DIRECTORY | 0x80000000u)) == FILE_ATTRIBUTE_DIRECTORY;
	tty_dir[0] = 0;
	ReleaseSRWLockExclusive(&tty_dir_lock);
	return got;
}

/* a terminal job's traffic */
static void pump(struct job *j)
{
	char buf[8192];
	DWORD avail = 0, got;
	while (j->from_pc && PeekNamedPipe(j->from_pc, NULL, 0, NULL, &avail, NULL) && avail) {
		if (!ReadFile(j->from_pc, buf, avail < sizeof buf ? avail : sizeof buf, &got, NULL) || !got)
			break;
		DWORD w;
		if (j->out != INVALID_HANDLE_VALUE)
			WriteFile(j->out, buf, got, &w, NULL);
	}
	wchar_t ip[MAX_PATH];
	wpath(ip, MAX_PATH, j->name, "in");
	HANDLE f = CreateFileW(ip, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	LARGE_INTEGER sz;
	if (GetFileSizeEx(f, &sz) && (uint64_t)sz.QuadPart > j->inpos) {
		OVERLAPPED ov = { .Offset = (DWORD)j->inpos, .OffsetHigh = (DWORD)(j->inpos >> 32) };
		if (ReadFile(f, buf, sizeof buf, &got, &ov) && got) {
			DWORD w;
			if (WriteFile(j->to_pc, buf, got, &w, NULL))
				j->inpos += w;
		}
	}
	CloseHandle(f);
}

static void start(const wchar_t *file, const char *name)
{
	int slot = -1;
	for (int i = 0; i < MAXJOBS && slot < 0; i++)
		if (!jobs[i].proc)
			slot = i;
	if (slot < 0)
		return;
	wchar_t rp[MAX_PATH];
	_snwprintf(rp, MAX_PATH, L"%ls\\%ls", dir, file);
	HANDLE f = CreateFileW(rp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	char cmd[8192];
	DWORD n = 0;
	ReadFile(f, cmd, sizeof cmd - 1, &n, NULL);
	CloseHandle(f);
	DeleteFileW(rp);
	cmd[n] = 0;
	char *req = cmd, term[32] = "";
	bool tty = false;
	unsigned cols = 80, rows = 25;
	if (!strncmp(req, "@tty", 4) && (req[4] == ' ' || req[4] == '\n' || req[4] == '\r')) {
		tty = true;
		sscanf(req + 4, "%u %u %31[A-Za-z0-9+-]", &cols, &rows, term);
		if (cols < 20 || cols > 500)
			cols = 80;
		if (rows < 5 || rows > 300)
			rows = 25;
		char *nl = strchr(req, '\n');
		req = nl ? nl + 1 : req + strlen(req);
	}
	/* Configure's Updates: "@info" and its apt-get commands go to RoWin's
	   updater (win/update.c), as RoMac's go to tools/runway-update */
	wchar_t uline[2400];
	bool upd = false;
	if (!strncmp(req, "@info", 5) && (!req[5] || req[5] == '\n' || req[5] == '\r')) {
		if (!updates_line("", uline, 2400)) {
			write_file(name, "out", "RoWin: RISC OS on Linux's packages aren't used here.\n"
						 "RISC OS and its disc come with RoWin; Windows Update keeps Windows up to date.\n");
			answer(name, 0);
			return;
		}
		upd = true;
	}
	bool gave_password = false;
	while (*req == '@') {
		char *e = strchr(req, '\n');
		if (!strncmp(req, "@password ", 10) || !strncmp(req, "@newpassword ", 13))
			gave_password = true;
		req = e ? e + 1 : req + strlen(req);
	}
	if (gave_password)
		write_file(name, "tok", "rowin\n");
	size_t rl = strlen(req);
	while (rl > 0 && (req[rl - 1] == '\n' || req[rl - 1] == '\r'))
		req[--rl] = 0;
	/* its install's first pass looks for a newer Linux side and Updates, to
	   install those two alone: exit status 3 says neither has one, and it
	   sends the whole install (full-upgrade), which does them all here. (A
	   Mac's shell gives 3 by itself, having no apt; cmd.exe can't read it) */
	if (!tty && !strncmp(req, "apt list --upgradable ", 22) && updates_line("", uline, 2400)) {
		write_file(name, "out", "");
		rw_log("cmd: %s: Updates: its first pass has nothing to do", name);
		answer(name, 3);
		return;
	}
	if (!upd && !tty && !strncmp(req, "stdbuf ", 7)) {
		if (!updates_line(req, uline, 2400)) {
			write_file(name, "out", "RoWin can't do that update from here.\n");
			rw_log("cmd: %s: an Updates command RoWin doesn't know", name);
			answer(name, 1);
			return;
		}
		upd = true;
	}
	if (!*req && !tty && !upd) {
		answer(name, 0);
		return;
	}

	/* the command line: cmd.exe /c COMMAND, or for a terminal with no
	   command, the shell */
	wchar_t wcmd[8192], line[8400], home[MAX_PATH];
	MultiByteToWideChar(CP_UTF8, 0, req, -1, wcmd, 8192);
	if (upd) {
		wcscpy(line, uline);
		rw_log("cmd: %s: Updates: %ls", name, uline);
	} else if (*req)
		_snwprintf(line, 8400, L"cmd.exe /d /s /c \"%ls\"", wcmd);
	else {
		const char *sh = rw_getenv("RUNWAY_SHELL");
		if (sh && *sh)
			MultiByteToWideChar(CP_UTF8, 0, sh, -1, line, 8400);
		else if (shell_choice() == 1)
			wcscpy(line, L"cmd.exe");
		else
			wcscpy(line, L"powershell.exe -NoLogo");
	}
	if (!tty || !tty_dir_take(home, MAX_PATH))
		home_dir(home, MAX_PATH);
	wchar_t op[MAX_PATH];
	wpath(op, MAX_PATH, name, "out");
	DeleteFileW(op);
	SECURITY_ATTRIBUTES inh = { sizeof inh, NULL, TRUE };
	HANDLE out = CreateFileW(op, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				 tty ? NULL : &inh, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	PROCESS_INFORMATION pi;
	struct job j = { .out = out };
	snprintf(j.name, sizeof j.name, "%s", name);
	BOOL ok;
	if (tty) {
		HANDLE in_r, in_w, out_r, out_w;
		if (!create_pc || !CreatePipe(&in_r, &in_w, NULL, 0) || !CreatePipe(&out_r, &out_w, NULL, 0)) {
			CloseHandle(out);
			answer(name, 127);
			return;
		}
		COORD sz = { (SHORT)cols, (SHORT)rows };
		HRESULT hr = create_pc(sz, in_r, out_w, 0, &j.pc);
		CloseHandle(in_r);
		CloseHandle(out_w);
		if (FAILED(hr)) {
			CloseHandle(in_w);
			CloseHandle(out_r);
			CloseHandle(out);
			answer(name, 127);
			return;
		}
		j.to_pc = in_w;
		j.from_pc = out_r;
		SIZE_T asz = 0;
		InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
		LPPROC_THREAD_ATTRIBUTE_LIST al = malloc(asz);
		InitializeProcThreadAttributeList(al, 1, 0, &asz);
		UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, j.pc, sizeof j.pc, NULL, NULL);
		/* no standard handles of its own: else it takes RoWin's (when
		   they're redirected) instead of the pseudo console's */
		STARTUPINFOEXW si = { .StartupInfo = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES } };
		si.lpAttributeList = al;
		ok = CreateProcessW(NULL, line, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
				    child_env, home, &si.StartupInfo, &pi);
		DeleteProcThreadAttributeList(al);
		free(al);
	} else {
		HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inh, OPEN_EXISTING, 0, NULL);
		STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = nul, .hStdOutput = out,
				    .hStdError = out };
		ok = CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, child_env, home,
				    &si, &pi);
		CloseHandle(nul);
		CloseHandle(out);
		j.out = INVALID_HANDLE_VALUE;
	}
	if (!ok) {
		rw_log("commands: can't run %ls (%lu)", line, GetLastError());
		if (j.pc)
			close_pc(j.pc);
		if (j.to_pc)
			CloseHandle(j.to_pc);
		if (j.from_pc)
			CloseHandle(j.from_pc);
		if (j.out != INVALID_HANDLE_VALUE)
			CloseHandle(j.out);
		answer(name, 127);
		return;
	}
	CloseHandle(pi.hThread);
	j.proc = pi.hProcess;
	jobs[slot] = j;
}

static void finish(struct job *j)
{
	DWORD code = 0;
	GetExitCodeProcess(j->proc, &code);
	if (j->pc) {
		pump(j);
		close_pc(j->pc);	/* (ends what's left of the terminal's output) */
		pump(j);
		CloseHandle(j->to_pc);
		CloseHandle(j->from_pc);
		wchar_t ip[MAX_PATH];
		wpath(ip, MAX_PATH, j->name, "in");
		DeleteFileW(ip);
	}
	if (j->out != INVALID_HANDLE_VALUE)
		CloseHandle(j->out);
	CloseHandle(j->proc);
	answer(j->name, j->killed ? 128 + 9 : (int)(code & 255));
	memset(j, 0, sizeof *j);
	j->out = INVALID_HANDLE_VALUE;
}

static void reap(void)
{
	for (int i = 0; i < MAXJOBS; i++)
		if (jobs[i].proc && WaitForSingleObject(jobs[i].proc, 0) == WAIT_OBJECT_0)
			finish(&jobs[i]);
}

static struct job *job_named(const char *name)
{
	for (int i = 0; i < MAXJOBS; i++)
		if (jobs[i].proc && !strcmp(jobs[i].name, name))
			return &jobs[i];
	return NULL;
}

static void request(const wchar_t *file, const char *name, int what)
{
	wchar_t rp[MAX_PATH];
	_snwprintf(rp, MAX_PATH, L"%ls\\%ls", dir, file);
	char t[64] = "";
	HANDLE f = CreateFileW(rp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f != INVALID_HANDLE_VALUE) {
		DWORD n = 0;
		ReadFile(f, t, sizeof t - 1, &n, NULL);
		t[n] = 0;
		/* a size seen as it's made, before its numbers are in it: left
		   for the next look (for up to a second) */
		FILETIME made, now;
		unsigned c0, r0;
		GetSystemTimeAsFileTime(&now);
		if (what == 1 && sscanf(t, "%u %u", &c0, &r0) != 2 && GetFileTime(f, &made, NULL, NULL) &&
		    ((ULARGE_INTEGER){ .LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime }).QuadPart -
				    ((ULARGE_INTEGER){ .LowPart = made.dwLowDateTime, .HighPart = made.dwHighDateTime }).QuadPart <
			    10000000ull) {
			CloseHandle(f);
			return;
		}
		CloseHandle(f);
	}
	DeleteFileW(rp);
	struct job *j = job_named(name);
	if (!j)
		return;
	if (what == 0) {	/* kill */
		j->killed = true;
		TerminateProcess(j->proc, 137);
	} else if (what == 1 && j->pc) {	/* size */
		unsigned cols = 0, rows = 0;
		if (sscanf(t, "%u %u", &cols, &rows) == 2 && cols >= 20 && cols <= 500 && rows >= 5 && rows <= 300)
		{
			HRESULT r = resize_pc(j->pc, (COORD){ (SHORT)cols, (SHORT)rows });
			rw_log("cmd: %s resized to %ux%u (%#lx)", name, cols, rows, (unsigned long)r);
		}
	}
	/* (trim: Windows keeps the file as it is) */
}

static void sweep(void)
{
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	uint64_t t_now = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
	do {
		if (fd.cFileName[0] == L'.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		char f8[MAX_PATH * 3], name[64];
		WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, f8, sizeof f8, NULL, NULL);
		if (job_name(f8, "req", name, sizeof name))
			start(fd.cFileName, name);
		else if (job_name(f8, "kill", name, sizeof name))
			request(fd.cFileName, name, 0);
		else if (job_name(f8, "size", name, sizeof name))
			request(fd.cFileName, name, 1);
		else if (job_name(f8, "trim", name, sizeof name))
			request(fd.cFileName, name, 2);
		else {
			uint64_t t = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
			if (t_now > t && t_now - t > 864000000000ull) {	/* a day old */
				wchar_t p[MAX_PATH];
				_snwprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
				DeleteFileW(p);
			}
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static void *watch(void *arg)
{
	(void)arg;
	for (unsigned tick = 0;; tick++) {
		int ttys = 0;
		for (int i = 0; i < MAXJOBS; i++)
			if (jobs[i].proc && jobs[i].pc) {
				pump(&jobs[i]);
				ttys++;
			}
		reap();
		if (!ttys || tick % 10 == 0)
			sweep();
		Sleep(ttys ? 10 : 100);
	}
	return NULL;
}

void cmd_win_init(const char *root)
{
	if (rw_getenv("RUNWAY_NO_COMMANDS") || !root || !*root)
		return;
	wchar_t r[MAX_PATH];
	MultiByteToWideChar(CP_UTF8, 0, root, -1, r, MAX_PATH);
	_snwprintf(dir, MAX_PATH, L"%ls\\riscos", r);
	CreateDirectoryW(dir, NULL);
	wcscat(dir, L"\\cmd");
	CreateDirectoryW(dir, NULL);
	HMODULE k = GetModuleHandleW(L"kernel32.dll");
	create_pc = (HRESULT (WINAPI *)(COORD, HANDLE, HANDLE, DWORD, HPCON_ *))(void *)GetProcAddress(k, "CreatePseudoConsole");
	resize_pc = (HRESULT (WINAPI *)(HPCON_, COORD))(void *)GetProcAddress(k, "ResizePseudoConsole");
	close_pc = (void (WINAPI *)(HPCON_))(void *)GetProcAddress(k, "ClosePseudoConsole");
	for (int i = 0; i < MAXJOBS; i++)
		jobs[i].out = INVALID_HANDLE_VALUE;
	make_env();
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}
