/*
 * app.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RoWin as an app: started with no arguments (a double-click, the Start
 * menu), it sets RISC OS up as RoMac's launcher (apps/romac/romac) does on
 * the Mac, then boots it in the window.
 *
 *   resources  next to the program: resources\ (RISCOS.IMG, nv.bin, hd4,
 *              native\NativeBoot,feb and NativeSupport,ffa), or, in the
 *              source tree, the repo's assets\
 *   data       %LOCALAPPDATA%\RoWin (RUNWAY_DATA instead): the guest's /,
 *              with riscos\HardDisc4 (IXFS:$.riscos.HardDisc4, as on RoMac;
 *              copied from the resources' hd4 the first time), opt\riscos (the native files, kept current), tmp,
 *              etc, nv.bin (RISC OS's settings, the first time) and
 *              rowin.log (what RoWin and RISC OS's console say)
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include "host.h"
#include "win.h"
#include "display.h"
#include <time.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void to_u8(const wchar_t *w, char *out, size_t n)
{
	if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL))
		out[0] = 0;
	for (char *p = out; *p; p++)
		if (*p == '\\')
			*p = '/';
}

static bool exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

/* a folder copied, with everything in it (what's there already is kept) */
static unsigned copy_tree(const wchar_t *from, const wchar_t *to)
{
	unsigned n = 0;
	CreateDirectoryW(to, NULL);
	wchar_t pat[MAX_PATH * 2];
	_snwprintf(pat, MAX_PATH * 2, L"%ls\\*", from);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t a[MAX_PATH * 2], b[MAX_PATH * 2];
		_snwprintf(a, MAX_PATH * 2, L"%ls\\%ls", from, fd.cFileName);
		_snwprintf(b, MAX_PATH * 2, L"%ls\\%ls", to, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			n += copy_tree(a, b);
		else if (CopyFileW(a, b, TRUE))
			n++;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return n;
}

static void remove_tree(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	if (a == INVALID_FILE_ATTRIBUTES)
		return;
	if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
		SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
		DeleteFileW(p);
		return;
	}
	wchar_t pat[MAX_PATH * 2];
	_snwprintf(pat, MAX_PATH * 2, L"%ls\\*", p);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
				continue;
			wchar_t q[MAX_PATH * 2];
			_snwprintf(q, MAX_PATH * 2, L"%ls\\%ls", p, fd.cFileName);
			remove_tree(q);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(p);
}

/* RoWin's changes to HardDisc4 (hd4-overlay: the package's, or in the
   source tree apps\rowin\hd4-overlay), laid over the disc at each start as
   RoMac's launcher does, so a newer disc keeps them:
     always\  RoWin's own (the !RoWin task, its boot task): replaced each
              time, an application ('!' folder other than !Boot) whole
     once\    defaults the user may change: each copied once, noted in
              hd4-overlay-done, never again (one deleted stays deleted)
   Names starting with '.' are left out. */
static void overlay(bool always, const wchar_t *from, const wchar_t *to, const char *rel, const wchar_t *done)
{
	wchar_t pat[MAX_PATH * 2];
	_snwprintf(pat, MAX_PATH * 2, L"%ls\\*", from);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		if (fd.cFileName[0] == L'.')
			continue;
		wchar_t f[MAX_PATH * 2], t[MAX_PATH * 2];
		char r[1024], nm[512];
		_snwprintf(f, MAX_PATH * 2, L"%ls\\%ls", from, fd.cFileName);
		_snwprintf(t, MAX_PATH * 2, L"%ls\\%ls", to, fd.cFileName);
		WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, nm, sizeof nm, NULL, NULL);
		snprintf(r, sizeof r, "%s/%s", rel, nm);
		bool dir = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
		if (dir && (fd.cFileName[0] != L'!' || !wcscmp(fd.cFileName, L"!Boot"))) {
			CreateDirectoryW(t, NULL);
			overlay(always, f, t, r, done);
		} else if (always) {
			remove_tree(t);
			if (dir)
				copy_tree(f, t);
			else
				CopyFileW(f, t, FALSE);
		} else {
			/* once: unless done before (a line of hd4-overlay-done) */
			char *list = NULL;
			HANDLE df = CreateFileW(done, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
			if (df != INVALID_HANDLE_VALUE) {
				DWORD sz = GetFileSize(df, NULL), got = 0;
				list = calloc(1, sz + 3);
				list[0] = '\n';
				ReadFile(df, list + 1, sz, &got, NULL);
				CloseHandle(df);
			}
			char line[1030], want[1032];
			snprintf(line, sizeof line, "%s\n", r);
			snprintf(want, sizeof want, "\n%s", line);
			bool seen = list && strstr(list, want);
			free(list);
			if (seen)
				continue;
			if (dir && !exists(t))
				copy_tree(f, t);
			else if (!dir)
				CopyFileW(f, t, TRUE);
			df = CreateFileW(done, FILE_APPEND_DATA, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			if (df != INVALID_HANDLE_VALUE) {
				DWORD put;
				WriteFile(df, line, (DWORD)strlen(line), &put, NULL);
				CloseHandle(df);
			}
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static void hd4_overlay(const wchar_t *exe, const wchar_t *res, const wchar_t *data)
{
	wchar_t ov[MAX_PATH], hd4[MAX_PATH], p[MAX_PATH], done[MAX_PATH];
	_snwprintf(hd4, MAX_PATH, L"%ls\\riscos\\HardDisc4", data);
	_snwprintf(p, MAX_PATH, L"%ls\\!Boot", hd4);
	if (!exists(p))
		return;
	_snwprintf(ov, MAX_PATH, L"%ls\\hd4-overlay", res);
	bool tree = !exists(ov);	/* a build folder in the source tree */
	if (tree)
		_snwprintf(ov, MAX_PATH, L"%ls\\..\\apps\\rowin\\hd4-overlay", exe);
	if (!exists(ov))
		return;
	_snwprintf(done, MAX_PATH, L"%ls\\hd4-overlay-done", data);
	_snwprintf(p, MAX_PATH, L"%ls\\always", ov);
	overlay(true, p, hd4, "", done);
	_snwprintf(p, MAX_PATH, L"%ls\\once", ov);
	overlay(false, p, hd4, "", done);
	/* !RoWin's !Run and !RunImage are RoMac's (the package carries them) */
	if (tree) {
		static const wchar_t *const shared[] = { L"!Run,feb", L"!RunImage,ffb" };
		for (int i = 0; i < 2; i++) {
			wchar_t f[MAX_PATH], t[MAX_PATH];
			_snwprintf(f, MAX_PATH, L"%ls\\..\\apps\\romac\\hd4-overlay\\always\\!Boot\\Resources\\!RoMac\\%ls", exe,
				   shared[i]);
			_snwprintf(t, MAX_PATH, L"%ls\\!Boot\\Resources\\!RoWin\\%ls", hd4, shared[i]);
			CopyFileW(f, t, FALSE);
		}
	}
	rw_log("RoWin: HardDisc4's overlay laid (%ls)", ov);
}

/* David's packages (davidsharp.com/riscos/pkg) among PackMan's sources: a
   line added to the user's own list in HardDisc4.!Boot.Choices.PackMan
   (kept, not replaced), once, noted in hd4-overlay-done, so a source the user
   removes stays removed. With no list yet, the disc's own first. As RoMac's
   launcher (apps/romac/romac). */
static void packman_source(const wchar_t *res, const wchar_t *data)
{
	static const char src[] = "https://davidsharp.com/riscos/pkg", mark[] = "packman-source https://davidsharp.com/riscos/pkg\n";
	wchar_t done[MAX_PATH], pm[MAX_PATH], p[MAX_PATH];
	_snwprintf(done, MAX_PATH, L"%ls\\hd4-overlay-done", data);
	_snwprintf(pm, MAX_PATH, L"%ls\\riscos\\HardDisc4\\!Boot\\Choices\\PackMan\\Sources,fff", data);
	FILE *f = _wfopen(done, L"rb");
	char line[600];
	bool seen = false;
	while (f && !seen && fgets(line, sizeof line, f))
		seen = !strncmp(line, mark, sizeof mark - 2) && (line[sizeof mark - 2] == '\n' || line[sizeof mark - 2] == '\r' ||
								 !line[sizeof mark - 2]);
	if (f)
		fclose(f);
	if (seen)
		return;
	if (!exists(pm)) {
		/* (or with its type kept another way) */
		_snwprintf(p, MAX_PATH, L"%ls\\riscos\\HardDisc4\\!Boot\\Choices\\PackMan\\Sources", data);
		if (exists(p))
			wcscpy(pm, p);
	}
	if (!exists(pm)) {
		_snwprintf(p, MAX_PATH, L"%ls\\hd4\\!Boot\\Choices\\PackMan\\Sources,fff", res);
		_snwprintf(done, MAX_PATH, L"%ls\\riscos\\HardDisc4\\!Boot\\Choices\\PackMan", data);
		CreateDirectoryW(done, NULL);
		CopyFileW(p, pm, TRUE);
		_snwprintf(done, MAX_PATH, L"%ls\\hd4-overlay-done", data);
	}
	/* already there? and does it end in a line end? */
	bool have = false, nl = true, any = false;
	f = _wfopen(pm, L"rb");
	if (f) {
		int c, last = '\n';
		while (fgets(line, sizeof line, f))
			if (strstr(line, src))
				have = true;
		fseek(f, 0, SEEK_END);
		if (ftell(f) > 0) {
			any = true;
			fseek(f, -1, SEEK_END);
			if ((c = fgetc(f)) != EOF)
				last = c;
		}
		nl = last == '\n';
		fclose(f);
	}
	if (!have && (f = _wfopen(pm, L"ab"))) {
		if (!any)
			fputs("# Sources written by PackMan\n", f);
		else if (!nl)
			fputc('\n', f);
		fprintf(f, "pkg %s\n", src);
		fclose(f);
		rw_log("RoWin: %s added to PackMan's sources", src);
	}
	if ((f = _wfopen(done, L"ab"))) {
		fputs(mark, f);
		fclose(f);
	}
}

/* a file read whole, NUL-terminated, or NULL */
static char *slurp(const wchar_t *p)
{
	FILE *f = _wfopen(p, L"rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
	if (b) {
		n = (long)fread(b, 1, (size_t)n, f);
		b[n] = 0;
	}
	fclose(f);
	return b;
}

/* a folder called name in dir or below it, down to depth levels */
static bool find_dir(const wchar_t *dir, const wchar_t *name, int depth)
{
	wchar_t pat[MAX_PATH * 2];
	_snwprintf(pat, MAX_PATH * 2, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	bool found = false;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
		    !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		if (!_wcsicmp(fd.cFileName, name))
			found = true;
		else if (depth > 1) {
			wchar_t sub[MAX_PATH * 2];
			_snwprintf(sub, MAX_PATH * 2, L"%ls\\%ls", dir, fd.cFileName);
			found = find_dir(sub, name, depth - 1);
		}
	} while (!found && FindNextFileW(h, &fd));
	FindClose(h);
	return found;
}

/* PackMan's Status or Selected in folder pk: the plain name once PackMan
   has saved it, else with its type (",fff"); false if neither is there */
static bool pkg_list(const wchar_t *pk, const wchar_t *name, wchar_t *out)
{
	_snwprintf(out, MAX_PATH, L"%ls\\%ls", pk, name);
	if (exists(out))
		return true;
	_snwprintf(out, MAX_PATH, L"%ls\\%ls,fff", pk, name);
	return exists(out);
}

/* field n (from 0) of a tab-separated line [s, e), copied into out */
static void pkg_field(const char *s, const char *e, int n, char *out, size_t size)
{
	for (; n > 0 && s < e; s++)
		if (*s == '\t')
			n--;
	size_t l = 0;
	while (s < e && *s != '\t' && l + 1 < size)
		out[l++] = *s++;
	out[l] = 0;
}

/* the end of the line starting at s (its '\n', '\r' or NUL) */
static const char *line_end(const char *s)
{
	while (*s && *s != '\n' && *s != '\r')
		s++;
	return s;
}

/* a file replaced in one step (written beside it, then renamed) */
static bool put_file(const wchar_t *p, const char *b, size_t n)
{
	wchar_t t[MAX_PATH + 8];
	_snwprintf(t, MAX_PATH + 8, L"%ls.new", p);
	FILE *f = _wfopen(t, L"wb");
	if (!f)
		return false;
	bool ok = fwrite(b, 1, n, f) == n;
	ok = !fclose(f) && ok;
	return ok && MoveFileExW(t, p, MOVEFILE_REPLACE_EXISTING);
}

/* PackMan, which the disc must have, and its records. As RoMac's launcher
   (apps/romac/romac):
   - With no !PackMan anywhere on the disc, the app's is put back in
     Apps.Admin, with PackMan's record of itself (Info.PackMan and its line
     in Status), as riscos-support (1.0.0079-1 on) does on Linux. One moved
     elsewhere, or a newer one, is left alone.
   - PackMan's Selected (what the user chose to have: an upgrade makes the
     disc match it) is made by PackMan when it first installs something, and
     lists only what it installed. Packages the disc image or
     riscos-harddisc's installer put in, PackMan among them, are only in
     Status, so PackMan's Upgrade All removed them (PackMan, Folio,
     RDPServer and CaCertificates, 27 Nov). Each package Status has
     installed that Selected doesn't name goes into Selected as it is in
     Status. One the user removed is in Selected already, and kept.
   Status and Selected are tab-separated lines (name, version, state, ...),
   the last without a newline, as PackMan writes them. */
static void packman_repair(const wchar_t *res, const wchar_t *data)
{
	wchar_t hd4[MAX_PATH], pk[MAX_PATH], rpk[MAX_PATH], p[MAX_PATH], q[MAX_PATH], st[MAX_PATH], sel[MAX_PATH];
	_snwprintf(hd4, MAX_PATH, L"%ls\\riscos\\HardDisc4", data);
	_snwprintf(pk, MAX_PATH, L"%ls\\!Boot\\Resources\\!Packages", hd4);
	_snwprintf(rpk, MAX_PATH, L"%ls\\hd4\\!Boot\\Resources\\!Packages", res);
	if (!exists(pk))
		return;

	_snwprintf(p, MAX_PATH, L"%ls\\hd4\\Apps\\Admin\\!PackMan", res);
	if (exists(p) && !find_dir(hd4, L"!PackMan", 4)) {
		_snwprintf(q, MAX_PATH, L"%ls\\Apps", hd4);
		CreateDirectoryW(q, NULL);
		_snwprintf(q, MAX_PATH, L"%ls\\Apps\\Admin", hd4);
		CreateDirectoryW(q, NULL);
		_snwprintf(q, MAX_PATH, L"%ls\\Apps\\Admin\\!PackMan", hd4);
		copy_tree(p, q);
		_snwprintf(p, MAX_PATH, L"%ls\\Info\\PackMan", rpk);
		if (exists(p)) {
			_snwprintf(q, MAX_PATH, L"%ls\\Info", pk);
			CreateDirectoryW(q, NULL);
			_snwprintf(q, MAX_PATH, L"%ls\\Info\\PackMan", pk);
			remove_tree(q);
			copy_tree(p, q);
		}
		/* its line from the app's Status, in place of the disc's or added */
		char *from = pkg_list(rpk, L"Status", p) ? slurp(p) : NULL, *line = NULL;
		for (const char *s = from; s && *s; s = *line_end(s) ? line_end(s) + 1 : line_end(s)) {
			char name[64];
			const char *e = line_end(s);
			pkg_field(s, e, 0, name, sizeof name);
			if (!strcmp(name, "PackMan")) {
				if ((line = malloc((size_t)(e - s) + 1)))
					memcpy(line, s, (size_t)(e - s)), line[e - s] = 0;
				break;
			}
		}
		if (line) {
			if (!pkg_list(pk, L"Status", st))
				_snwprintf(st, MAX_PATH, L"%ls\\Status,fff", pk);
			char *old = slurp(st);
			size_t n = old ? strlen(old) : 0, l = strlen(line), o = 0;
			char *out = malloc(n + l + 2);
			bool put = false;
			for (const char *s = old; s && *s; s = *line_end(s) ? line_end(s) + 1 : line_end(s)) {
				char name[64];
				const char *e = line_end(s);
				if (e == s)
					continue;
				pkg_field(s, e, 0, name, sizeof name);
				if (o)
					out[o++] = '\n';
				if (!strcmp(name, "PackMan") && !put) {
					memcpy(out + o, line, l), o += l;
					put = true;
				} else
					memcpy(out + o, s, (size_t)(e - s)), o += (size_t)(e - s);
			}
			if (!put) {
				if (o)
					out[o++] = '\n';
				memcpy(out + o, line, l), o += l;
			}
			if (!put_file(st, out, o))
				rw_log("RoWin: couldn't write PackMan's Status (%lu)", GetLastError());
			free(out);
			free(old);
			free(line);
		}
		free(from);
		rw_log("RoWin: PackMan was missing from the disc: put back in Apps.Admin");
	}

	if (!pkg_list(pk, L"Status", st) || !pkg_list(pk, L"Selected", sel))
		return;
	char *status = slurp(st), *chosen = slurp(sel);
	if (status && chosen) {
		size_t n = strlen(chosen), o = 0;
		char *add = malloc(strlen(status) + 1), names[600] = "";
		for (const char *s = status; *s; s = *line_end(s) ? line_end(s) + 1 : line_end(s)) {
			char name[64], state[32], want[70];
			const char *e = line_end(s);
			if (e == s)
				continue;
			pkg_field(s, e, 0, name, sizeof name);
			pkg_field(s, e, 2, state, sizeof state);
			if (!name[0] || strcmp(state, "installed"))
				continue;
			/* named in Selected? (a line starting "name\t") */
			bool have = false;
			snprintf(want, sizeof want, "%s\t", name);
			for (const char *c = chosen; *c && !have; c = *line_end(c) ? line_end(c) + 1 : line_end(c))
				have = !strncmp(c, want, strlen(want));
			if (have)
				continue;
			if (o)
				add[o++] = '\n';
			memcpy(add + o, s, (size_t)(e - s)), o += (size_t)(e - s);
			if (strlen(names) + strlen(name) + 2 < sizeof names)
				strcat(strcat(names, " "), name);
		}
		if (o) {
			char *out = malloc(n + o + 2);
			memcpy(out, chosen, n);
			size_t m = n;
			if (m && chosen[m - 1] != '\n')
				out[m++] = '\n';
			memcpy(out + m, add, o), m += o;
			if (put_file(sel, out, m))
				rw_log("RoWin: PackMan's Selected given what Status has installed:%s", names);
			else
				rw_log("RoWin: couldn't write PackMan's Selected (%lu)", GetLastError());
			free(out);
		}
		free(add);
	}
	free(status);
	free(chosen);
}

void win_update_adopt(const char *data, const char *res);

static const char *find_in(const char *h, size_t n, const char *x, size_t m)
{
	for (size_t i = 0; i + m <= n; i++)
		if (!memcmp(h + i, x, m))
			return h + i;
	return NULL;
}

/* RISC OS's saved paths (the desktop's boot file, apps' choices) to
   HardDisc4's old place, IXFS:$.hd4, changed to its new one: in the text
   files under dir; how many were changed */
static unsigned repath(const wchar_t *dir)
{
	static const char from[] = "IXFS:$.hd4.", to[] = "IXFS:$.riscos.HardDisc4.";
	unsigned changed = 0;
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			changed += repath(p);
			continue;
		}
		if (fd.nFileSizeHigh || fd.nFileSizeLow > (1u << 20))
			continue;
		FILE *f = _wfopen(p, L"rb");
		if (!f)
			continue;
		size_t n = fd.nFileSizeLow;
		char *b = malloc(n + 1);
		size_t got = b ? fread(b, 1, n, f) : 0;
		fclose(f);
		if (!b || got != n) {
			free(b);
			continue;
		}
		b[n] = 0;
		size_t hits = 0;
		for (const char *q = b; (q = find_in(q, n - (size_t)(q - b), from, sizeof from - 1)); q += sizeof from - 1)
			hits++;
		if (hits) {
			char *o = malloc(n + hits * (sizeof to - sizeof from) + 1), *w = o;
			const char *r = b;
			for (const char *q; o && (q = find_in(r, n - (size_t)(r - b), from, sizeof from - 1));
			     r = q + sizeof from - 1) {
				memcpy(w, r, (size_t)(q - r));
				w += q - r;
				memcpy(w, to, sizeof to - 1);
				w += sizeof to - 1;
			}
			if (o) {
				memcpy(w, r, n - (size_t)(r - b));
				w += n - (size_t)(r - b);
				f = _wfopen(p, L"wb");
				if (f) {
					fwrite(o, 1, (size_t)(w - o), f);
					fclose(f);
					changed++;
				}
				free(o);
			}
		}
		free(b);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return changed;
}

/* the PC, for the log's header, About and a problem report, a line each:
     Windows 11 Pro 24H2 (build 26100.4061)
     Micro-Star International MS-7B17, Intel(R) Core(TM) i7-9700K, 8 cores, 32 GB
     keyboard: United Kingdom */
static void reg_str(HKEY root, const wchar_t *key, const wchar_t *name, char *out, size_t n)
{
	wchar_t w[256];
	DWORD sz = sizeof w;
	out[0] = 0;
	if (!RegGetValueW(root, key, name, RRF_RT_REG_SZ, NULL, w, &sz))
		WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL);
}
/* the GPU(s), one line: "GPU: NVIDIA GeForce RTX 3060, 12 GB, driver
   32.0.15.6094" (DXGI's adapters, leaving out Windows's software one;
   dxgi.dll loaded here, so nothing more is linked) */
static const char *gpu_text(void)
{
	static char text[512];
	if (text[0])
		return text;
	strcpy(text, "GPU: ");
	size_t n = strlen(text);
	static const GUID factory1 = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
	static const GUID device = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
	HMODULE dx = LoadLibraryW(L"dxgi.dll");
	HRESULT(WINAPI * create)(REFIID, void **) =
		dx ? (HRESULT(WINAPI *)(REFIID, void **))(void (*)(void))GetProcAddress(dx, "CreateDXGIFactory1") : NULL;
	IDXGIFactory1 *f = NULL;
	if (create && SUCCEEDED(create(&factory1, (void **)&f))) {
		IDXGIAdapter1 *a;
		for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
			DXGI_ADAPTER_DESC1 d;
			if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
			    d.VendorId != 0x1414 && n < sizeof text - 1) {
				char name[256];
				WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, NULL, NULL);
				n += snprintf(text + n, sizeof text - n, "%s%s", n > 5 ? "; " : "", name);
				if (d.DedicatedVideoMemory >= (SIZE_T)1 << 30 && n < sizeof text)
					n += snprintf(text + n, sizeof text - n, ", %.0f GB",
						      d.DedicatedVideoMemory / 1073741824.0);
				else if (d.DedicatedVideoMemory && n < sizeof text)
					n += snprintf(text + n, sizeof text - n, ", %lu MB",
						      (unsigned long)(d.DedicatedVideoMemory >> 20));
				LARGE_INTEGER v;
				if (IDXGIAdapter1_CheckInterfaceSupport(a, &device, &v) == S_OK && n < sizeof text)
					n += snprintf(text + n, sizeof text - n, ", driver %u.%u.%u.%u",
						      (unsigned)HIWORD(v.HighPart), (unsigned)LOWORD(v.HighPart),
						      (unsigned)HIWORD(v.LowPart), (unsigned)LOWORD(v.LowPart));
			}
			IDXGIAdapter1_Release(a);
		}
		IDXGIFactory1_Release(f);
	}
	if (n <= 5)
		snprintf(text + 5, sizeof text - 5, "none found");
	if (strlen(text) >= sizeof text - 1)
		text[sizeof text - 2] = 0;
	return text;
}

const char *win_host_text(void)
{
	static char text[1024];
	if (text[0])
		return text;
	static const wchar_t nt[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
	char prod[128], disp[64], build[32], maker[128], model[128], cpu[128], kb[128] = "", kid[16];
	reg_str(HKEY_LOCAL_MACHINE, nt, L"ProductName", prod, sizeof prod);
	reg_str(HKEY_LOCAL_MACHINE, nt, L"DisplayVersion", disp, sizeof disp);
	reg_str(HKEY_LOCAL_MACHINE, nt, L"CurrentBuild", build, sizeof build);
	DWORD ubr = 0, sz = sizeof ubr;
	RegGetValueW(HKEY_LOCAL_MACHINE, nt, L"UBR", RRF_RT_REG_DWORD, NULL, &ubr, &sz);
	/* (Windows 11 still calls itself Windows 10 there; its builds are 22000 on) */
	if (atoi(build) >= 22000 && !strncmp(prod, "Windows 10", 10))
		prod[9] = '1';
	reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemManufacturer", maker, sizeof maker);
	reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName", model, sizeof model);
	reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", cpu,
		sizeof cpu);
	char *c = cpu;
	while (*c == ' ')
		c++;
	SYSTEM_INFO si;
	GetNativeSystemInfo(&si);
	MEMORYSTATUSEX ms = { .dwLength = sizeof ms };
	GlobalMemoryStatusEx(&ms);
	wchar_t kl[KL_NAMELENGTH];
	if (GetKeyboardLayoutNameW(kl)) {
		wchar_t key[200];
		_snwprintf(key, 200, L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\%ls", kl);
		reg_str(HKEY_LOCAL_MACHINE, key, L"Layout Text", kb, sizeof kb);
		WideCharToMultiByte(CP_UTF8, 0, kl, -1, kid, sizeof kid, NULL, NULL);
	}
	snprintf(text, sizeof text, "%s %s (build %s.%lu)\n%s%s%s, %s, %lu cores, %.0f GB\n%s\nkeyboard: %s\n", prod, disp,
		 build, (unsigned long)ubr, maker, *maker ? " " : "", model, c, (unsigned long)si.dwNumberOfProcessors,
		 ms.ullTotalPhys / 1073741824.0, gpu_text(), kb[0] ? kb : kid);
	return text;
}

static void message(const wchar_t *text)
{
	MessageBoxW(NULL, text, L"RoWin", MB_OK | MB_ICONERROR);
}

/* RoWin stopping by itself, as RoMac's launcher says (David, 18 November:
   "romac should fail gracefully"): a message with the log's last lines and
   where it is, instead of the window just vanishing */
static wchar_t app_log[MAX_PATH];
static bool app_mode;

void win_app_failed(int status)
{
	static volatile LONG once;
	if (!app_mode || InterlockedExchange(&once, 1))
		return;
	fflush(NULL);
	char tail[2048] = "";
	FILE *f = _wfopen(app_log, L"rb");
	if (f) {
		fseek(f, 0, SEEK_END);
		long n = ftell(f), from = n > (long)sizeof tail - 1 ? n - ((long)sizeof tail - 1) : 0;
		fseek(f, from, SEEK_SET);
		size_t got = fread(tail, 1, sizeof tail - 1, f);
		tail[got] = 0;
		fclose(f);
	}
	/* the last 4 lines */
	size_t l = strlen(tail);
	while (l && (tail[l - 1] == '\n' || tail[l - 1] == '\r'))
		tail[--l] = 0;
	char *s = tail + l;
	for (int lines = 0; s > tail; s--)
		if (s[-1] == '\n' && ++lines == 4)
			break;
	wchar_t last[2048], text[3000];
	MultiByteToWideChar(CP_UTF8, 0, s, -1, last, 2048);
	_snwprintf(text, 3000, L"RoWin stopped (%ls %d).\n\n%ls\n\nThe full log is %ls (Help > Show RoWin's Log).",
		   status < 0 ? L"a crash" : L"exit", status < 0 ? 0 : status, last, app_log);
	text[2999] = 0;
	MessageBoxW(NULL, text, L"RoWin stopped", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

/* the last resort for a fault nothing else handled (Tarmac's own handlers
   come first): logged, said, then RoWin ends */
static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
	/* where, as an offset into its module (addr2line -e RoWin.exe takes it
	   at 0x140000000 plus the offset), and the address an access fault was at */
	HMODULE m = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			   (LPCWSTR)e->ExceptionRecord->ExceptionAddress, &m);
	wchar_t mn[MAX_PATH] = L"?";
	if (m)
		GetModuleFileNameW(m, mn, MAX_PATH);
	const wchar_t *base = wcsrchr(mn, L'\\');
	rw_log("RoWin crashed: exception %08lx at %p (%ls+%#llx), accessing %p", (unsigned long)e->ExceptionRecord->ExceptionCode,
	       e->ExceptionRecord->ExceptionAddress, base ? base + 1 : mn,
	       m ? (unsigned long long)((uintptr_t)e->ExceptionRecord->ExceptionAddress - (uintptr_t)m) : 0ull,
	       e->ExceptionRecord->NumberParameters > 1 ? (void *)e->ExceptionRecord->ExceptionInformation[1] : NULL);
	win_app_failed(-1);
	return EXCEPTION_EXECUTE_HANDLER;
}

/* RISC3D: Linux3D (in !RISC3D.GPU) starts only where /opt/riscos/rol-3d
   exists, so a stand-in is put there when RoWin has its player
   (rowin-3d.exe in resources\ or beside it, win/risc3d.c), as RoMac's launcher does; without
   one it goes, and Mesa draws in software */
static void risc3d_standin(const wchar_t *exe, const wchar_t *data)
{
	wchar_t p[MAX_PATH], q[MAX_PATH];
	(void)exe;
	_snwprintf(q, MAX_PATH, L"%ls\\opt\\riscos\\rol-3d", data);
	if (!risc3d_player(p, MAX_PATH)) {
		DeleteFileW(q);
		return;
	}
	if (exists(q))
		return;
	HANDLE f = CreateFileW(q, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	static const char text[] = "#!/bin/sh\n# RoWin: RISC3D draws with the PC's player (rowin-3d), which RoWin starts\nexit 0\n";
	DWORD n;
	WriteFile(f, text, sizeof text - 1, &n, NULL);
	CloseHandle(f);
}

bool win_app(int *argc, char ***argv)
{
	if (*argc != 1)
		return false;
	/* the resources: next to the program, else the source tree's assets */
	wchar_t exe[MAX_PATH], res[MAX_PATH], img[MAX_PATH], native[MAX_PATH];
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	wchar_t *slash = wcsrchr(exe, L'\\');
	if (slash)
		*slash = 0;
	_snwprintf(res, MAX_PATH, L"%ls\\resources", exe);
	if (!exists(res))
		_snwprintf(res, MAX_PATH, L"%ls\\..\\assets", exe);
	_snwprintf(img, MAX_PATH, L"%ls\\RISCOS.IMG", res);
	_snwprintf(native, MAX_PATH, L"%ls\\native", res);
	if (!exists(img)) {
		message(L"RoWin can't find RISC OS (resources\\RISCOS.IMG next to RoWin.exe).");
		exit(1);
	}

	/* the data folder */
	wchar_t data[MAX_PATH], p[MAX_PATH], q[MAX_PATH];
	const char *dv = rw_getenv("RUNWAY_DATA");
	if (dv && *dv)
		MultiByteToWideChar(CP_UTF8, 0, dv, -1, data, MAX_PATH);
	else {
		DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", data, MAX_PATH);
		if (!n || n >= MAX_PATH - 8) {
			message(L"RoWin can't find a place for its files (LOCALAPPDATA).");
			exit(1);
		}
		wcscat(data, L"\\RoWin");
	}
	CreateDirectoryW(data, NULL);

	/* Restart RISC OS: the RoWin before lets go of its files first */
	wchar_t parent[32];
	if (GetEnvironmentVariableW(L"ROWIN_RESTART_PARENT", parent, 32)) {
		HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)wcstoul(parent, NULL, 10));
		if (ph) {
			WaitForSingleObject(ph, 10000);
			CloseHandle(ph);
		}
		SetEnvironmentVariableW(L"ROWIN_RESTART_PARENT", NULL);
	}
	bool restarted = GetEnvironmentVariableW(L"ROWIN_RESTART", parent, 32) > 0;
	SetEnvironmentVariableW(L"ROWIN_RESTART", NULL);

	/* the log: a Windows app has no console. The last run's is kept as
	   rowin.previous.log, as RoMac keeps RoMac.previous.log */
	_snwprintf(p, MAX_PATH, L"%ls\\rowin.log", data);
	_snwprintf(q, MAX_PATH, L"%ls\\rowin.previous.log", data);
	MoveFileExW(p, q, MOVEFILE_REPLACE_EXISTING);
	_wfreopen(p, L"w", stderr);
	wcscpy(app_log, p);
	app_mode = !rw_getenv("RUNWAY_EVENTS");	/* (a test's run says nothing) */
	SetUnhandledExceptionFilter(crashed);
	_snwprintf(p, MAX_PATH, L"%ls\\rowin-console.log", data);
	_wfreopen(p, L"w", stdout);
	setvbuf(stderr, NULL, _IONBF, 0);
	/* (with no console the reopened files get new descriptors; rw_log
	   writes to descriptor 2, and RISC OS's console to 1) */
	_dup2(_fileno(stderr), 2);
	_dup2(_fileno(stdout), 1);
	/* RISC OS's own output (the kernel's debug terminal) goes in rowin-console.log as
	   text lines only, as in RoMac's log (guest_stdout, engine/main.c); not for tests */
	if (app_mode && !rw_getenv("RUNWAY_GUEST_STDOUT"))
		_putenv("RUNWAY_GUEST_STDOUT=text");
	/* Extended Logging (Help menu): for this start only, every Linux call
	   RISC OS makes, timed (RUNWAY_EXTENDED_LOG=1 for one start, setting
	   nothing) */
	DWORD ext = 0, esz = sizeof ext;
	if (!RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"ExtendedLoggingNextStart", RRF_RT_REG_DWORD, NULL, &ext,
			  &esz) && ext) {
		HKEY k;
		if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\RoWin", 0, KEY_SET_VALUE, &k)) {
			RegDeleteValueW(k, L"ExtendedLoggingNextStart");
			RegCloseKey(k);
		}
	}
	/* Strict hardware mode (Settings): stricthw.c reads RUNWAY_STRICT_HARDWARE
	   once; set here from the setting unless it was set before RoWin started.
	   Restart RISC OS passes this environment on, so a value that came from
	   the setting (ROWIN_STRICT_FROM_SETTING) is read afresh. */
	{
		const char *m = getenv("ROWIN_STRICT_FROM_SETTING");
		if (m && *m)
			_putenv_s("RUNWAY_STRICT_HARDWARE", "");
		if (!rw_getenv("RUNWAY_STRICT_HARDWARE")) {
			DWORD sv = 0, ssz = sizeof sv;
			bool son = !RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"StrictHardwareMode", RRF_RT_REG_DWORD,
						NULL, &sv, &ssz) && sv;
			_putenv_s("RUNWAY_STRICT_HARDWARE", son ? "1" : "0");
			_putenv_s("ROWIN_STRICT_FROM_SETTING", "1");
		}
	}
	/* Exact Instruction Counting (Settings), off by default: thread.c reads
	   RUNWAY_EXACT_COUNT once; as strict hardware mode above */
	{
		const char *m = getenv("ROWIN_EXACT_FROM_SETTING");
		if (m && *m)
			_putenv_s("RUNWAY_EXACT_COUNT", "");
		if (!rw_getenv("RUNWAY_EXACT_COUNT")) {
			DWORD sv = 0, ssz = sizeof sv;
			bool eon = !RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"ExactInstructionCounting",
						 RRF_RT_REG_DWORD, NULL, &sv, &ssz) && sv;
			_putenv_s("RUNWAY_EXACT_COUNT", eon ? "1" : "0");
			_putenv_s("ROWIN_EXACT_FROM_SETTING", "1");
		}
	}
	const char *ev = rw_getenv("RUNWAY_EXTENDED_LOG");
	bool extended = ext || (ev && !strcmp(ev, "1"));
	/* (set or cleared: Restart RISC OS starts the next RoWin with this one's
	   environment, which said Extended Logging in the title after it) */
	_putenv_s("ROWIN_EXTENDED_NOW", extended ? "1" : "");
	/* every line of the app's log stamped with seconds since the start, so a
	   slow start (David, 24 November: a pause of seconds at the banner)
	   shows where it waited */
	_putenv_s("RUNWAY_LOG_TIME", "1");
	/* the header: when, what, on what */
	{
		time_t t = time(NULL);
		char when[64];
		strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
		const char *xc = rw_getenv("RUNWAY_EXACT_COUNT");
		fprintf(stderr, "RoWin started %s%s%s%s%s\n", when, restarted ? " (Restart RISC OS)" : "",
			extended ? " with Extended Logging" : "", stricthw_on() ? " in Strict Hardware Mode" : "",
			xc && *xc == '1' ? " with Exact Instruction Counting" : "");
		fprintf(stderr, "RoWin %s (commit %s), Tarmac %s\n%s", display_version(), display_commit(), display_tarmac(),
			win_host_text());
		char ip[MAX_PATH * 3];
		to_u8(data, ip, sizeof ip);
		strcat(ip, "/updates/installed");
		FILE *f = fopen(ip, "r");
		char line[200];
		while (f && fgets(line, sizeof line, f))
			fprintf(stderr, "RISC OS on Linux %s", line);
		if (f)
			fclose(f);
		/* RISC3D's player and the libraries PackMan installed (read from
		   RUNWAY_DATA, which is set again, with RUNWAY_ROOT, below) */
		to_u8(data, ip, sizeof ip);
		_putenv_s("RUNWAY_DATA", ip);
		fputs(display_libraries(), stderr);
		fflush(stderr);
	}
	rw_log("RoWin: starting (times are seconds from here)");

	/* HardDisc4 and RISC OS's settings, the first time */
	_snwprintf(p, MAX_PATH, L"%ls\\riscos", data);
	CreateDirectoryW(p, NULL);
	_snwprintf(p, MAX_PATH, L"%ls\\riscos\\HardDisc4", data);
	_snwprintf(q, MAX_PATH, L"%ls\\hd4", data);
	if (!exists(p) && exists(q)) {
		/* RoWin before 22 November kept it as IXFS:$.hd4 */
		if (MoveFileW(q, p)) {
			wchar_t ch[MAX_PATH];
			_snwprintf(ch, MAX_PATH, L"%ls\\!Boot\\Choices", p);
			unsigned n = repath(ch);
			rw_log("RoWin: HardDisc4 moved to IXFS:$.riscos.HardDisc4 (%u saved paths changed)", n);
		} else
			rw_log("RoWin: couldn't move hd4 to riscos\\HardDisc4 (%lu)", GetLastError());
	}
	if (!exists(p)) {
		_snwprintf(q, MAX_PATH, L"%ls\\hd4", res);
		if (!exists(q)) {
			message(L"RoWin can't find HardDisc4 to start with (resources\\hd4 next to RoWin.exe).");
			exit(1);
		}
		rw_log("first run: copying HardDisc4");
		unsigned n = copy_tree(q, p);
		rw_log("first run: HardDisc4 copied (%u files)", n);
		if (!n) {
			RemoveDirectoryW(p);	/* tried again next time */
			message(L"RoWin couldn't copy HardDisc4 into its data folder.");
			exit(1);
		}
	}
	hd4_overlay(exe, res, data);
	packman_source(res, data);
	packman_repair(res, data);
	_snwprintf(p, MAX_PATH, L"%ls\\nv.bin", data);
	_snwprintf(q, MAX_PATH, L"%ls\\nv.bin", res);
	CopyFileW(q, p, TRUE);
	/* RISC OS and the native files: the data folder's, which Configure's
	   Updates replaces (win/update.c). The resources' are put there the
	   first time, and again when theirs are newer than what's installed
	   (their versions file); without one, the native files are kept as the
	   resources have them */
	_snwprintf(p, MAX_PATH, L"%ls\\opt", data);
	CreateDirectoryW(p, NULL);
	_snwprintf(p, MAX_PATH, L"%ls\\opt\\riscos", data);
	CreateDirectoryW(p, NULL);
	_snwprintf(q, MAX_PATH, L"%ls\\versions", res);
	bool versions = exists(q);
	_snwprintf(p, MAX_PATH, L"%ls\\RISCOS.IMG.new", data);
	_snwprintf(q, MAX_PATH, L"%ls\\RISCOS.IMG", data);
	if (exists(p)) {	/* installed by Updates while the last one ran */
		if (MoveFileExW(p, q, MOVEFILE_REPLACE_EXISTING))
			rw_log("RoWin: the RISC OS Updates installed is in place");
		else
			rw_log("RoWin: couldn't put the new RISC OS in place (%lu)", GetLastError());
	}
	CopyFileW(img, q, TRUE);
	static const wchar_t *const files[] = { L"NativeBoot,feb", L"NativeSupport,ffa" };
	for (size_t i = 0; i < 2; i++) {
		_snwprintf(p, MAX_PATH, L"%ls\\opt\\riscos\\%ls", data, files[i]);
		_snwprintf(q, MAX_PATH, L"%ls\\%ls", native, files[i]);
		CopyFileW(q, p, versions);
	}
	risc3d_standin(exe, data);
	_snwprintf(p, MAX_PATH, L"%ls\\updates", data);
	CreateDirectoryW(p, NULL);
	if (versions) {
		char d8[MAX_PATH * 3], r8[MAX_PATH * 3];
		to_u8(data, d8, sizeof d8);
		to_u8(res, r8, sizeof r8);
		win_update_adopt(d8, r8);
	}
	/* Updates' tested releases (shared with RoMac): the package's, or the
	   source tree's; RUNWAY_ALLOW_UNTESTED=1 or the AllowUntestedUpdates
	   setting (HKCU\\Software\\RoWin, 1) lifts the limit */
	_snwprintf(p, MAX_PATH, L"%ls\\updates\\tested", data);
	_snwprintf(q, MAX_PATH, L"%ls\\tested-releases", res);
	if (!exists(q))
		_snwprintf(q, MAX_PATH, L"%ls\\..\\apps\\romac\\tested-releases", exe);
	if (exists(q))
		CopyFileW(q, p, FALSE);
	DWORD au = 0, sz = sizeof au;
	const char *ae = rw_getenv("RUNWAY_ALLOW_UNTESTED");
	if (ae)
		au = !strcmp(ae, "1") || !_stricmp(ae, "yes") || !_stricmp(ae, "true");
	else if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"AllowUntestedUpdates", RRF_RT_REG_DWORD, NULL, &au, &sz))
		au = 0;
	_snwprintf(p, MAX_PATH, L"%ls\\updates\\allow-untested", data);
	if (au) {
		HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		if (f != INVALID_HANDLE_VALUE)
			CloseHandle(f);
	} else
		DeleteFileW(p);
	_snwprintf(img, MAX_PATH, L"%ls\\RISCOS.IMG", data);
	_snwprintf(p, MAX_PATH, L"%ls\\tmp", data);
	CreateDirectoryW(p, NULL);

	/* how RISC OS is started, as RoMac's launcher starts it */
	char u8[MAX_PATH * 3];
	to_u8(data, u8, sizeof u8);
	_putenv_s("RUNWAY_ROOT", u8);
	_putenv_s("RUNWAY_DATA", u8);	/* (About's and a problem report's packages) */
	/* FileCore disc images (*.hdf, or any with FileCore's boot block) put in
	   DATA\\FileCore are SCSI:: drives (win/filecore.c), as RoMac's */
	if (!getenv("RUNWAY_FILECORE_DIR")) {
		char fc[MAX_PATH * 3 + 16];
		snprintf(fc, sizeof fc, "%s\\FileCore", u8);
		_putenv_s("RUNWAY_FILECORE_DIR", fc);
	}
	if (!getenv("RISC_OS_IXFS_HardDisc4"))
		_putenv_s("RISC_OS_IXFS_HardDisc4", "IXFS:$.riscos.HardDisc4");
	if (!getenv("RISC_OS_Alias_IXFSBoot"))
		_putenv_s("RISC_OS_Alias_IXFSBoot", "Obey IXFS:$.opt.riscos.NativeBoot");
	if (!rw_getenv("RUNWAY_WINDOW") && !rw_getenv("RUNWAY_HEADLESS"))
		_putenv_s("RUNWAY_WINDOW", "1");
	char img8[MAX_PATH * 3];
	to_u8(img, img8, sizeof img8);
	static char *av[7];
	int n = 0;
	av[n++] = (*argv)[0];
	if (extended)
		av[n++] = "--strace";
	av[n++] = strdup(img8);
	av[n++] = "--highmem";
	av[n++] = "--nvram";
	av[n++] = "/nv.bin";
	av[n] = NULL;
	*argc = n;
	*argv = av;
	rw_log("RoWin: data in %s", u8);
	return true;
}
