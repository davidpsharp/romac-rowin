/*
 * update.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Configure's Updates on Windows: RISC OS on Linux's own packages (the
 * riscos-rolpkg repository) without apt or dpkg, as tools/runway-update does
 * on the Mac, in C (Windows has no shell for the script). RoWin.exe runs it
 * as a command for Updates (win/cmd.c), and win/app.c calls its adopt at
 * each start:
 *
 *   RoWin.exe --rowin-update DATA info       versions installed and
 *                                            available, in rol-info's sections
 *   RoWin.exe --rowin-update DATA check      fetch the package lists, then info
 *   RoWin.exe --rowin-update DATA install    install everything newer, then info
 *   RoWin.exe --rowin-update DATA rollback V put that riscos-rom back, then info
 *   RoWin.exe --rowin-update DATA adopt RES  take RES's RISCOS.IMG and native
 *                                            files where newer than installed
 *   RoWin.exe --rowin-update DATA vcmp A B   Debian's order of two versions
 *
 * DATA is RoWin's folder: RISCOS.IMG, opt\riscos (NativeSupport,ffa and
 * NativeBoot,feb), riscos\HardDisc4, and updates\, laid out as the Mac's
 * (installed, lists\, files\, rollback\, cache\, root\var\lib\riscos, and
 * tested, allow-untested). Downloads go through Windows's own curl.exe, and
 * packages are unpacked with its tar.exe (libarchive: ar, xz, zstd, zip).
 *
 * What each package gives RoWin (the rest is Linux's own):
 *   riscos-rom       /opt/riscos/RISCOS.IMG -> DATA\RISCOS.IMG (in use while
 *                    RISC OS runs: then RISCOS.IMG.new, put in place at the
 *                    next start)
 *   riscos-support   /opt/riscos/NativeSupport,ffa and NativeBoot,feb ->
 *                    DATA\opt\riscos
 *   riscos-harddisc  /riscos/HardDisc4 -> DATA\riscos\HardDisc4, then its
 *                    postinst's steps, done here in C (harddisc_postinst):
 *                    the package's helper scripts (/usr/lib/riscos) and
 *                    postinst as of 1.0.0072-1 (Andrew Youll, MIT). A
 *                    package whose scripts differ from those gets a warning
 *                    in Updates' details, so a new step isn't missed when a
 *                    release is tested.
 *
 * Tested releases, as on the Mac (docs/developer/tested-releases.md, "tested
 * releases only"): only the versions in the tested list are offered, and
 * their .debs must have the listed SHA-256. ROL_REPO and RUNWAY_PINS_URL
 * change the repository and the list's address (for tests).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PKGS_N 3
static const char *const PKGS[PKGS_N] = { "riscos-rom", "riscos-support", "riscos-harddisc" };
static char D[1024], U[1100], L[1200];
static const char *REPO, *PINS_URL;

/* --- output ------------------------------------------------------------ */

static bool quiet;	/* (a fetch whose complaints aren't shown) */
static void say(const char *fmt, ...)
{
	if (quiet)
		return;
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

/* --- strings ----------------------------------------------------------- */

static char *fmt(const char *f, ...)
{
	va_list ap;
	va_start(ap, f);
	int n = vsnprintf(NULL, 0, f, ap);
	va_end(ap);
	char *s = malloc((size_t)n + 1);
	va_start(ap, f);
	vsnprintf(s, (size_t)n + 1, f, ap);
	va_end(ap);
	return s;
}

struct strs {
	char **v;
	int n, cap;
};
static void push(struct strs *a, char *s)
{
	if (a->n == a->cap) {
		a->cap = a->cap ? a->cap * 2 : 16;
		a->v = realloc(a->v, (size_t)a->cap * sizeof *a->v);
	}
	a->v[a->n++] = s;
}
static void strs_free(struct strs *a)
{
	for (int i = 0; i < a->n; i++)
		free(a->v[i]);
	free(a->v);
	*a = (struct strs){ 0 };
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* text's lines (no line ends; a last line without one counts) */
static void lines(const char *text, struct strs *out)
{
	if (!text)
		return;
	const char *p = text;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		size_t k = l;
		if (k && p[k - 1] == '\r')
			k--;
		push(out, fmt("%.*s", (int)k, p));
		if (!e)
			break;
		p = e + 1;
	}
}

/* field n (0-based) of a line split by sep (runs of spaces when sep is ' ') */
static char *field(const char *line, int n, char sep)
{
	const char *p = line;
	for (int i = 0;; i++) {
		if (sep == ' ')
			while (*p == ' ' || *p == '\t')
				p++;
		const char *e = p;
		while (*e && (sep == ' ' ? (*e != ' ' && *e != '\t') : *e != sep))
			e++;
		if (i == n)
			return (sep == ' ' && p == e) ? NULL : fmt("%.*s", (int)(e - p), p);
		if (!*e)
			return NULL;
		p = e + (sep != ' ');
	}
}

static const char *find_mem(const char *h, size_t n, const char *x)
{
	size_t m = strlen(x);
	for (size_t i = 0; i + m <= n; i++)
		if (!memcmp(h + i, x, m))
			return h + i;
	return NULL;
}

/* --- files (UTF-8 paths, \ or /) ---------------------------------------- */

static wchar_t *W(const char *p)
{
	static wchar_t buf[4][2100];
	static int k;
	wchar_t *w = buf[k++ & 3], in[2100];
	if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, in, 2100))
		in[0] = 0;
	for (wchar_t *q = in; *q; q++)
		if (*q == L'/')
			*q = L'\\';
	/* absolute: made whole (no "..") and long (\\?\) */
	if (in[0] && in[1] == L':' && in[2] == L'\\') {
		wcscpy(w, L"\\\\?\\");
		DWORD n = GetFullPathNameW(in, 2096, w + 4, NULL);
		if (n && n < 2096)
			return w;
	}
	wcscpy(w, in);
	return w;
}

static DWORD attrs(const char *p) { return GetFileAttributesW(W(p)); }
static bool exists(const char *p) { return attrs(p) != INVALID_FILE_ATTRIBUTES; }
static bool is_dir(const char *p)
{
	DWORD a = attrs(p);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool is_file(const char *p)
{
	DWORD a = attrs(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool has_size(const char *p)
{
	WIN32_FILE_ATTRIBUTE_DATA d;
	return GetFileAttributesExW(W(p), GetFileExInfoStandard, &d) && (d.nFileSizeLow || d.nFileSizeHigh);
}

static char *slurp(const char *p, size_t *len)
{
	HANDLE h = CreateFileW(W(p), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			       0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return NULL;
	LARGE_INTEGER sz;
	GetFileSizeEx(h, &sz);
	char *b = malloc((size_t)sz.QuadPart + 1);
	DWORD got = 0;
	size_t at = 0;
	while (at < (size_t)sz.QuadPart && ReadFile(h, b + at, (DWORD)((size_t)sz.QuadPart - at), &got, NULL) && got)
		at += got;
	CloseHandle(h);
	b[at] = 0;
	if (len)
		*len = at;
	return b;
}

static bool spit(const char *p, const char *data, size_t n)
{
	HANDLE h = CreateFileW(W(p), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD put = 0;
	bool ok = !n || (WriteFile(h, data, (DWORD)n, &put, NULL) && put == n);
	CloseHandle(h);
	return ok;
}
static bool spits(const char *p, const char *s) { return spit(p, s, strlen(s)); }
static bool append(const char *p, const char *s)
{
	HANDLE h = CreateFileW(W(p), FILE_APPEND_DATA, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD put;
	bool ok = WriteFile(h, s, (DWORD)strlen(s), &put, NULL);
	CloseHandle(h);
	return ok;
}

static bool mkdirs(const char *p)
{
	if (is_dir(p))
		return true;
	char *q = strdup(p);
	char *s = strrchr(q, '\\'), *t = strrchr(q, '/');
	if (t > s)
		s = t;
	if (s && s > q && s[-1] != ':') {
		*s = 0;
		mkdirs(q);
	}
	free(q);
	return CreateDirectoryW(W(p), NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static void rm(const char *p)
{
	SetFileAttributesW(W(p), FILE_ATTRIBUTE_NORMAL);
	DeleteFileW(W(p));
}

/* names in dir (not . or ..), sorted */
static void list_dir(const char *dir, struct strs *out)
{
	char *pat = fmt("%s\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(W(pat), &fd);
	free(pat);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int from = out->n;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		char n[MAX_PATH * 3];
		WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, n, sizeof n, NULL, NULL);
		push(out, strdup(n));
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	qsort(out->v + from, (size_t)(out->n - from), sizeof *out->v, cmp_str);
}

static void rmtree(const char *p)
{
	if (!is_dir(p)) {
		if (exists(p))
			rm(p);
		return;
	}
	struct strs n = { 0 };
	list_dir(p, &n);
	for (int i = 0; i < n.n; i++) {
		char *c = fmt("%s\\%s", p, n.v[i]);
		rmtree(c);
		free(c);
	}
	strs_free(&n);
	RemoveDirectoryW(W(p));
}

/* files under base\rel (rel "" for base itself), as rel paths with / */
static void walk(const char *base, const char *rel, bool dirs, struct strs *out)
{
	char *p = *rel ? fmt("%s\\%s", base, rel) : strdup(base);
	struct strs n = { 0 };
	list_dir(p, &n);
	for (int i = 0; i < n.n; i++) {
		char *r = *rel ? fmt("%s/%s", rel, n.v[i]) : strdup(n.v[i]);
		char *c = fmt("%s\\%s", p, n.v[i]);
		if (is_dir(c)) {
			if (dirs)
				push(out, strdup(r));
			walk(base, r, dirs, out);
			free(r);
		} else if (!dirs)
			push(out, r);
		else
			free(r);
		free(c);
	}
	strs_free(&n);
	free(p);
}

static bool copy_file(const char *from, const char *to, bool replace)
{
	char *d = strdup(to);
	char *s = strrchr(d, '\\'), *t = strrchr(d, '/');
	if (t > s)
		s = t;
	if (s) {
		*s = 0;
		mkdirs(d);
	}
	free(d);
	if (replace)
		SetFileAttributesW(W(to), FILE_ATTRIBUTE_NORMAL);
	return CopyFileW(W(from), W(to), !replace);
}

/* a tree's files into to (merged); replace false: existing files kept */
static void copy_tree(const char *from, const char *to, bool replace)
{
	if (is_file(from)) {
		copy_file(from, to, replace);
		return;
	}
	mkdirs(to);
	struct strs fs = { 0 }, ds = { 0 };
	walk(from, "", true, &ds);
	for (int i = 0; i < ds.n; i++) {
		char *t = fmt("%s/%s", to, ds.v[i]);
		mkdirs(t);
		free(t);
	}
	walk(from, "", false, &fs);
	for (int i = 0; i < fs.n; i++) {
		char *f = fmt("%s/%s", from, fs.v[i]), *t = fmt("%s/%s", to, fs.v[i]);
		copy_file(f, t, replace);
		free(f);
		free(t);
	}
	strs_free(&fs);
	strs_free(&ds);
}

static bool move_over(const char *from, const char *to)
{
	SetFileAttributesW(W(to), FILE_ATTRIBUTE_NORMAL);
	return MoveFileExW(W(from), W(to), MOVEFILE_REPLACE_EXISTING);
}

/* a RISC OS file's name as it is on the disc: plain, else NAME,TYPE */
static char *ro(const char *p, const char *type)
{
	if (exists(p))
		return strdup(p);
	return fmt("%s,%s", p, type);
}

static bool hex3(const char *s, bool lower_only)
{
	for (int i = 0; i < 3; i++) {
		char c = s[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (!lower_only && c >= 'A' && c <= 'F');
		if (!ok)
			return false;
	}
	return !s[3];
}
/* NAME,xxx: the length of NAME, else 0 */
static size_t typed(const char *n, bool lower_only)
{
	size_t l = strlen(n);
	return l > 4 && n[l - 4] == ',' && hex3(n + l - 3, lower_only) ? l - 4 : 0;
}

/* p and every p,xxx beside it removed */
static void rm_any_type(const char *p)
{
	rm(p);
	char *dir = strdup(p);
	char *s = strrchr(dir, '\\'), *t = strrchr(dir, '/');
	if (t > s)
		s = t;
	if (!s) {
		free(dir);
		return;
	}
	*s = 0;
	const char *base = s + 1;
	struct strs n = { 0 };
	list_dir(dir, &n);
	for (int i = 0; i < n.n; i++) {
		size_t l = typed(n.v[i], false);
		if (l && l == strlen(base) && !_strnicmp(n.v[i], base, l)) {
			char *c = fmt("%s\\%s", dir, n.v[i]);
			rm(c);
			free(c);
		}
	}
	strs_free(&n);
	free(dir);
}

static bool contains(const char *p, const char *x)
{
	size_t n;
	char *b = slurp(p, &n);
	bool r = b && find_mem(b, n, x);
	free(b);
	return r;
}

/* --- programs (Windows's curl.exe and tar.exe) ------------------------- */

static int run(const wchar_t *line, const char *errfile)
{
	SECURITY_ATTRIBUTES inh = { sizeof inh, NULL, TRUE };
	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inh, OPEN_EXISTING,
				 0, NULL);
	HANDLE err = errfile ? CreateFileW(W(errfile), GENERIC_WRITE, FILE_SHARE_READ, &inh, CREATE_ALWAYS, 0, NULL) : nul;
	if (err == INVALID_HANDLE_VALUE)
		err = nul;
	STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = nul, .hStdOutput = nul,
			    .hStdError = err };
	PROCESS_INFORMATION pi;
	wchar_t *l = _wcsdup(line);
	BOOL ok = CreateProcessW(NULL, l, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	free(l);
	if (err != nul)
		CloseHandle(err);
	CloseHandle(nul);
	if (!ok)
		return -1;
	WaitForSingleObject(pi.hProcess, INFINITE);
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

/* a plain path for a program's command line (no \\?\) */
static wchar_t *P(const char *p)
{
	wchar_t *w = W(p);
	return wcsncmp(w, L"\\\\?\\", 4) ? w : w + 4;
}

/* tar.exe -xf ARCHIVE -C DIR [MEMBER] */
static bool untar(const char *archive, const char *dir, const char *member)
{
	mkdirs(dir);
	wchar_t line[4400], a[2100], d[2100], m[600] = L"";
	wcscpy(a, P(archive));
	wcscpy(d, P(dir));
	if (member)
		MultiByteToWideChar(CP_UTF8, 0, member, -1, m, 600);
	_snwprintf(line, 4400, L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\"%ls%ls%ls", sys32(), a, d, member ? L" \"" : L"", m,
		   member ? L"\"" : L"");
	char *err = fmt("%s\\tar.err", U);
	int rc = run(line, err);
	free(err);
	return rc == 0;
}

/* curl, saying what apt would on failure (Updates looks for these) */
static bool fetch(const char *out, const char *url)
{
	char *part = fmt("%s.part", out), *err = fmt("%s\\curl.err", U);
	wchar_t line[4400], o[2100], u[1200];
	wcscpy(o, P(part));
	MultiByteToWideChar(CP_UTF8, 0, url, -1, u, 1200);
	_snwprintf(line, 4400, L"\"%ls\\curl.exe\" -fsSL --retry 2 --connect-timeout 20 -o \"%ls\" \"%ls\"", sys32(), o, u);
	int rc = run(line, err);
	bool ok = rc == 0 && move_over(part, out);
	if (!ok) {
		say("Err: %s", url);
		char *e = slurp(err, NULL);
		if (rc < 0)
			say("  Windows's curl.exe couldn't be run");
		else if (e && strstr(e, "resolve"))
			say("  Could not resolve host");
		else if (e) {
			struct strs ls = { 0 };
			lines(e, &ls);
			for (int i = 0; i < ls.n; i++)
				say("  %s", ls.v[i]);
			strs_free(&ls);
		}
		free(e);
		rm(part);
	}
	free(part);
	free(err);
	return ok;
}

static bool sha256(const char *p, char hex[65])
{
	size_t n;
	char *b = slurp(p, &n);
	if (!b)
		return false;
	BCRYPT_ALG_HANDLE alg;
	UCHAR h[32];
	bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0;
	if (ok) {
		BCRYPT_HASH_HANDLE hh;
		ok = BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0) == 0;
		if (ok) {
			ok = BCryptHashData(hh, (PUCHAR)b, (ULONG)n, 0) == 0 && BCryptFinishHash(hh, h, 32, 0) == 0;
			BCryptDestroyHash(hh);
		}
		BCryptCloseAlgorithmProvider(alg, 0);
	}
	free(b);
	for (int i = 0; ok && i < 32; i++)
		sprintf(hex + i * 2, "%02x", h[i]);
	return ok;
}
static bool sha_ok(const char *p, const char *want)
{
	char h[65];
	return want && sha256(p, h) && !strcmp(h, want);
}

/* --- Debian's version order (deb-version(7)) --------------------------- */

static int ord(char c)
{
	static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", others[] = "+-.:";
	if (c == '~')
		return -1;
	if (!c || (c >= '0' && c <= '9'))
		return 0;
	const char *l = strchr(letters, c);
	if (l)
		return (int)(l - letters) + 65;
	const char *o = strchr(others, c);
	return (o ? (int)(o - others) + 1 : 0) + 256;
}
static int part_cmp(const char *x, const char *y)
{
	while (*x || *y) {
		while ((*x && !(*x >= '0' && *x <= '9')) || (*y && !(*y >= '0' && *y <= '9'))) {
			char cx = (*x && !(*x >= '0' && *x <= '9')) ? *x : 0;
			char cy = (*y && !(*y >= '0' && *y <= '9')) ? *y : 0;
			if (ord(cx) != ord(cy))
				return ord(cx) < ord(cy) ? -1 : 1;
			if (cx)
				x++;
			if (cy)
				y++;
		}
		unsigned long long nx = 0, ny = 0;
		while (*x >= '0' && *x <= '9')
			nx = nx * 10 + (unsigned)(*x++ - '0');
		while (*y >= '0' && *y <= '9')
			ny = ny * 10 + (unsigned)(*y++ - '0');
		if (nx != ny)
			return nx < ny ? -1 : 1;
	}
	return 0;
}
static void split3(const char *v, long *e, char *u, char *r, size_t n)
{
	*e = 0;
	const char *c = strchr(v, ':');
	if (c) {
		*e = atol(v);
		v = c + 1;
	}
	const char *d = strrchr(v, '-');
	if (d) {
		snprintf(u, n, "%.*s", (int)(d - v), v);
		snprintf(r, n, "%s", d + 1);
	} else {
		snprintf(u, n, "%s", v);
		r[0] = 0;
	}
}
static int vcmp(const char *a, const char *b)
{
	long ea, eb;
	char ua[128], ra[128], ub[128], rb[128];
	split3(a, &ea, ua, ra, sizeof ua);
	split3(b, &eb, ub, rb, sizeof ub);
	if (ea != eb)
		return ea < eb ? -1 : 1;
	int c = part_cmp(ua, ub);
	return c ? c : part_cmp(ra, rb);
}

/* --- what's installed, available and tested ---------------------------- */

static char *installed(const char *p)
{
	char *f = fmt("%s\\installed", U), *t = slurp(f, NULL), *v = NULL;
	free(f);
	struct strs ls = { 0 };
	lines(t, &ls);
	for (int i = 0; i < ls.n && !v; i++) {
		char *k = field(ls.v[i], 0, ' ');
		if (k && !strcmp(k, p))
			v = field(ls.v[i], 1, ' ');
		free(k);
	}
	strs_free(&ls);
	free(t);
	return v;
}

static void set_installed(const char *p, const char *v)
{
	char *f = fmt("%s\\installed", U), *t = slurp(f, NULL);
	struct strs ls = { 0 };
	lines(t, &ls);
	size_t cap = (t ? strlen(t) : 0) + 200, at = 0;
	char *o = malloc(cap);
	o[0] = 0;
	for (int i = 0; i < ls.n; i++) {
		char *k = field(ls.v[i], 0, ' ');
		if (!k || strcmp(k, p))
			at += (size_t)sprintf(o + at, "%s\n", ls.v[i]);
		free(k);
	}
	time_t now = time(NULL);
	struct tm g;
	gmtime_s(&g, &now);
	sprintf(o + at, "%s %s %04d-%02d-%02dT%02d:%02dZ\n", p, v, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour,
		g.tm_min);
	char *nf = fmt("%s.new", f);
	if (spits(nf, o))
		move_over(nf, f);
	free(nf);
	free(o);
	strs_free(&ls);
	free(t);
	free(f);
}

struct pkg {
	char *p, *v, *a, *f, *s;	/* package, version, architecture, file, SHA-256 */
};
static struct pkg *av;
static int nav;
static bool av_read;

static void avail_load(void)
{
	if (av_read)
		return;
	av_read = true;
	static const char *const archs[] = { "all", "arm64" };
	for (int k = 0; k < 2; k++) {
		char *f = fmt("%s\\Packages-%s", L, archs[k]), *t = slurp(f, NULL);
		free(f);
		struct strs ls = { 0 };
		lines(t, &ls);
		struct pkg cur = { 0 };
		for (int i = 0; i <= ls.n; i++) {
			const char *l = i < ls.n ? ls.v[i] : "";
			if (!*l || !strncmp(l, "Package:", 8)) {
				if (cur.p) {
					av = realloc(av, (size_t)(nav + 1) * sizeof *av);
					av[nav++] = cur;
				}
				cur = (struct pkg){ 0 };
				if (*l)
					cur.p = field(l, 1, ' ');
				continue;
			}
			if (!strncmp(l, "Version:", 8))
				cur.v = field(l, 1, ' ');
			else if (!strncmp(l, "Architecture:", 13))
				cur.a = field(l, 1, ' ');
			else if (!strncmp(l, "Filename:", 9))
				cur.f = field(l, 1, ' ');
			else if (!strncmp(l, "SHA256:", 7))
				cur.s = field(l, 1, ' ');
		}
		strs_free(&ls);
		free(t);
	}
}
static struct pkg *avail_find(const char *p, const char *v)
{
	avail_load();
	for (int i = 0; i < nav; i++)
		if (av[i].p && av[i].v && !strcmp(av[i].p, p) && !strcmp(av[i].v, v))
			return &av[i];
	return NULL;
}

/* the tested releases in force: the fetched list, else the app's; none when
   untested updates are allowed */
static struct strs pins;
static bool pins_read;
static void pins_load(void)
{
	if (pins_read)
		return;
	pins_read = true;
	char *allow = fmt("%s\\allow-untested", U);
	bool a = exists(allow);
	free(allow);
	if (a)
		return;
	char *f = fmt("%s\\tested", L);
	if (!has_size(f)) {
		free(f);
		f = fmt("%s\\tested", U);
	}
	char *t = has_size(f) ? slurp(f, NULL) : NULL;
	free(f);
	struct strs ls = { 0 };
	lines(t, &ls);
	for (int i = 0; i < ls.n; i++) {
		char *k = field(ls.v[i], 0, ' ');
		if (k && ls.v[i][0] != '#')
			push(&pins, strdup(ls.v[i]));
		free(k);
	}
	strs_free(&ls);
	free(t);
}
static bool pinning(void)
{
	pins_load();
	return pins.n > 0;
}
/* field n of the tested line for p (and version v, when given) */
static char *pin(const char *p, const char *v, int n)
{
	pins_load();
	for (int i = 0; i < pins.n; i++) {
		char *k = field(pins.v[i], 0, ' '), *kv = field(pins.v[i], 1, ' ');
		bool m = k && !strcmp(k, p) && (!v || (kv && !strcmp(kv, v)));
		free(k);
		free(kv);
		if (m)
			return field(pins.v[i], n, ' ');
	}
	return NULL;
}

static char *newest(const char *p)
{
	if (pinning()) {
		char *t = pin(p, NULL, 1);
		if (!t)
			return NULL;
		char *u = pin(p, t, 3);
		if (u || avail_find(p, t)) {
			free(u);
			return t;
		}
		free(t);
		return NULL;
	}
	avail_load();
	const char *best = NULL;
	for (int i = 0; i < nav; i++)
		if (av[i].p && av[i].v && !strcmp(av[i].p, p) && (!best || vcmp(av[i].v, best) == 1))
			best = av[i].v;
	return best ? strdup(best) : NULL;
}

/* the version to install, if any: the newest, when newer than installed */
static char *upgrade_to(const char *p)
{
	char *n = newest(p), *i = installed(p);
	if (n && i && vcmp(n, i) != 1) {
		free(n);
		n = NULL;
	}
	free(i);
	return n;
}

/* --- info ---------------------------------------------------------------- */

/* fold -s -w 200: lines of at most 200 characters, broken after a space */
static void fold_out(const char *t)
{
	size_t n = strlen(t);
	while (n > 200) {
		size_t k = 200;
		while (k > 0 && t[k - 1] != ' ')
			k--;
		if (!k)
			k = 200;
		say("t|%.*s", (int)k, t);
		t += k;
		n -= k;
	}
	say("t|%s", t);
}

static void info(void)
{
	say("@machine");
	say("windows");
	say("@installed");
	for (int k = 0; k < PKGS_N; k++) {
		char *i = installed(PKGS[k]);
		if (i)
			say("%s %s", PKGS[k], i);
		free(i);
	}
	say("@upgradable");
	for (int k = 0; k < PKGS_N; k++) {
		char *n = upgrade_to(PKGS[k]);
		if (n) {
			struct pkg *a = avail_find(PKGS[k], n);
			char *i = installed(PKGS[k]);
			say("%s/rol %s %s [upgradable from: %s]", PKGS[k], n, a && a->a ? a->a : "all", i ? i : "");
			free(i);
		}
		free(n);
	}
	say("@rom-versions");
	char *t = pin("riscos-rom", NULL, 1);
	avail_load();
	for (int i = 0; i < nav; i++)
		if (av[i].p && av[i].v && !strcmp(av[i].p, "riscos-rom") && !(t && vcmp(av[i].v, t) == 1))
			say("%s", av[i].v);
	free(t);
	say("@rollback");
	char *f = fmt("%s\\rollback\\version", U), *rv = slurp(f, NULL);
	if (rv)
		fputs(rv, stdout);
	free(rv);
	free(f);
	say("@checked");
	f = fmt("%s\\checked", L);
	char *c = slurp(f, NULL);
	free(f);
	if (c)
		fputs(c, stdout);
	else
		say("0");
	free(c);
	say("%lld", (long long)time(NULL));
	say("@changes");
	f = fmt("%s\\changes.txt", L);
	char *ch = slurp(f, NULL);
	free(f);
	if (ch) {
		struct strs ls = { 0 };
		lines(ch, &ls);
		for (int k = 0; k < PKGS_N; k++) {
			char *i = installed(PKGS[k]);
			if (!i)
				continue;
			char *top = newest(PKGS[k]);
			for (int j = 0; j < ls.n; j++) {
				char *pk = field(ls.v[j], 0, '\t'), *v = field(ls.v[j], 1, '\t'), *d = field(ls.v[j], 2, '\t');
				const char *tx = ls.v[j];
				for (int s = 0; s < 3 && tx; s++) {
					tx = strchr(tx, '\t');
					if (tx)
						tx++;
				}
				if (pk && v && !strcmp(pk, PKGS[k])) {
					int cmpv = vcmp(v, i);
					bool skip = cmpv == -1 || (cmpv == 1 && (!top || vcmp(v, top) == 1));
					if (!skip) {
						say("h|%s|%s|%s|%s", cmpv == 1 ? "new" : "now", pk, v, d ? d : "");
						fold_out(tx ? tx : "");
					}
				}
				free(pk);
				free(v);
				free(d);
			}
			free(top);
			free(i);
		}
		strs_free(&ls);
		free(ch);
	}
	say("@end");
}

/* --- check --------------------------------------------------------------- */

static int check(void)
{
	say("dlstatus:1:0:Checking %s", REPO);
	char *ir = fmt("%s\\InRelease", L), *u = fmt("%s/dists/rol/InRelease", REPO);
	bool ok = fetch(ir, u);
	free(u);
	if (!ok) {
		free(ir);
		return 100;
	}
	say("Get:1 %s rol InRelease", REPO);
	int n = 2;
	static const char *const archs[] = { "all", "arm64" };
	for (int k = 0; k < 2; k++, n++) {
		say("dlstatus:%d:%d:Package list (%s)", n, n * 25, archs[k]);
		char *pf = fmt("%s\\Packages-%s", L, archs[k]), *pn = fmt("%s.new", pf);
		u = fmt("%s/dists/rol/main/binary-%s/Packages", REPO, archs[k]);
		ok = fetch(pn, u);
		free(u);
		if (!ok) {
			free(pf);
			free(pn);
			free(ir);
			return 100;
		}
		/* the list's SHA-256 in InRelease's SHA256 section */
		char *want = NULL, *t = slurp(ir, NULL), *name = fmt("main/binary-%s/Packages", archs[k]);
		struct strs ls = { 0 };
		lines(t, &ls);
		bool in = false;
		for (int i = 0; i < ls.n && !want; i++) {
			const char *l = ls.v[i];
			if (!strncmp(l, "SHA256:", 7)) {
				in = true;
				continue;
			}
			if ((l[0] >= 'A' && l[0] <= 'Z') || (l[0] >= 'a' && l[0] <= 'z'))
				in = false;
			char *f3 = in ? field(l, 2, ' ') : NULL;
			if (f3 && !strcmp(f3, name))
				want = field(l, 0, ' ');
			free(f3);
		}
		strs_free(&ls);
		free(t);
		free(name);
		if (want && !sha_ok(pn, want)) {
			say("E: the package list for %s doesn't match the repository's InRelease", archs[k]);
			free(want);
			free(pf);
			free(pn);
			free(ir);
			return 100;
		}
		free(want);
		move_over(pn, pf);
		say("Get:%d %s rol/main %s Packages", n, REPO, archs[k]);
		free(pf);
		free(pn);
	}
	free(ir);
	char *cf = fmt("%s\\changes.txt", L);
	u = fmt("%s/changes.txt", REPO);
	fetch(cf, u);
	free(u);
	free(cf);
	/* the tested releases: kept from the last good fetch if this fails */
	say("dlstatus:%d:%d:RoWin's tested releases", n, n * 25);
	char *tn = fmt("%s\\tested.new", L), *tf = fmt("%s\\tested", L);
	quiet = true;
	ok = fetch(tn, PINS_URL);
	quiet = false;
	char *t = ok ? slurp(tn, NULL) : NULL;
	if (ok && t && (!strncmp(t, "riscos-", 7) || strstr(t, "\nriscos-"))) {
		move_over(tn, tf);
		say("Get:%d %s", n, PINS_URL);
	} else {
		rm(tn);
		say("W: couldn't fetch RoWin's tested releases from %s; using the last list fetched", PINS_URL);
	}
	free(t);
	free(tn);
	free(tf);
	char *ck = fmt("%s\\checked", L), *now = fmt("%lld\n", (long long)time(NULL));
	spits(ck, now);
	free(ck);
	free(now);
	say("Reading package lists... Done");
	return 0;
}

/* --- install ------------------------------------------------------------- */

/* a package's file (.deb, or RoMac's copy of a part), checked against the
   list; NULL on failure */
static char *get_deb(const char *p, const char *v)
{
	struct pkg *a = avail_find(p, v);
	char *ps = pin(p, v, 2), *pu = pin(p, v, 3);
	const char *f = NULL, *s = NULL;
	if (pu) {
		size_t l = strlen(pu);
		if (!(l > 4 && !strcmp(pu + l - 4, ".deb")))
			a = NULL;	/* a part, not the .deb: always RoMac's copy */
	}
	if (a) {
		f = a->f;
		s = a->s;
	} else if (pu && ps) {
		f = pu;	/* gone from Andy's repository: RoMac's own copy of the tested build */
		s = ps;
	}
	char *deb = NULL;
	if (!f || !s) {
		say("E: Version '%s' for '%s' was not found", v, p);
		goto out;
	}
	if (ps && strcmp(ps, s)) {
		say("E: %s %s isn't the build RoWin was tested with (its checksum has changed)", p, v);
		goto out;
	}
	char *cache = fmt("%s\\cache", U);
	mkdirs(cache);
	const char *base = strrchr(f, '/');
	base = base ? base + 1 : f;
	deb = fmt("%s\\%s", cache, base);
	free(cache);
	if (!is_file(deb) || !sha_ok(deb, s)) {
		say("Get: %s", f);
		char *url = (!strncmp(f, "https://", 8) || !strncmp(f, "file://", 7)) ? strdup(f) : fmt("%s/%s", REPO, f);
		bool ok = fetch(deb, url);
		free(url);
		if (!ok) {
			free(deb);
			deb = NULL;
			goto out;
		}
		if (!sha_ok(deb, s)) {
			say("E: %s doesn't match its checksum", f);
			rm(deb);
			free(deb);
			deb = NULL;
		}
	}
out:
	free(ps);
	free(pu);
	return deb;
}

static bool ends(const char *s, const char *e)
{
	size_t l = strlen(s), m = strlen(e);
	return l >= m && !_stricmp(s + l - m, e);
}

/* a .deb's parts (data.tar.*, control.tar.*) unpacked into st */
static bool deb_parts(const char *deb, const char *st)
{
	rmtree(st);
	mkdirs(st);
	return untar(deb, st, NULL);
}
static char *part_name(const char *st, const char *prefix)
{
	struct strs n = { 0 };
	list_dir(st, &n);
	char *r = NULL;
	for (int i = 0; i < n.n && !r; i++)
		if (!strncmp(n.v[i], prefix, strlen(prefix)))
			r = fmt("%s\\%s", st, n.v[i]);
	strs_free(&n);
	return r;
}

static bool put_rom(const char *deb)
{
	char *st = fmt("%s\\stage", U), *img = fmt("%s\\RISCOS.IMG", D), *nw = fmt("%s\\RISCOS.IMG.new", D);
	bool ok = false;
	if (ends(deb, ".IMG"))
		ok = copy_file(deb, nw, true);
	else if (deb_parts(deb, st)) {
		char *data = part_name(st, "data.tar");
		char *out = fmt("%s\\data", st), *got = fmt("%s\\data\\opt\\riscos\\RISCOS.IMG", st);
		ok = data && untar(data, out, "./opt/riscos/RISCOS.IMG") && has_size(got) && move_over(got, nw);
		free(data);
		free(out);
		free(got);
	}
	rmtree(st);
	if (!ok || !has_size(nw)) {
		rm(nw);
		say("E: no RISCOS.IMG in %s", deb);
		goto fail;
	}
	/* the RISC OS being replaced, kept for Updates' rollback: the one
	   waiting for the next start if there is one */
	char *rb = fmt("%s\\rollback", U), *rbi = fmt("%s\\RISCOS.IMG", rb), *rbv = fmt("%s\\version", rb);
	mkdirs(rb);
	if (is_file(img)) {
		char *i = installed("riscos-rom");
		copy_file(img, rbi, true);
		char *line = fmt("%s\n", i ? i : "");
		spits(rbv, line);
		free(line);
		free(i);
	}
	free(rb);
	free(rbi);
	free(rbv);
	/* in use while RISC OS runs: then it waits, and RoWin puts it in
	   place at its next start (win/app.c) */
	if (!move_over(nw, img))
		say("The new RISC OS is used from RoWin's next start.");
	free(st);
	free(img);
	free(nw);
	return true;
fail:
	free(st);
	free(img);
	free(nw);
	return false;
}

static bool put_support(const char *deb)
{
	static const char *const files[] = { "NativeSupport,ffa", "NativeBoot,feb" };
	char *st = fmt("%s\\stage", U), *opt = fmt("%s\\opt\\riscos", D);
	mkdirs(opt);
	bool zip = ends(deb, ".zip");
	char *data = NULL, *dd = fmt("%s\\data", st);
	if (zip) {
		rmtree(st);
		untar(deb, st, NULL);
	} else if (deb_parts(deb, st))
		data = part_name(st, "data.tar");
	for (int i = 0; i < 2; i++) {
		char *got;
		if (zip)
			got = fmt("%s\\native\\%s", st, files[i]);
		else {
			char *m = fmt("./opt/riscos/%s", files[i]);
			if (data)
				untar(data, dd, m);
			free(m);
			got = fmt("%s\\opt\\riscos\\%s", dd, files[i]);
		}
		char *to = fmt("%s\\%s", opt, files[i]);
		if (has_size(got))
			move_over(got, to);
		free(got);
		free(to);
	}
	free(data);
	free(dd);
	rmtree(st);
	free(st);
	char *ns = fmt("%s\\NativeSupport,ffa", opt);
	bool ok = is_file(ns);
	free(ns);
	free(opt);
	return ok;
}

/* --- riscos-harddisc's postinst, in C ----------------------------------- */

/* The scripts these steps follow: riscos-harddisc 1.0.0072-1's postinst and
   /usr/lib/riscos helpers (SHA-256). Any other gets a warning. */
static const char *const known_scripts[][2] = {
#include "update_scripts.h"
};

static const char *HD, *PK, *SH, *VL;	/* HardDisc4, its !Packages, the package's
					   /usr/share/riscos, our /var/lib/riscos */

/* a package's Control's Components, as paths in HardDisc4 */
static void components(const char *control, struct strs *out)
{
	char *t = slurp(control, NULL);
	struct strs ls = { 0 };
	lines(t, &ls);
	for (int i = 0; i < ls.n; i++) {
		if (strncmp(ls.v[i], "Components:", 11))
			continue;
		const char *p = ls.v[i] + 11;
		while (*p == ' ')
			p++;
		while (*p) {
			const char *e = strchr(p, ',');
			size_t l = e ? (size_t)(e - p) : strlen(p);
			char *c = fmt("%.*s", (int)l, p), *b = strchr(c, '(');
			if (b)
				*b = 0;
			char *s = c;
			while (*s == ' ')
				s++;
			size_t k = strlen(s);
			while (k && s[k - 1] == ' ')
				s[--k] = 0;
			for (char *q = s; *q; q++)
				if (*q == '.')
					*q = '/';
			if (*s)
				push(out, strdup(s));
			free(c);
			if (!e)
				break;
			p = e + 1;
		}
	}
	strs_free(&ls);
	free(t);
}

/* PackMan's Status: its package names (first fields) */
static bool status_has(const char *st, const char *name, char **version)
{
	char *t = slurp(st, NULL);
	struct strs ls = { 0 };
	lines(t, &ls);
	bool r = false;
	for (int i = 0; i < ls.n && !r; i++) {
		char *k = field(ls.v[i], 0, '\t');
		if (k && !strcmp(k, name)) {
			r = true;
			if (version)
				*version = field(ls.v[i], 1, '\t');
		}
		free(k);
	}
	strs_free(&ls);
	free(t);
	return r;
}

/* Status: tab-separated lines, the last without a newline (as PackMan
   writes it): text added on a line of its own */
static void status_add(const char *st, const char *text)
{
	size_t n = 0;
	char *t = slurp(st, &n);
	if (t && n && t[n - 1] != '\n')
		append(st, "\n");
	append(st, text);
	free(t);
}

static bool skip_top(const char *n, bool all)
{
	return !strcmp(n, "Info") || !strcmp(n, "status") || !strcmp(n, "lookat") ||
	       (all && (!strcmp(n, "adopt") || !strcmp(n, "upgrade-from")));
}

/* tidy-packman-names */
static bool present(const char *name)
{
	struct strs c = { 0 };
	char *a = fmt("%s/Info/%s/Control,fff", PK, name), *b = fmt("%s/Info/%s/Control", PK, name);
	components(a, &c);
	components(b, &c);
	free(a);
	free(b);
	bool yes = c.n > 0;
	for (int i = 0; yes && i < c.n; i++) {
		char *p = fmt("%s/%s", HD, c.v[i]);
		yes = exists(p);
		free(p);
	}
	strs_free(&c);
	return yes;
}
static void tidy_packman_names(void)
{
	char *s = fmt("%s/Status", PK), *sf = fmt("%s/Status,fff", PK);
	if (is_file(s) && is_file(sf)) {
		char *t = slurp(sf, NULL);
		struct strs ls = { 0 };
		lines(t, &ls);
		for (int i = 0; i < ls.n; i++) {
			if (!*ls.v[i])
				continue;
			char *n = field(ls.v[i], 0, '\t');
			if (n && !status_has(s, n, NULL) && present(n))
				status_add(s, ls.v[i]);
			free(n);
		}
		strs_free(&ls);
		free(t);
		rm(sf);
	}
	free(s);
	free(sf);
	struct strs ds = { 0 };
	char *pm = fmt("%s/packman", SH);
	list_dir(pm, &ds);
	for (int k = 0; k < ds.n; k++) {
		char *d = fmt("%s/%s", pm, ds.v[k]);
		if (!is_dir(d)) {
			free(d);
			continue;
		}
		char *info = fmt("%s/Info/%s", PK, ds.v[k]);
		if (is_dir(info)) {
			struct strs fs = { 0 };
			list_dir(info, &fs);
			for (int i = 0; i < fs.n; i++) {
				size_t l = typed(fs.v[i], true);
				char *f = fmt("%s/%s", info, fs.v[i]), *plain = fmt("%s/%.*s", info, (int)l, fs.v[i]);
				if (l && is_file(f) && exists(plain))
					rm(f);
				free(f);
				free(plain);
			}
			strs_free(&fs);
		}
		free(info);
		struct strs tops = { 0 };
		list_dir(d, &tops);
		for (int t = 0; t < tops.n; t++) {
			if (skip_top(tops.v[t], false))
				continue;
			struct strs fs = { 0 };
			char *top = fmt("%s/%s", d, tops.v[t]);
			if (is_dir(top))
				walk(d, tops.v[t], false, &fs);
			else
				push(&fs, strdup(tops.v[t]));
			free(top);
			for (int i = 0; i < fs.n; i++) {
				const char *base = strrchr(fs.v[i], '/');
				base = base ? base + 1 : fs.v[i];
				if (!typed(base, true))
					continue;
				char *f = fmt("%s/%s", HD, fs.v[i]), *b = fmt("%s/%.*s", HD, (int)strlen(fs.v[i]) - 4, fs.v[i]);
				if (is_file(f) && exists(b))
					rm(f);
				free(f);
				free(b);
			}
			strs_free(&fs);
		}
		strs_free(&tops);
		free(d);
	}
	strs_free(&ds);
	free(pm);
}

/* a module's version as a number (1.05 -> 105): NAME, any character, then
   D.DD, the first in the file; 0 if none */
static int mod_ver(const char *f, const char *name)
{
	size_t n;
	char *b = slurp(f, &n);
	if (!b)
		return 0;
	size_t m = strlen(name);
	int v = 0;
	for (size_t i = 0; i + m + 5 <= n; i++) {
		if (memcmp(b + i, name, m))
			continue;
		const char *q = b + i + m;
		if (q[0] == '\n')
			continue;
		if (q[1] >= '0' && q[1] <= '9' && q[2] == '.' && q[3] >= '0' && q[3] <= '9' && q[4] >= '0' && q[4] <= '9') {
			v = (q[1] - '0') * 100 + (q[3] - '0') * 10 + (q[4] - '0');
			break;
		}
	}
	free(b);
	return v;
}

/* the !System folders with a Modules folder: !System.NNN.Modules */
static void system_modules(const char *s, struct strs *out)
{
	struct strs n = { 0 };
	list_dir(s, &n);
	for (int i = 0; i < n.n; i++) {
		char *m = fmt("%s/%s/Modules", s, n.v[i]);
		if (is_dir(m))
			push(out, m);
		else
			free(m);
	}
	strs_free(&n);
}

/* a module twice in one folder (plain and ",ffa"): the older goes, the plain
   one kept when they're the same */
static void twice(const char *dir, const char *file, const char *name)
{
	char *p = fmt("%s/%s", dir, file), *t = fmt("%s/%s,ffa", dir, file);
	if (is_file(p) && is_file(t)) {
		if (mod_ver(t, name) > mod_ver(p, name))
			rm(p);
		else
			rm(t);
	}
	free(p);
	free(t);
}

static void place_armeabisupport(void)
{
	char *s = fmt("%s/!Boot/Resources/!System", HD);
	if (!is_dir(s)) {
		free(s);
		return;
	}
	struct strs ms = { 0 };
	system_modules(s, &ms);
	for (int i = 0; i < ms.n; i++)
		twice(ms.v[i], "ARMEABISupport", "ARMEABISupport");
	strs_free(&ms);
	char *o = fmt("%s/TestBed/Modules/ARMEABISupport", HD), *ours = ro(o, "ffa");
	char *sp = fmt("%s/Status", PK), *st = ro(sp, "fff");
	char *a4 = fmt("%s/400/Modules/ARMEABISupport", s), *a3 = fmt("%s/310/Modules/ARMEABISupport", s),
	     *a5 = fmt("%s/500/Modules/ARMEABISupport", s);
	char *f400 = ro(a4, "ffa"), *f310 = ro(a3, "ffa"), *f500 = ro(a5, "ffa");
	bool packman = is_file(st) && status_has(st, "ARMEABISupport", NULL);
	if (!packman) {
		const char *cands[] = { f400, f500, f310, ours }, *best = NULL;
		int bv = 0;
		for (int i = 0; i < 4; i++) {
			int v = mod_ver(cands[i], "ARMEABISupport");
			if (v > bv) {
				best = cands[i];
				bv = v;
			}
		}
		if (best && strcmp(best, f400)) {
			char *nw = fmt("%s.new", f400);
			if (copy_file(best, nw, true))
				move_over(nw, f400);
			free(nw);
		}
	}
	int v400 = mod_ver(f400, "ARMEABISupport");
	if (v400 > 0) {
		if (is_file(f310) && mod_ver(f310, "ARMEABISupport") <= v400)
			rm(f310);
		if (is_file(f500) && mod_ver(f500, "ARMEABISupport") <= v400)
			rm(f500);
	}
	free(o);
	free(ours);
	free(sp);
	free(st);
	free(a4);
	free(a3);
	free(a5);
	free(f400);
	free(f310);
	free(f500);
	free(s);
}

/* f's contents replaced by from's, written in place */
static void write_over(const char *f, const char *from)
{
	size_t n;
	char *b = slurp(from, &n);
	if (b)
		spit(f, b, n);
	free(b);
}

static void place_pthreadticker(void)
{
	char *s = fmt("%s/!Boot/Resources/!System", HD);
	char *o = fmt("%s/TestBed/Modules/PThrTicker", HD), *ours = ro(o, "ffa");
	int ov = mod_ver(ours, "PThreadTicker");
	if (is_dir(s) && ov > 0) {
		bool found = false;
		struct strs ms = { 0 };
		system_modules(s, &ms);
		for (int i = 0; i < ms.n; i++) {
			twice(ms.v[i], "PThrTicker", "PThreadTicker");
			char *p = fmt("%s/PThrTicker", ms.v[i]), *f = ro(p, "ffa");
			if (is_file(f)) {
				found = true;
				if (mod_ver(f, "PThreadTicker") < ov)
					write_over(f, ours);
			}
			free(p);
			free(f);
		}
		strs_free(&ms);
		if (!found) {
			char *t = fmt("%s/310/Modules/PThrTicker,ffa", s);
			copy_file(ours, t, true);
			free(t);
		}
	}
	free(o);
	free(ours);
	free(s);
}

static bool lite(const char *f) { return is_file(f) && contains(f, "lite, RISC OS for Linux test bed"); }

/* lines containing x taken out of f (written in place) */
static void drop_lines(const char *f, const char *x)
{
	char *t = slurp(f, NULL);
	if (!t)
		return;
	struct strs ls = { 0 };
	lines(t, &ls);
	size_t cap = strlen(t) + 2, at = 0;
	char *o = malloc(cap);
	o[0] = 0;
	for (int i = 0; i < ls.n; i++)
		if (!strstr(ls.v[i], x))
			at += (size_t)sprintf(o + at, "%s\n", ls.v[i]);
	spit(f, o, at);
	free(o);
	strs_free(&ls);
	free(t);
}

static void place_iconv(void)
{
	char *s = fmt("%s/!Boot/Resources/!System", HD), *rool = fmt("%s/iconv/Iconv,ffa", SH);
	if (is_dir(s) && is_file(rool)) {
		bool found = false;
		struct strs ms = { 0 };
		system_modules(s, &ms);
		for (int i = 0; i < ms.n; i++) {
			static const char *const names[] = { "Iconv", "Iconv,ffa" };
			for (int k = 0; k < 2; k++) {
				char *f = fmt("%s/%s", ms.v[i], names[k]);
				if (is_file(f)) {
					found = true;
					if (lite(f))
						write_over(f, rool);
				}
				free(f);
			}
		}
		strs_free(&ms);
		if (!found) {
			char *t = fmt("%s/310/Modules/Iconv,ffa", s);
			copy_file(rool, t, true);
			free(t);
		}
		static const char *const tb[] = { "TestBed/Modules/Iconv", "TestBed/Modules/Iconv,ffa" };
		for (int k = 0; k < 2; k++) {
			char *f = fmt("%s/%s", HD, tb[k]);
			if (lite(f))
				rm(f);
			free(f);
		}
		static const char *const bt[] = { "!Boot/Choices/Boot/TestBed", "!Boot/Choices/Boot/TestBed,feb" };
		for (int k = 0; k < 2; k++) {
			char *f = fmt("%s/%s", HD, bt[k]);
			if (is_file(f) && contains(f, "TestBed.Modules.Iconv"))
				drop_lines(f, "TestBed.Modules.Iconv");
			free(f);
		}
	}
	free(s);
	free(rool);
}

static bool line_in(const char *f, const char *line)
{
	char *t = slurp(f, NULL);
	struct strs ls = { 0 };
	lines(t, &ls);
	bool r = false;
	for (int i = 0; i < ls.n && !r; i++)
		r = !strcmp(ls.v[i], line);
	strs_free(&ls);
	free(t);
	return r;
}

/* install-packman-packages */
static void install_packman_packages(void)
{
	if (!is_dir(PK))
		return;
	char *sp = fmt("%s/Status", PK), *st = ro(sp, "fff");
	char *dp = fmt("%s/!Boot/Choices/Boot/Desktop", HD), *dt = ro(dp, "fea");
	char *pm = fmt("%s/packman", SH);
	struct strs ds = { 0 };
	list_dir(pm, &ds);
	for (int k = 0; k < ds.n; k++) {
		const char *name = ds.v[k];
		char *d = fmt("%s/%s", pm, name);
		if (!is_dir(d)) {
			free(d);
			continue;
		}
		char *status = fmt("%s/status", d), *lookat = fmt("%s/lookat", d);
		bool replace = true, go = true;
		if (is_file(status)) {
			char *have = NULL;
			if (is_file(st) && status_has(st, name, &have)) {
				char *sl = slurp(status, NULL), *want = sl ? field(sl, 1, '\t') : NULL;
				char *uf = fmt("%s/upgrade-from", d);
				if (want) {
					size_t wl = strcspn(want, "\r\n");
					want[wl] = 0;
				}
				if (is_file(uf) && have && want && strcmp(have, want) && line_in(uf, have)) {
					struct strs tops = { 0 };
					list_dir(d, &tops);
					for (int t = 0; t < tops.n; t++) {
						if (skip_top(tops.v[t], true))
							continue;
						struct strs fs = { 0 };
						char *top = fmt("%s/%s", d, tops.v[t]);
						if (is_dir(top))
							walk(d, tops.v[t], false, &fs);
						else
							push(&fs, strdup(tops.v[t]));
						free(top);
						for (int i = 0; i < fs.n; i++) {
							const char *base = strrchr(fs.v[i], '/');
							base = base ? base + 1 : fs.v[i];
							size_t bl = typed(base, false) ? strlen(fs.v[i]) - 4 : strlen(fs.v[i]);
							char *b = fmt("%s/%.*s", HD, (int)bl, fs.v[i]);
							rm_any_type(b);
							char *from = fmt("%s/%s", d, fs.v[i]), *to = fmt("%s/%s", HD, fs.v[i]);
							copy_file(from, to, true);
							free(b);
							free(from);
							free(to);
						}
						strs_free(&fs);
					}
					strs_free(&tops);
					char *info = fmt("%s/Info/%s", PK, name), *di = fmt("%s/Info", d);
					rmtree(info);
					copy_tree(di, info, true);
					free(info);
					free(di);
					/* the Status line's version, the rest as it was; no
					   newline added at the end */
					char *t = slurp(st, NULL);
					struct strs ls = { 0 };
					lines(t, &ls);
					size_t cap = (t ? strlen(t) : 0) + strlen(want) + 4, at = 0;
					char *o = malloc(cap);
					o[0] = 0;
					for (int i = 0; i < ls.n; i++) {
						char *n0 = field(ls.v[i], 0, '\t');
						if (i)
							o[at++] = '\n', o[at] = 0;
						if (n0 && !strcmp(n0, name)) {
							const char *rest = strchr(ls.v[i], '\t');
							rest = rest ? strchr(rest + 1, '\t') : NULL;
							at += (size_t)sprintf(o + at, "%s\t%s%s", n0, want, rest ? rest : "");
						} else
							at += (size_t)sprintf(o + at, "%s", ls.v[i]);
						free(n0);
					}
					char *nw = fmt("%s.new", st);
					spit(nw, o, at);
					move_over(nw, st);
					free(nw);
					free(o);
					strs_free(&ls);
					free(t);
					say("PackMan package %s updated from %s to %s.", name, have, want);
				}
				free(uf);
				free(want);
				free(sl);
				free(have);
				go = false;
			} else {
				free(have);
				struct strs c = { 0 };
				char *cp = fmt("%s/Info/Control", d), *cf = ro(cp, "fff");
				components(cf, &c);
				for (int i = 0; i < c.n && go; i++) {
					char *p = fmt("%s/%s", HD, c.v[i]);
					if (exists(p))
						go = false;
					free(p);
				}
				strs_free(&c);
				free(cp);
				free(cf);
				char *ad = fmt("%s/adopt", d);
				if (go && is_file(ad)) {
					char *t = slurp(ad, NULL);
					struct strs ls = { 0 };
					lines(t, &ls);
					for (int i = 0; i < ls.n; i++)
						if (*ls.v[i]) {
							char *p = fmt("%s/%s", HD, ls.v[i]);
							rm_any_type(p);
							free(p);
						}
					strs_free(&ls);
					free(t);
				}
				free(ad);
				replace = true;
			}
		} else {
			char *mark = fmt("%s/packman/%s", VL, name);
			if (exists(mark))
				go = false;
			else {
				bool there = false;
				if (is_file(lookat)) {
					char *t = slurp(lookat, NULL);
					struct strs ls = { 0 };
					lines(t, &ls);
					for (int i = 0; i < ls.n; i++) {
						if (!*ls.v[i])
							continue;
						char *a = fmt("%s/%s", HD, ls.v[i]);
						for (char *q = a + strlen(HD) + 1; *q; q++)
							if (*q == '.')
								*q = '/';
						if (exists(a))
							there = true;
						free(a);
					}
					strs_free(&ls);
					free(t);
				}
				char *vd = fmt("%s/packman", VL);
				mkdirs(vd);
				spits(mark, "");
				free(vd);
				go = !there;
				replace = false;
			}
			free(mark);
		}
		if (go) {
			struct strs tops = { 0 };
			list_dir(d, &tops);
			for (int t = 0; t < tops.n; t++) {
				if (skip_top(tops.v[t], true))
					continue;
				char *from = fmt("%s/%s", d, tops.v[t]), *to = fmt("%s/%s", HD, tops.v[t]);
				copy_tree(from, to, replace);
				free(from);
				free(to);
			}
			strs_free(&tops);
			if (is_file(status)) {
				char *info = fmt("%s/Info/%s", PK, name), *di = fmt("%s/Info", d);
				rmtree(info);
				copy_tree(di, info, true);
				free(info);
				free(di);
				char *sl = slurp(status, NULL);
				if (sl)
					status_add(st, sl);
				free(sl);
			}
			/* look at: Filer_Boot in the Desktop file's BootBoot section,
			   as PackMan does */
			if (is_file(lookat) && is_file(dt)) {
				char *t = slurp(lookat, NULL);
				struct strs ls = { 0 };
				lines(t, &ls);
				for (int i = 0; i < ls.n; i++) {
					if (!*ls.v[i])
						continue;
					char *line = fmt("Filer_Boot IXFS:$.riscos.HardDisc4.%s", ls.v[i]);
					if (!line_in(dt, line)) {
						char *dtt = slurp(dt, NULL);
						struct strs dl = { 0 };
						lines(dtt, &dl);
						bool has = false;
						for (int j = 0; j < dl.n; j++)
							if (!strncmp(dl.v[j], "|Start RISCOS BootBoot", 22))
								has = true;
						if (has) {
							size_t cap = strlen(dtt) + strlen(line) + 4, at = 0;
							char *o = malloc(cap);
							bool inb = false;
							for (int j = 0; j < dl.n; j++) {
								if (!strncmp(dl.v[j], "|Start RISCOS BootBoot", 22))
									inb = true;
								if (inb && !strncmp(dl.v[j], "|End", 4)) {
									at += (size_t)sprintf(o + at, "%s\n", line);
									inb = false;
								}
								at += (size_t)sprintf(o + at, "%s\n", dl.v[j]);
							}
							char *nw = fmt("%s.new", dt);
							spit(nw, o, at);
							move_over(nw, dt);
							free(nw);
							free(o);
						} else {
							char *add = fmt("\n|Start RISCOS BootBoot 0.01 Auto tasks\n%s\n|End\n", line);
							append(dt, add);
							free(add);
						}
						strs_free(&dl);
						free(dtt);
					}
					free(line);
				}
				strs_free(&ls);
				free(t);
			}
		}
		free(status);
		free(lookat);
		free(d);
	}
	strs_free(&ds);
	free(pm);
	free(sp);
	free(st);
	free(dp);
	free(dt);
}

/* lines added to f (each with a newline) when it hasn't x */
static void add_unless(const char *f, const char *x, const char *const *add)
{
	if (!is_file(f) || contains(f, x))
		return;
	for (; *add; add++) {
		append(f, *add);
		append(f, "\n");
	}
}

static const char *const folio_old[] = {
	"| Folio opens PDF files (filetype &ADF) when they're double-clicked. Delete",
	"| this file to choose another PDF viewer: it's put here once (riscos-harddisc).",
	"If \"<Folio$Dir>\"<>\"\" Then Set Alias$@RunType_ADF /<Folio$Dir>.!Run %%*0",
	"If \"<File$Type_ADF>\"=\"\" Then Set File$Type_ADF PDF", NULL
};
static const char *const folio_new[] = {
	"| Folio opens PDF files (filetype &ADF) when they're double-clicked. Delete",
	"| this file to choose another PDF viewer: it's put here once (riscos-harddisc).",
	"| A macro, so it doesn't matter whether the boot has seen Folio yet.",
	"SetMacro Alias$@RunType_ADF If \"<Folio$Dir>\"<>\"\" Then /<Folio$Dir>.!Run %%*0 Else Error 0 Folio, the PDF viewer, "
	"hasn't been seen: open the directory it's in",
	"If \"<File$Type_ADF>\"=\"\" Then Set File$Type_ADF PDF", NULL
};
static char *joined(const char *const *l)
{
	size_t n = 0;
	for (const char *const *p = l; *p; p++)
		n += strlen(*p) + 1;
	char *s = malloc(n + 1), *o = s;
	for (const char *const *p = l; *p; p++)
		o += sprintf(o, "%s\n", *p);
	return s;
}

/* awk's [[:space:]]*$ after "AddTinyDir IXFS:$" or "AddTinyDir IXFS::ROL.$" */
static bool tiny_dir_line(const char *l)
{
	static const char *const forms[] = { "AddTinyDir IXFS:$", "AddTinyDir IXFS::ROL.$" };
	for (int k = 0; k < 2; k++) {
		const char *p = strstr(l, forms[k]);
		if (!p)
			continue;
		p += strlen(forms[k]);
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\v' || *p == '\f')
			p++;
		if (!*p)
			return true;
	}
	return false;
}

static void harddisc_postinst(const char *stage)
{
	char *hd = fmt("%s\\riscos\\HardDisc4", D), *pk = fmt("%s/!Boot/Resources/!Packages", hd);
	char *sh = fmt("%s\\data\\usr\\share\\riscos", stage), *vl = fmt("%s\\root\\var\\lib\\riscos", U);
	HD = hd, PK = pk, SH = sh, VL = vl;
	mkdirs(vl);

	/* the scripts these steps were written from? */
	struct strs scripts = { 0 };
	push(&scripts, fmt("%s\\control\\postinst", stage));
	char *lib = fmt("%s\\data\\usr\\lib\\riscos", stage);
	struct strs ln = { 0 };
	list_dir(lib, &ln);
	for (int i = 0; i < ln.n; i++)
		push(&scripts, fmt("%s\\%s", lib, ln.v[i]));
	strs_free(&ln);
	free(lib);
	int unknown = 0;
	for (int i = 0; i < scripts.n; i++) {
		char h[65];
		if (!sha256(scripts.v[i], h))
			continue;
		bool known = false;
		for (size_t k = 0; k < sizeof known_scripts / sizeof *known_scripts; k++)
			known |= !strcmp(known_scripts[k][1], h);
		if (!known) {
			const char *b = strrchr(scripts.v[i], '\\');
			say("W: riscos-harddisc's %s isn't the one RoWin knows: RoWin did the steps it knows", b ? b + 1 : scripts.v[i]);
			unknown++;
		}
	}
	strs_free(&scripts);

	tidy_packman_names();
	place_armeabisupport();
	place_pthreadticker();
	place_iconv();

	char *bd = fmt("%s/!Boot/Choices/Boot", hd);
	char *op = fmt("%s/PreDesk/TestBed", bd), *old = ro(op, "feb");
	char *t1 = fmt("%s/TestBed", bd), *t2 = fmt("%s/TestBed,feb", bd);
	if (is_file(old) && !exists(t1) && !exists(t2)) {
		const char *b = strrchr(old, '/');
		char *to = fmt("%s/%s", bd, b + 1);
		move_over(old, to);
		free(to);
	}
	char *tb = ro(t1, "feb");
	static const char *const mbuf[] = {
		"| MbufManager (DCI4 network buffers): in every RISC OS 5 ROM, and in this",
		"| one from 5.31-7; !Omni's LanManFS and Access need it",
		"RMEnsure MbufManager 0 RMLoad <IXFS$HardDisc4>.TestBed.Modules.MbufRes",
		"RMEnsure MbufManager 0 RMLoad <IXFS$HardDisc4>.TestBed.Modules.MManager", NULL
	};
	add_unless(tb, "MbufManager", mbuf);
	static const char *const overlay[] = {
		"| LinuxOverlay: video overlays for VideoOverlay (Reel), on rol-fb's overlay",
		"| plane (the display hardware scales the video and changes it at the", "| vertical blank)",
		"RMEnsure LinuxOverlay 0 RMLoad <IXFS$HardDisc4>.TestBed.Modules.LinuxOverlay", NULL
	};
	add_unless(tb, "LinuxOverlay", overlay);
	static const char *const scsi[] = {
		"| SCSILinux: FileCore discs (USB sticks and SD cards in RISC OS's own format)",
		"| as SCSI:: drives, through Linux; needs RISC OS 5.31-10 (SCSIFS in the ROM)",
		"RMEnsure SCSILinux 0 RMLoad <IXFS$HardDisc4>.TestBed.Modules.SCSILinux", NULL
	};
	add_unless(tb, "SCSILinux", scsi);
	static const char *const mme[] = {
		"| MemMapEntries: the page mapping calls (OS_FindMemMapEntries,",
		"| OS_SetMemMapEntries, OS_ReadMemMapEntries) that programs with their own",
		"| virtual memory use (Photodesk); RISC OS for Linux's kernel has none",
		"RMEnsure MemMapEntries 0 RMLoad <IXFS$HardDisc4>.TestBed.Modules.MemMapEntries", NULL
	};
	add_unless(tb, "MemMapEntries", mme);
	/* *IXRun: an earlier line, with its comment, replaced */
	if (is_file(tb) && contains(tb, "Alias$IXRun")) {
		char *t = slurp(tb, NULL);
		struct strs ls = { 0 };
		lines(t, &ls);
		size_t at = 0;
		char *o = malloc(strlen(t) + ls.n + 2);
		bool skip = false;
		for (int i = 0; i < ls.n; i++) {
			const char *l = ls.v[i];
			if (!strncmp(l, "| *IXRun", 8)) {
				skip = true;
				continue;
			}
			if (skip && !strncmp(l, "| ", 2))
				continue;
			if (strstr(l, "Alias$IXRun")) {
				skip = false;
				continue;
			}
			skip = false;
			at += (size_t)sprintf(o + at, "%s\n", l);
		}
		char *nw = fmt("%s.new", tb);
		spit(nw, o, at);
		move_over(nw, tb);
		free(nw);
		free(o);
		strs_free(&ls);
		free(t);
	}
	static const char *const ixrun[] = {
		"| *IXRun goes through *LinuxUser: rol-cmd runs the command (through the",
		"| shell, so the path is searched) as RISC OS's own Linux user, with no",
		"| password, protected or not (IXSupport's own needs Linux programs and a",
		"| terminal in RISC OS's view of the files, which protected RISC OS hasn't)",
		"Set Alias$IXRun LinuxUser %%*0", NULL
	};
	add_unless(tb, "Alias$IXRun", ixrun);

	/* !DiscIcon from its own file in Tasks, not Pinboard's */
	char *tk = fmt("%s/Tasks", bd);
	if (is_dir(tk)) {
		char *pp = fmt("%s/Pinboard", tk), *pb = ro(pp, "feb");
		if (is_file(pb) && contains(pb, "!DiscIcon"))
			drop_lines(pb, "!DiscIcon");
		if (is_file(pb)) {
			char *t = slurp(pb, NULL);
			struct strs ls = { 0 };
			lines(t, &ls);
			bool any = false;
			for (int i = 0; i < ls.n; i++)
				any |= tiny_dir_line(ls.v[i]);
			if (any) {
				size_t at = 0;
				char *o = malloc(strlen(t) + ls.n + 2);
				for (int i = 0; i < ls.n; i++)
					if (!tiny_dir_line(ls.v[i]))
						at += (size_t)sprintf(o + at, "%s\n", ls.v[i]);
				spit(pb, o, at);
				free(o);
			}
			strs_free(&ls);
			free(t);
		}
		char *di = fmt("%s/DiscIcon", tk), *dif = fmt("%s/DiscIcon,feb", tk);
		if (!exists(di) && !exists(dif))
			spits(dif, "| DiscIcon: HardDisc4, USB discs and SD cards as drive icons\n"
				   "X Filer_Run <IXFS$HardDisc4>.!Boot.Resources.!DiscIcon\n");
		free(di);
		free(dif);
		free(pp);
		free(pb);
	}

	install_packman_packages();

	/* Folio opens PDFs: put there once */
	char *fs = fmt("%s/packman/FolioPDF", vl), *fp = fmt("%s/FolioPDF", tk), *ff = ro(fp, "feb");
	char *fo = joined(folio_old), *fn = joined(folio_new);
	if (is_file(ff)) {
		char *t = slurp(ff, NULL);
		if (t && !strcmp(t, fo))
			spits(ff, fn);
		free(t);
	}
	if (is_dir(tk) && !exists(fs)) {
		if (!exists(ff))
			spits(ff, fn);
		char *vd = fmt("%s/packman", vl);
		mkdirs(vd);
		spits(fs, "");
		free(vd);
	}
	free(fs);
	free(fp);
	free(ff);
	free(fo);
	free(fn);

	free(tb);
	tb = ro(t1, "feb");
	static const char *const codec[] = {
		"| LinuxCodec: Linux's video decoders (VideoCore's H.264 on a Pi 3 or 4) for",
		"| RISC OS programs; on machines without one, LinuxCodec_Open says so and", "| programs decode in software",
		"RMEnsure LinuxCodec 0 RMLoad <IXFS$HardDisc4>.TestBed.Codec.LinuxCodec", NULL
	};
	add_unless(tb, "LinuxCodec", codec);
	static const char *const vc[] = {
		"| VideoCore stand-ins (VCHIQ, BCMSupport, PCI over Linux's /dev/vchiq and",
		"| /dev/vcio): ReelHWAccel's H.264 decoding and encoding for Reel, Matinee",
		"| and FFmpeg on a Pi 3 or 4. Only there: ROL$VideoCore is 0 on other machines",
		"| (the Pi 5 and CM5 have a /dev/vchiq, but no H.264 decoder).",
		"If \"<ROL$VideoCore>\"<>\"0\" Then IfThere IXFS:$.dev.vchiq Then Obey <IXFS$HardDisc4>.TestBed.Codec.LoadVC", NULL
	};
	add_unless(tb, "LoadVC", vc);
	if (is_file(tb) && contains(tb, "dev.vchiq Then Obey") && !contains(tb, "ROL$VideoCore")) {
		char *t = slurp(tb, NULL);
		struct strs ls = { 0 };
		lines(t, &ls);
		size_t at = 0;
		char *o = malloc(strlen(t) + (size_t)ls.n * 40 + 2);
		static const char from[] = "IfThere IXFS:$.dev.vchiq Then Obey";
		for (int i = 0; i < ls.n; i++) {
			const char *l = ls.v[i], *p = strstr(l, from);
			if (!strcmp(l, "| and FFmpeg on a Pi 3 or 4. Only where Linux has a VideoCore."))
				l = "| and FFmpeg on a Pi 3 or 4. Only there: ROL$VideoCore is 0 on other machines";
			else if (p) {
				at += (size_t)sprintf(o + at, "%.*sIf \"<ROL$VideoCore>\"<>\"0\" Then %s\n", (int)(p - l), l, p);
				continue;
			}
			at += (size_t)sprintf(o + at, "%s\n", l);
		}
		spit(tb, o, at);
		free(o);
		strs_free(&ls);
		free(t);
	}
	static const char *const nvme[] = {
		"| NVMe drives in RISC OS's own format, as on a machine running RISC OS",
		"| itself: RISC OS Open's NVMeFS and NVMeFiler, on the NVMeDriver for RISC",
		"| OS on Linux. Only where Linux lists such a drive.",
		"IfThere IXFS:$.riscos.mediactl.nvme Then Obey <IXFS$HardDisc4>.TestBed.NVMe.Load", NULL
	};
	add_unless(tb, "TestBed.NVMe.Load", nvme);
	static const char *const scrap[] = {
		"| Wimp$ScrapDir without the disc name: the C library (tmpnam, tmpfile)",
		"| reads it into 69 characters and IXFS::ROL.$.riscos.HardDisc4.!Boot...",
		"| is 70, so C programs' temporary files went to $.tmp on the current disc",
		"If \"<Wimp$ScrapDir>\" = \"IXFS::ROL.$.riscos.HardDisc4.!Boot.Resources.!Scrap.ScrapDirs.ScrapDir\" Then Set "
		"Wimp$ScrapDir <IXFS$HardDisc4>.!Boot.Resources.!Scrap.ScrapDirs.ScrapDir",
		"If \"<Wimp$Scrap>\" = \"IXFS::ROL.$.riscos.HardDisc4.!Boot.Resources.!Scrap.ScrapDirs.ScrapDir.ScrapFile\" Then "
		"Set Wimp$Scrap <IXFS$HardDisc4>.!Boot.Resources.!Scrap.ScrapDirs.ScrapDir.ScrapFile", NULL
	};
	add_unless(tb, "Wimp$ScrapDir", scrap);
	/* every command through *X, so one that fails stops nothing else */
	if (is_file(tb)) {
		char *t = slurp(tb, NULL);
		struct strs ls = { 0 };
		lines(t, &ls);
		size_t at = 0;
		char *o = malloc(strlen(t) + (size_t)ls.n * 3 + 2);
		for (int i = 0; i < ls.n; i++) {
			const char *l = ls.v[i], *p = l;
			while (*p == ' ' || *p == '\t')
				p++;
			bool keep = !*p || *p == '|' || ((*p == 'X' || *p == 'x') && (p[1] == ' ' || p[1] == '\t'));
			at += (size_t)sprintf(o + at, keep ? "%s\n" : "X %s\n", keep ? l : p);
		}
		char *nw = fmt("%s.new", tb);
		spit(nw, o, at);
		move_over(nw, tb);
		free(nw);
		free(o);
		strs_free(&ls);
		free(t);
	}
	free(tb);
	free(t1);
	free(t2);
	free(op);
	free(old);
	free(tk);
	free(bd);
	if (unknown)
		say("W: tell RoWin's developer: this HardDisc4 may need steps RoWin doesn't do yet");
	free(hd);
	free(pk);
	free(sh);
	free(vl);
}

static bool put_harddisc(const char *deb)
{
	char *st = fmt("%s\\stage", U), *data = fmt("%s\\data", st), *ctl = fmt("%s\\control", st);
	char *hd = fmt("%s\\riscos\\HardDisc4", D), *src = NULL;
	bool ok = false, zip = ends(deb, ".zip");
	if (zip) {
		/* RoMac's copy of a HardDisc4 (hd4\ in the zip): no postinst */
		rmtree(st);
		ok = untar(deb, data, NULL);
		src = fmt("%s\\hd4", data);
	} else if (deb_parts(deb, st)) {
		char *dt = part_name(st, "data.tar"), *ct = part_name(st, "control.tar");
		ok = dt && ct && untar(dt, data, NULL) && untar(ct, ctl, NULL);
		free(dt);
		free(ct);
		src = fmt("%s\\riscos\\HardDisc4", data);
	}
	if (!ok || !is_dir(src)) {
		say("E: no HardDisc4 in %s", deb);
		ok = false;
		goto out;
	}
	struct strs files = { 0 }, dirs = { 0 };
	walk(src, "", true, &dirs);
	walk(src, "", false, &files);
	qsort(files.v, (size_t)files.n, sizeof *files.v, cmp_str);
	for (int i = 0; i < dirs.n; i++) {
		char *d = fmt("%s/%s", hd, dirs.v[i]);
		mkdirs(d);
		free(d);
	}
	for (int i = 0; i < files.n; i++) {
		const char *f = files.v[i];
		size_t l = strlen(f);
		/* a file RISC OS has under its plain name gives way to the
		   package's NAME,xxx */
		if (l > 4 && f[l - 4] == ',' && hex3(f + l - 3, true)) {
			char *plain = fmt("%s/%.*s", hd, (int)l - 4, f);
			if (is_file(plain))
				rm(plain);
			free(plain);
		}
		char *from = fmt("%s/%s", src, f), *to = fmt("%s/%s", hd, f), *nw = fmt("%s.dpkg-new", to);
		if (copy_file(from, nw, true))
			move_over(nw, to);
		free(from);
		free(to);
		free(nw);
	}
	/* files the version before had and this one hasn't */
	char *fd = fmt("%s\\files", U), *list = fmt("%s\\riscos-harddisc", fd);
	mkdirs(fd);
	char *was = slurp(list, NULL);
	if (was) {
		struct strs old = { 0 };
		lines(was, &old);
		for (int i = 0; i < old.n; i++) {
			const char *k = old.v[i];
			if (*k && !bsearch(&k, files.v, (size_t)files.n, sizeof *files.v, cmp_str)) {
				char *p = fmt("%s/%s", hd, k);
				rm(p);
				free(p);
			}
		}
		strs_free(&old);
		free(was);
	}
	size_t cap = 1, at = 0;
	for (int i = 0; i < files.n; i++)
		cap += strlen(files.v[i]) + 1;
	char *o = malloc(cap);
	for (int i = 0; i < files.n; i++)
		at += (size_t)sprintf(o + at, "%s\n", files.v[i]);
	spit(list, o, at);
	free(o);
	free(fd);
	free(list);
	strs_free(&files);
	strs_free(&dirs);
	char *pi = fmt("%s\\postinst", ctl);
	if (!zip && is_file(pi))
		harddisc_postinst(st);
	free(pi);
out:
	rmtree(st);
	free(st);
	free(data);
	free(ctl);
	free(hd);
	free(src);
	return ok;
}

static bool install_one(const char *p, const char *v, int n, int total)
{
	say("pmstatus:%s:%d:Downloading %s (%s)", p, n * 100 / total, p, v);
	char *deb = get_deb(p, v);
	if (!deb)
		return false;
	char *from = installed(p);
	if (from)
		say("Unpacking %s (%s) over (%s) ...", p, v, from);
	else
		say("Unpacking %s (%s) ...", p, v);
	free(from);
	say("pmstatus:%s:%d:Installing %s (%s)", p, (n * 100 + 50) / total, p, v);
	bool ok = !strcmp(p, "riscos-rom")	  ? put_rom(deb)
		  : !strcmp(p, "riscos-support") ? put_support(deb)
						  : put_harddisc(deb);
	if (!ok) {
		say("E: %s (%s) couldn't be installed", p, v);
		free(deb);
		return false;
	}
	set_installed(p, v);
	say("Setting up %s (%s) ...", p, v);
	rm(deb);
	free(deb);
	return true;
}

static int install(void)
{
	char *todo[PKGS_N] = { 0 };
	int total = 0;
	for (int k = 0; k < PKGS_N; k++)
		if ((todo[k] = upgrade_to(PKGS[k])))
			total++;
	if (!total) {
		say("0 upgraded, 0 newly installed, 0 to remove and 0 not upgraded.");
		return 0;
	}
	say("The following packages will be upgraded:");
	char names[200] = "";
	for (int k = 0; k < PKGS_N; k++)
		if (todo[k]) {
			strcat(names, " ");
			strcat(names, PKGS[k]);
		}
	say("%s", names);
	int i = 0, rc = 0;
	for (int k = 0; k < PKGS_N && !rc; k++)
		if (todo[k]) {
			if (!install_one(PKGS[k], todo[k], i, total))
				rc = 100;
			i++;
		}
	for (int k = 0; k < PKGS_N; k++)
		free(todo[k]);
	if (!rc)
		say("%d upgraded, 0 newly installed, 0 to remove and 0 not upgraded.", total);
	return rc;
}

static int rollback(const char *v)
{
	char *rb = fmt("%s\\rollback", U), *rv = fmt("%s\\version", rb), *ri = fmt("%s\\RISCOS.IMG", rb);
	char *have = slurp(rv, NULL);
	if (have)
		have[strcspn(have, "\r\n")] = 0;
	int rc = 0;
	if (have && !strcmp(have, v) && is_file(ri)) {
		char *img = fmt("%s\\RISCOS.IMG", D), *nw = fmt("%s\\RISCOS.IMG.new", D), *cur = fmt("%s.cur", ri);
		char *ci = installed("riscos-rom");
		/* (a new RISC OS waiting for the next start is the current one) */
		copy_file(is_file(nw) ? nw : img, cur, true);
		copy_file(ri, nw, true);
		if (!move_over(nw, img))
			say("The RISC OS put back is used from RoWin's next start.");
		move_over(cur, ri);
		char *line = fmt("%s\n", ci ? ci : "");
		spits(rv, line);
		free(line);
		set_installed("riscos-rom", v);
		say("Setting up riscos-rom (%s) ...", v);
		free(img);
		free(nw);
		free(cur);
		free(ci);
	} else if (!install_one("riscos-rom", v, 0, 1))
		rc = 100;
	free(have);
	free(rb);
	free(rv);
	free(ri);
	return rc;
}

/* the app's RISC OS and native files, where newer than what's installed */
static void adopt(const char *res)
{
	char *vf = fmt("%s\\versions", res), *t = slurp(vf, NULL);
	free(vf);
	if (!t)
		return;
	struct strs ls = { 0 };
	lines(t, &ls);
	for (int k = 0; k < PKGS_N; k++) {
		char *a = NULL;
		for (int i = 0; i < ls.n && !a; i++) {
			char *p = field(ls.v[i], 0, ' ');
			if (p && !strcmp(p, PKGS[k]))
				a = field(ls.v[i], 1, ' ');
			free(p);
		}
		if (!a)
			continue;
		char *i = installed(PKGS[k]);
		if (k == 2) {	/* HardDisc4: only recorded, never replaced */
			if (!i)
				set_installed(PKGS[k], a);
		} else if (!i || vcmp(a, i) == 1) {
			if (k == 0) {
				char *f = fmt("%s\\RISCOS.IMG", res), *to = fmt("%s\\RISCOS.IMG", D);
				copy_file(f, to, true);
				free(f);
				free(to);
			} else {
				static const char *const nf[] = { "NativeSupport,ffa", "NativeBoot,feb" };
				for (int j = 0; j < 2; j++) {
					char *f = fmt("%s\\native\\%s", res, nf[j]), *to = fmt("%s\\opt\\riscos\\%s", D, nf[j]);
					if (is_file(f))
						copy_file(f, to, true);
					free(f);
					free(to);
				}
			}
			set_installed(PKGS[k], a);
		}
		free(i);
		free(a);
	}
	strs_free(&ls);
	free(t);
}

static void setup(const char *data)
{
	snprintf(D, sizeof D, "%s", data);
	snprintf(U, sizeof U, "%s\\updates", D);
	snprintf(L, sizeof L, "%s\\lists", U);
	REPO = getenv("ROL_REPO");
	if (!REPO || !*REPO)
		REPO = "https://adyoull.github.io/riscos-rolpkg";
	PINS_URL = getenv("RUNWAY_PINS_URL");
	if (!PINS_URL || !*PINS_URL)
		PINS_URL = "https://raw.githubusercontent.com/davidpsharp/romac-packages/main/tested-releases";
	mkdirs(L);
	char *f = fmt("%s\\files", U), *r = fmt("%s\\rollback", U), *i = fmt("%s\\installed", U);
	mkdirs(f);
	mkdirs(r);
	if (!exists(i))
		spits(i, "");
	free(f);
	free(r);
	free(i);
}

void win_update_adopt(const char *data, const char *res)
{
	setup(data);
	adopt(res);
}

int win_update(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: --rowin-update DATA info|check|install|rollback V|adopt RES|vcmp A B\n");
		return 2;
	}
	setup(argv[0]);
	const char *cmd = argv[1];
	int rc = 0;
	if (!strcmp(cmd, "info"))
		info();
	else if (!strcmp(cmd, "check")) {
		if (!(rc = check()))
			info();
	} else if (!strcmp(cmd, "install")) {
		if (!(rc = install()))
			info();
	} else if (!strcmp(cmd, "rollback") && argc > 2) {
		if (!(rc = rollback(argv[2])))
			info();
	} else if (!strcmp(cmd, "adopt") && argc > 2)
		adopt(argv[2]);
	else if (!strcmp(cmd, "vcmp") && argc > 3)
		say("%d", vcmp(argv[2], argv[3]));
	else {
		fprintf(stderr, "--rowin-update: unknown command %s\n", cmd);
		rc = 2;
	}
	fflush(stdout);
	return rc;
}
