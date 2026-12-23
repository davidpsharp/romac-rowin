/*
 * appupdate.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of RoWin itself: the network and file side (win/kvm.c asks
 * the questions; the manifest is engine/appupdate.c; docs/developer/app-updates.md has
 * the design). As RoMac's apps/romac/appupdate.m:
 *
 *   check     https://davidsharp.com/romac-rowin/rowin-manifest.txt, read with Windows's
 *             curl.exe on a thread of its own; the answer posted to the window
 *   download  each url in turn, until one gives a file of the manifest's
 *             SHA-256 (BCrypt), into "RoWin-update" in RoWin's own folder
 *             (the same disc, so the swap is renames); unpacked there with
 *             Windows's tar.exe; it must hold RoWin.exe
 *   install   at the quit or a restart: each thing at the top of the new
 *             copy (RoWin.exe, resources, Licences, ...) goes
 *             in place of the old, which is renamed NAME.rowin-old first (a
 *             running .exe can be renamed, not replaced). Anything going
 *             wrong puts the old back. The restart is win/kvm.c's: the new
 *             RoWin.exe, which waits for this one to go.
 *   cleanup   at the next start: the .rowin-old things and RoWin-update
 *             deleted, and a rowin-3d.exe beside RoWin.exe once there's one
 *             in resources\ (0.1.538 and earlier kept it at the top)
 *
 * Not in place (win/kvm.c offers the download page instead) where RoWin's
 * folder can't be written (Program Files without admin).
 */
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "appupdate.h"
#include "appupdate_win.h"
#include "win.h"
#include "runway.h"

static wchar_t appdir[MAX_PATH];	/* RoWin.exe's folder */
static wchar_t stage[MAX_PATH];		/* appdir\RoWin-update */
static wchar_t ready_root[MAX_PATH];	/* the new copy's folder (holding RoWin.exe), once ready */
static volatile LONG busy;

static void dirs(void)
{
	if (appdir[0])
		return;
	GetModuleFileNameW(NULL, appdir, MAX_PATH);
	wchar_t *s = wcsrchr(appdir, L'\\');
	if (s)
		*s = 0;
	_snwprintf(stage, MAX_PATH, L"%ls\\RoWin-update", appdir);
}

static wchar_t *W8(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	wchar_t *w = malloc((size_t)n * sizeof *w);
	if (w)
		MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}

/* a folder and all in it */
static void rm_tree(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	if (a == INVALID_FILE_ATTRIBUTES)
		return;
	if (a & FILE_ATTRIBUTE_DIRECTORY) {
		wchar_t pat[MAX_PATH + 4];
		_snwprintf(pat, MAX_PATH + 4, L"%ls\\*", p);
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(pat, &fd);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
					continue;
				wchar_t c[MAX_PATH];
				_snwprintf(c, MAX_PATH, L"%ls\\%ls", p, fd.cFileName);
				rm_tree(c);
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
		RemoveDirectoryW(p);
	} else {
		SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
		DeleteFileW(p);
	}
}

/* a program, hidden, waited for; each half second meanwhile, tick(arg) */
static int run(wchar_t *line, void (*tick)(void *), void *arg)
{
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi;
	if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
		return -1;
	while (WaitForSingleObject(pi.hProcess, 500) == WAIT_TIMEOUT)
		if (tick)
			tick(arg);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return (int)code;
}

static const wchar_t *sys32(void)
{
	static wchar_t s[MAX_PATH];
	if (!s[0])
		GetSystemDirectoryW(s, MAX_PATH);
	return s;
}

/* curl.exe URL -> OUT */
static bool fetch(const char *url, const wchar_t *out, void (*tick)(void *), void *arg)
{
	wchar_t *u = W8(url), line[2400];
	if (!u)
		return false;
	DeleteFileW(out);
	_snwprintf(line, 2400, L"\"%ls\\curl.exe\" -fsSL --retry 2 --connect-timeout 20 -o \"%ls\" \"%ls\"", sys32(), out, u);
	free(u);
	return run(line, tick, arg) == 0;
}

static bool sha256_file(const wchar_t *p, char hex[65])
{
	HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return false;
	BCRYPT_ALG_HANDLE alg;
	BCRYPT_HASH_HANDLE hh;
	bool ok = false;
	if (!BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0)) {
		if (!BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0)) {
			static UCHAR buf[1 << 20];
			DWORD n;
			ok = true;
			while (ReadFile(f, buf, sizeof buf, &n, NULL) && n)
				if (BCryptHashData(hh, buf, n, 0))
					ok = false;
			UCHAR h[32];
			if (ok && !BCryptFinishHash(hh, h, 32, 0))
				for (int i = 0; i < 32; i++)
					snprintf(hex + 2 * i, 3, "%02x", h[i]);
			else
				ok = false;
			BCryptDestroyHash(hh);
		}
		BCryptCloseAlgorithmProvider(alg, 0);
	}
	CloseHandle(f);
	return ok;
}

static void post(HWND h, UINT msg, int kind, const struct appupdate *u, const char *why, int percent)
{
	struct au_result *r = calloc(1, sizeof *r);
	if (!r)
		return;
	r->kind = kind;
	r->percent = percent;
	if (u)
		r->u = *u;
	if (why)
		snprintf(r->why, sizeof r->why, "%s", why);
	if (!PostMessageW(h, msg, 0, (LPARAM)r))
		free(r);
}

const char *appupdate_win_cant_replace(void)
{
	dirs();
	wchar_t probe[MAX_PATH];
	_snwprintf(probe, MAX_PATH, L"%ls\\RoWin-write-test.tmp", appdir);
	HANDLE f = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return "RoWin can't change the folder it's in (in Program Files, say). Download the new version and put it in place of this one.";
	CloseHandle(f);
	return NULL;
}

/* ---- check ---- */

struct job {
	HWND h;
	UINT msg;
	bool user;
	struct appupdate u;
	const wchar_t *part;
};

static DWORD WINAPI check_thread(void *arg)
{
	struct job *j = arg;
	dirs();
	const char *mu = appupdate_manifest_url("RoWin");
	rw_log("update: checking %s", mu);
	wchar_t tmp[MAX_PATH], file[MAX_PATH];
	GetTempPathW(MAX_PATH, tmp);
	_snwprintf(file, MAX_PATH, L"%lsRoWin-manifest-%lu.txt", tmp, GetCurrentProcessId());
	char why[160] = "";
	bool got;
	if (!strncmp(mu, "file://", 7)) {
		/* (a test's manifest: file:///C:/... ) */
		wchar_t *src = W8(mu + 7 + (mu[7] == '/' ? 1 : 0));
		got = src && CopyFileW(src, file, FALSE);
		free(src);
	} else
		got = fetch(mu, file, NULL, NULL);
	struct appupdate u;
	int kind = AU_ERROR;
	if (!got)
		snprintf(why, sizeof why, "The list of versions (%s) couldn't be read.", mu);
	else {
		FILE *f = _wfopen(file, L"rb");
		static char text[64 << 10];
		size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
		if (f)
			fclose(f);
		text[n] = 0;
		char pw[128];
		if (!appupdate_parse(text, &u, pw, sizeof pw))
			snprintf(why, sizeof why, "The list of versions isn't right (%s).", pw);
		else
			kind = AU_FOUND;
	}
	DeleteFileW(file);
	if (kind == AU_ERROR)
		rw_log("update: %s", why);
	post(j->h, j->msg, kind, kind == AU_FOUND ? &u : NULL, why, j->user);
	free(j);
	InterlockedExchange(&busy, 0);
	return 0;
}

bool appupdate_win_check(HWND h, UINT msg, bool user)
{
	if (InterlockedCompareExchange(&busy, 1, 0))
		return false;
	struct job *j = calloc(1, sizeof *j);
	if (!j)
		return false;
	j->h = h, j->msg = msg, j->user = user;
	HANDLE t = CreateThread(NULL, 0, check_thread, j, 0, NULL);
	if (!t) {
		free(j);
		InterlockedExchange(&busy, 0);
		return false;
	}
	CloseHandle(t);
	return true;
}

/* ---- download ---- */

static void progress(void *arg)
{
	struct job *j = arg;
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (j->u.size > 0 && GetFileAttributesExW(j->part, GetFileExInfoStandard, &a)) {
		long long have = ((long long)a.nFileSizeHigh << 32) | a.nFileSizeLow;
		post(j->h, j->msg, AU_PROGRESS, NULL, NULL, (int)(have * 100 / j->u.size));
	}
}

/* the folder in DIR holding RoWin.exe: DIR itself, or one folder down (the
   zip's RoWin\) */
static bool find_root(const wchar_t *dir, wchar_t *out)
{
	wchar_t p[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\RoWin.exe", dir);
	if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
		wcscpy(out, dir);
		return true;
	}
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	bool found = false;
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.')
				continue;
			_snwprintf(p, MAX_PATH, L"%ls\\%ls\\RoWin.exe", dir, fd.cFileName);
			if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
				_snwprintf(out, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
				found = true;
			}
		} while (!found && FindNextFileW(h, &fd));
		FindClose(h);
	}
	return found;
}

static DWORD WINAPI download_thread(void *arg)
{
	struct job *j = arg;
	dirs();
	rm_tree(stage);
	CreateDirectoryW(stage, NULL);
	SetFileAttributesW(stage, FILE_ATTRIBUTE_HIDDEN);
	wchar_t zip[MAX_PATH], out[MAX_PATH];
	_snwprintf(zip, MAX_PATH, L"%ls\\download.zip", stage);
	_snwprintf(out, MAX_PATH, L"%ls\\new", stage);
	j->part = zip;
	bool right = false;
	for (int i = 0; i < j->u.nurls && !right; i++) {
		rw_log("update: downloading %s from %s", j->u.version, j->u.urls[i]);
		bool got;
		if (!strncmp(j->u.urls[i], "file://", 7)) {
			const char *p = j->u.urls[i] + 7;
			wchar_t *src = W8(p + (*p == '/' ? 1 : 0));
			got = src && CopyFileW(src, zip, FALSE);
			free(src);
		} else
			got = fetch(j->u.urls[i], zip, progress, j);
		char hex[65] = "";
		if (!got)
			rw_log("update: %s didn't come", j->u.urls[i]);
		else if (!sha256_file(zip, hex) || strcmp(hex, j->u.sha256))
			rw_log("update: %s isn't the file (SHA-256 %s)", j->u.urls[i], hex);
		else
			right = true;
	}
	const char *bad = NULL;
	if (!right)
		bad = "None of the places to download it from gave the right file. Try again later, or download it from davidsharp.com/romac-rowin.";
	else {
		CreateDirectoryW(out, NULL);
		wchar_t line[2400];
		_snwprintf(line, 2400, L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\"", sys32(), zip, out);
		if (run(line, NULL, NULL) != 0)
			bad = "The download couldn't be unpacked.";
		else if (!find_root(out, ready_root))
			bad = "The download has no RoWin.exe in it.";
		DeleteFileW(zip);
	}
	if (bad) {
		ready_root[0] = 0;
		rm_tree(stage);
		rw_log("update: failed: %s", bad);
		post(j->h, j->msg, AU_FAILED, &j->u, bad, 0);
	} else {
		char r8[MAX_PATH * 3];
		WideCharToMultiByte(CP_UTF8, 0, ready_root, -1, r8, sizeof r8, NULL, NULL);
		rw_log("update: %s ready at %s", j->u.version, r8);
		post(j->h, j->msg, AU_READY, &j->u, NULL, 100);
	}
	free(j);
	InterlockedExchange(&busy, 0);
	return 0;
}

bool appupdate_win_download(HWND h, UINT msg, const struct appupdate *u)
{
	if (ready_root[0] || InterlockedCompareExchange(&busy, 1, 0))
		return false;
	struct job *j = calloc(1, sizeof *j);
	if (!j)
		return false;
	j->h = h, j->msg = msg, j->u = *u;
	HANDLE t = CreateThread(NULL, 0, download_thread, j, 0, NULL);
	if (!t) {
		free(j);
		InterlockedExchange(&busy, 0);
		return false;
	}
	CloseHandle(t);
	return true;
}

bool appupdate_win_ready(void) { return ready_root[0] != 0; }
bool appupdate_win_busy(void) { return busy != 0; }

/* ---- install ---- */

bool appupdate_win_install(void)
{
	if (!ready_root[0])
		return false;
	dirs();
	risc3d_stop();	/* its players run from resources\, which is renamed */
	enum { MAXE = 64 };
	wchar_t names[MAXE][MAX_PATH];
	bool had_old[MAXE];
	int n = 0, done = 0;
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", ready_root);
	WIN32_FIND_DATAW fd;
	HANDLE fh = FindFirstFileW(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE)
		return false;
	do {
		if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && n < MAXE)
			wcscpy(names[n++], fd.cFileName);
	} while (FindNextFileW(fh, &fd));
	FindClose(fh);
	bool ok = true;
	for (; done < n; done++) {
		wchar_t dest[MAX_PATH], old[MAX_PATH], src[MAX_PATH];
		_snwprintf(dest, MAX_PATH, L"%ls\\%ls", appdir, names[done]);
		_snwprintf(old, MAX_PATH, L"%ls\\%ls.rowin-old", appdir, names[done]);
		_snwprintf(src, MAX_PATH, L"%ls\\%ls", ready_root, names[done]);
		rm_tree(old);
		had_old[done] = GetFileAttributesW(dest) != INVALID_FILE_ATTRIBUTES;
		if (had_old[done] && !MoveFileExW(dest, old, 0)) {
			rw_log("update: couldn't move the old %ls aside (%lu)", names[done], GetLastError());
			ok = false;
			break;
		}
		if (!MoveFileExW(src, dest, 0)) {
			rw_log("update: couldn't put the new %ls in place (%lu)", names[done], GetLastError());
			if (had_old[done])
				MoveFileExW(old, dest, 0);
			ok = false;
			break;
		}
	}
	if (!ok) {
		/* the old back, as it was */
		while (done-- > 0) {
			wchar_t dest[MAX_PATH], old[MAX_PATH], src[MAX_PATH];
			_snwprintf(dest, MAX_PATH, L"%ls\\%ls", appdir, names[done]);
			_snwprintf(old, MAX_PATH, L"%ls\\%ls.rowin-old", appdir, names[done]);
			_snwprintf(src, MAX_PATH, L"%ls\\%ls", ready_root, names[done]);
			MoveFileExW(dest, src, 0);
			if (had_old[done])
				MoveFileExW(old, dest, 0);
		}
		ready_root[0] = 0;
		rm_tree(stage);
		rw_log("update: the old version kept");
		return false;
	}
	ready_root[0] = 0;
	rw_log("update: the new version is in place (%d things)", n);
	return true;
}

void appupdate_win_cleanup(void)
{
	dirs();
	rm_tree(stage);
	/* the 3D player was beside RoWin.exe up to 0.1.538; an update leaves
	   the old one there, unused once the new one is in resources\ */
	wchar_t top[MAX_PATH], inres[MAX_PATH];
	_snwprintf(top, MAX_PATH, L"%ls\\rowin-3d.exe", appdir);
	_snwprintf(inres, MAX_PATH, L"%ls\\resources\\rowin-3d.exe", appdir);
	if (GetFileAttributesW(inres) != INVALID_FILE_ATTRIBUTES && DeleteFileW(top))
		rw_log("update: the old 3D player beside RoWin.exe deleted");
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*.rowin-old", appdir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int n = 0;
	do {
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\%ls", appdir, fd.cFileName);
		rm_tree(p);
		n++;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	rw_log("update: the last version's files deleted (%d)", n);
}
