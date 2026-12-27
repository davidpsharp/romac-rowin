/*
 * integ.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RoWin's side of the host integration task (HardDisc4's
 * !Boot.Resources.!RoWin, the task "RoWin"; the same !Run and !RunImage as
 * RoMac's !RoMac): the clipboard both ways, files and other things dropped
 * on the window, and drags out of RISC OS onto the Explorer. As RoMac's
 * (apps/romac/macwin.m), through the same files in IXFS:$.riscos.host
 * (ROOT\riscos\host here), which the task polls:
 *
 *   clip-mac, clip-mac-spr,ff9, clip-mac-png,b60, clip-mac-new
 *                 Windows's clipboard for RISC OS (text as Latin-1 with LF
 *                 line ends; an image with no text as a sprite and a PNG)
 *   clip-ro, clip-ro-new
 *                 a RISC OS program's clipboard, for Windows's
 *   drop          RISC OS paths, one a line, given to what's under the
 *                 pointer ("#paste" first: to the window with the caret;
 *                 "*" before a name RoWin made up: Text, Image, Link)
 *   dragstart, drag-ok, drag-no
 *                 at each press: whether what's under the pointer could be
 *                 dragged out (a window's work area or icons) or not
 *   dragout N, dragout-open, dragout-no, dragout-cancel, dragout-done
 *                 a drag that left the window: the task opens a window
 *                 under RISC OS's pointer, RoWin lets the button go, what
 *                 was dragged lands in out\N, and RoWin makes it a
 *                 Windows drag of those files
 *
 * The names are the same as RoMac's, Mac in them included, as the task is
 * shared. RISC OS's file types are ",xxx" on names here, as IXFS keeps them
 * on Windows.
 *
 * RUNWAY_NO_CLIPBOARD=1 leaves the clipboard alone; RUNWAY_NO_DRAGOUT=1
 * keeps drags in RISC OS.
 */
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <shellapi.h>
#include "host.h"
#include "win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

enum { R_MOUSE = 0, R_KEYDOWN = 1, R_KEYUP = 2 };

static HWND win;
static bool on;			/* the host folder is there */
static bool scripted;		/* a test's events, not a person */
static wchar_t dirw[MAX_PATH];	/* ROOT\riscos\host */
static wchar_t rootw[MAX_PATH];	/* ROOT */

/* ---- the host folder's files ---- */

static void pathw(const char *name, wchar_t *out, size_t n)
{
	_snwprintf(out, n, L"%ls\\%hs", dirw, name);
}

/* written whole, then renamed into place, so RISC OS never sees half */
static bool write_whole(const wchar_t *p, const void *d, size_t n)
{
	wchar_t t[MAX_PATH + 8];
	_snwprintf(t, MAX_PATH + 8, L"%ls.tmp~", p);
	HANDLE f = CreateFileW(t, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return false;
	DWORD put = 0;
	bool ok = n == 0 || (WriteFile(f, d, (DWORD)n, &put, NULL) && put == n);
	CloseHandle(f);
	if (!ok || !MoveFileExW(t, p, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(t);
		return false;
	}
	return true;
}

/* the task's signals: after one, "ready", the only file it looks for at
   each poll (one IXFS look-up, not five: they cost the most of an idle
   RISC OS on Windows) */
static bool integ_signal(const char *name)
{
	static const char *const s[] = { "drop", "refresh", "dragstart", "dragout", "clip-mac-new", "mode" };
	for (size_t i = 0; i < sizeof s / sizeof *s; i++)
		if (!strcmp(name, s[i]))
			return true;
	return false;
}

static void integ_flag(void);

static void integ_write(const char *name, const void *d, size_t n)
{
	wchar_t p[MAX_PATH];
	pathw(name, p, MAX_PATH);
	write_whole(p, d, n);
	if (integ_signal(name)) {
		pathw("ready", p, MAX_PATH);
		write_whole(p, "", 0);
		integ_flag();
	}
}

/* an empty file for the !RoWin task (such as "refresh") */
void integ_write_flag(const char *name)
{
	integ_write(name, "", 0);
}

/* a file the task saved here: IXFS may have put its type on the name
   (",fff"); the path of the first whose name is name or name,xxx */
static bool integ_find(const char *name, wchar_t *out, size_t n)
{
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\%hs*", dirw, name);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	size_t l = strlen(name);
	bool found = false;
	do {
		size_t fl = wcslen(fd.cFileName);
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
		    (fl == l || (fl == l + 4 && fd.cFileName[l] == L','))) {
			_snwprintf(out, n, L"%ls\\%ls", dirw, fd.cFileName);
			found = true;
		}
	} while (!found && FindNextFileW(h, &fd));
	FindClose(h);
	return found;
}

static bool integ_take(const char *name)
{
	wchar_t f[MAX_PATH];
	if (!integ_find(name, f, MAX_PATH))
		return false;
	DeleteFileW(f);
	return true;
}

static void integ_remove(const char *name)
{
	while (integ_take(name))
		;
}

static uint8_t *read_file(const wchar_t *p, size_t *len)
{
	HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return NULL;
	LARGE_INTEGER sz;
	uint8_t *d = NULL;
	if (GetFileSizeEx(f, &sz) && sz.QuadPart < 256 * 1024 * 1024) {
		d = malloc((size_t)sz.QuadPart + 1);
		DWORD got = 0;
		if (d && (!ReadFile(f, d, (DWORD)sz.QuadPart, &got, NULL) || got != sz.QuadPart)) {
			free(d);
			d = NULL;
		}
		*len = (size_t)sz.QuadPart;
	}
	CloseHandle(f);
	return d;
}

/* the task's flag word (its address in flag-at, hex), set to 1 after
   "ready": the task reads the word at each poll, and looks through IXFS for
   "ready" only when it's set (or every 5 s). Written only where the next
   word is the task's "FLWR", so an address left from before a restart is
   never written. The word is data, never code: Tarmac needs no word of it. */
static double now_s(void) { return (double)win_clock_ns(1) / 1e9; }

/* where the task's words are (flag-at); 0 if it hasn't started */
static gaddr integ_words(void)
{
	wchar_t f[MAX_PATH];
	size_t len = 0;
	uint8_t *d = integ_find("flag-at", f, MAX_PATH) ? read_file(f, &len) : NULL;
	if (!d)
		return 0;
	char s[16] = { 0 };
	memcpy(s, d, len < 15 ? len : 15);
	free(d);
	gaddr a = (gaddr)strtoul(s, NULL, 16);
	uint32_t magic = 0;
	if (!a || (a & 3) || !mem_ok(a, 8, true))
		return 0;
	mem_copy_in(&magic, a + 4, 4);
	return magic == 0x52574C46u ? a : 0;
}

static void integ_flag(void)
{
	gaddr a = integ_words();
	uint32_t one = 1;
	if (a)
		mem_copy_out(a, &one, 4);
}

/* The desktop's X eigen factor, as the task has it in the words after its
   flag (the mode change on the socket doesn't give it), with the size of the
   mode it's for; -1 until the task has started. As RoMac's ro_eigen. */
int integ_eigen(int *w, int *h)
{
	static gaddr at;
	static double looked;
	uint32_t v[4];
	*w = *h = 0;
	if (!on)
		return -1;
	if (at && (!mem_ok(at, 16, false) || (mem_copy_in(v, at, 16), v[1] != 0x52574C46u)))
		at = 0;
	if (!at) {
		if (now_s() - looked < 0.5)
			return -1;
		looked = now_s();
		at = integ_words();
		if (!at || !mem_ok(at, 16, false)) {
			at = 0;
			return -1;
		}
		mem_copy_in(v, at, 16);
	}
	if (v[2] >> 16 != 0x4549u)
		return -1;
	*w = (int)(v[3] & 0xFFFF), *h = (int)(v[3] >> 16);
	return (int)(v[2] & 0xFF);
}

/* a mode with eigen factors for the task to change to: "W H X Y" */
void integ_write_mode(const char *m, size_t n)
{
	integ_write("mode", m, n);
}

/* a folder and everything in it */
static void remove_tree(const wchar_t *p)
{
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", p);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
				continue;
			wchar_t q[MAX_PATH];
			_snwprintf(q, MAX_PATH, L"%ls\\%ls", p, fd.cFileName);
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				remove_tree(q);
			else {
				SetFileAttributesW(q, FILE_ATTRIBUTE_NORMAL);
				DeleteFileW(q);
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(p);
}

static bool copy_tree(const wchar_t *from, const wchar_t *to)
{
	DWORD a = GetFileAttributesW(from);
	if (a == INVALID_FILE_ATTRIBUTES)
		return false;
	if (!(a & FILE_ATTRIBUTE_DIRECTORY))
		return CopyFileW(from, to, FALSE);
	CreateDirectoryW(to, NULL);
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", from);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return true;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t a2[MAX_PATH], b2[MAX_PATH];
		_snwprintf(a2, MAX_PATH, L"%ls\\%ls", from, fd.cFileName);
		_snwprintf(b2, MAX_PATH, L"%ls\\%ls", to, fd.cFileName);
		copy_tree(a2, b2);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return true;
}

/* ---- paths: Windows's, as RISC OS names them ---- */

/* a ",xxx" RISC OS type at a name's end: IXFS shows the name without it */
static size_t untyped_len(const char *p, size_t l)
{
	if (l > 4 && p[l - 4] == ',' && isxdigit((unsigned char)p[l - 3]) && isxdigit((unsigned char)p[l - 2]) &&
	    isxdigit((unsigned char)p[l - 1]))
		return l - 4;
	return l;
}

/* a guest path as RISC OS's: IXFS:$..., with '/' and '.' swapped and a
   space as a hard space; a ",xxx" type on the last name goes */
static bool ro_of_guest(const char *g, char *out, size_t n)
{
	size_t o = (size_t)snprintf(out, n, "IXFS:$");
	const char *end = g + strlen(g), *leaf = strrchr(g, '/');
	if (leaf && !strchr(leaf + 1, '.'))
		end = g + untyped_len(g, (size_t)(end - g));
	for (const char *p = g; p < end; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 32 || o + 2 >= n)
			return false;
		out[o++] = c == '/' ? '.' : c == '.' ? '/' : c == ' ' ? (char)160 : (char)c;
	}
	out[o] = 0;
	return true;
}

/* a Windows path's place in RISC OS's tree: in RoWin's data folder, or on
   a drive on the icon bar (/riscos/media/NAME); false for anywhere else */
static bool guest_of(const wchar_t *wp, char *g, size_t n)
{
	wchar_t full[MAX_PATH];
	if (!GetFullPathNameW(wp, MAX_PATH, full, NULL))
		return false;
	size_t rl = wcslen(rootw);
	const wchar_t *rest = NULL;
	char head[64] = "";
	wchar_t netrest[MAX_PATH];
	if (rl && !_wcsnicmp(full, rootw, rl) && (full[rl] == L'\\' || !full[rl]))
		rest = full + rl;
	else if (win_media_unc(full, head, sizeof head, netrest, MAX_PATH))	/* a network share's */
		rest = netrest;
	else if (full[0] && full[1] == L':' && full[2] == L'\\') {
		char name[40];
		if (!win_media_name(full[0], name, sizeof name))
			return false;
		snprintf(head, sizeof head, "/riscos/media/%s", name);
		rest = full + 2;
	} else
		return false;
	size_t o = (size_t)snprintf(g, n, "%s", head);
	if (!win_name_out(rest, g + o, n - o) && *rest)	/* (RISC OS's characters) */
		return false;
	for (char *p = g + o; *p; p++)
		if (*p == '\\')
			*p = '/';
	size_t l = strlen(g);
	while (l > 1 && g[l - 1] == '/')
		g[--l] = 0;
	if (!g[0])
		strcpy(g, "/");
	return true;
}

/* a new folder for one drop's files, so names never clash: its Windows
   path in w, its guest path in g */
static bool drop_folder(wchar_t *w, char *g, size_t gn)
{
	wchar_t top[MAX_PATH];
	_snwprintf(top, MAX_PATH, L"%ls\\dropped", dirw);
	CreateDirectoryW(top, NULL);
	for (int n = 1; n < 100000; n++) {
		_snwprintf(w, MAX_PATH, L"%ls\\%d", top, n);
		if (CreateDirectoryW(w, NULL)) {
			snprintf(g, gn, "/riscos/host/dropped/%d", n);
			return true;
		}
		if (GetLastError() != ERROR_ALREADY_EXISTS)
			return false;
	}
	return false;
}

/* ---- giving RISC OS things ---- */

static bool paste_drop;		/* Ctrl-V's: to the window with the caret */
static int last_x, last_y;	/* where the drop is, in RISC OS's pixels */

struct list {
	char *text;
	size_t len, cap;
};

static void list_add(struct list *l, const char *s, bool made_up)
{
	size_t n = strlen(s) + 2;
	if (l->len + n + 1 > l->cap) {
		l->cap = (l->len + n + 1) * 2;
		l->text = realloc(l->text, l->cap);
	}
	if (made_up)
		l->text[l->len++] = '*';
	memcpy(l->text + l->len, s, n - 2);
	l->len += n - 2;
	l->text[l->len++] = '\n';
	l->text[l->len] = 0;
}

static bool give(struct list *l)
{
	if (!l->len) {
		free(l->text);
		return false;
	}
	const char *head = paste_drop ? "#paste\n" : "";
	size_t hl = strlen(head);
	char *t = malloc(hl + l->len + 1);
	memcpy(t, head, hl);
	memcpy(t + hl, l->text, l->len);
	/* back where the drop was, then a moment for the pointer to arrive
	   before the task looks */
	win_kvm_report(R_MOUSE, (uint32_t)last_x, (uint32_t)last_y);
	Sleep(30);
	integ_write("drop", t, hl + l->len);
	free(t);
	free(l->text);
	return true;
}

/* a Windows file or folder for RISC OS: its own path where RISC OS can see
   it, else a copy in a drop folder */
/* the drag's Filer objects, from the task's dragout-src: their own RISC OS
   paths (for a drag out dropped back on RoWin's window, which RISC OS gets
   as the end of its own drag), and the Windows files given as themselves
   (on IXFS with an extension, or folders: no copy, so no 4 GB limit) */
static char own_src[8192];
static wchar_t *as_itself[64];
static int nitself;
static bool own_drag;	/* RoWin's Windows drag is under way */

static int too_big;	/* files a drop left out: bigger than RISC OS can copy */
static void add_file(struct list *l, const wchar_t *wp, wchar_t *dropw, char *dropg, bool *have_drop)
{
	char g[4096], ro[4096];
	/* never RoWin's own drag-out copies (a drag out dropped back is
	   RISC OS's own, dt_drop): the copy may be cut short, and RISC OS
	   would put it over the file it came from */
	wchar_t full[MAX_PATH], out[MAX_PATH];
	_snwprintf(out, MAX_PATH, L"%ls\\out\\", dirw);
	if (GetFullPathNameW(wp, MAX_PATH, full, NULL) && !_wcsnicmp(full, out, wcslen(out))) {
		rw_log("drop: %ls is RoWin's own drag-out copy: not given", wp);
		return;
	}
	/* RISC OS's files stop at 4 GB: a copy of a bigger one is cut short */
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (GetFileAttributesExW(wp, GetFileExInfoStandard, &fa) && !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
	    ((uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) >= 0xFFFFFFFFull) {
		rw_log("drop: %ls is 4 GB or more: not given", wp);
		too_big++;
		return;
	}
	if (guest_of(wp, g, sizeof g) && GetFileAttributesW(wp) != INVALID_FILE_ATTRIBUTES &&
	    ro_of_guest(g, ro, sizeof ro)) {
		list_add(l, ro, false);
		return;
	}
	if (!*have_drop && !(*have_drop = drop_folder(dropw, dropg, 1100)))
		return;
	const wchar_t *leaf = wcsrchr(wp, L'\\');
	leaf = leaf ? leaf + 1 : wp;
	wchar_t to[MAX_PATH];
	_snwprintf(to, MAX_PATH, L"%ls\\%ls", dropw, leaf);
	char lu[1024];
	win_name_out(leaf, lu, sizeof lu);
	snprintf(g, sizeof g, "%s/%s", dropg, lu);
	if (copy_tree(wp, to) && ro_of_guest(g, ro, sizeof ro)) {
		rw_log("drop: copied %ls", wp);
		list_add(l, ro, false);
	} else
		rw_log("drop: can't copy %ls (%lu)", wp, GetLastError());
}

/* made-up names (Text, Image, Link) are typed by ",xxx", as IXFS keeps
   types here */
static bool give_made(const wchar_t *dropw, const char *dropg, const char *leaf, unsigned type, const void *d, size_t n)
{
	wchar_t p[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\%hs,%03x", dropw, leaf, type);
	if (!write_whole(p, d, n))
		return false;
	char g[1200], ro[1300];
	snprintf(g, sizeof g, "%s/%s", dropg, leaf);
	struct list l = { 0 };
	if (ro_of_guest(g, ro, sizeof ro))
		list_add(&l, ro, true);
	return give(&l);
}

/* ---- text and images ---- */

/* Windows's text for RISC OS: Latin-1 (others as '?'), LF line ends */
static char *ro_text(const wchar_t *t, size_t *len)
{
	size_t n = wcslen(t), o = 0;
	char *s = malloc(n + 1);
	for (size_t i = 0; i < n; i++) {
		wchar_t c = t[i];
		if (c == L'\r') {
			if (t[i + 1] == L'\n')
				continue;
			c = L'\n';
		}
		s[o++] = c < 256 ? (char)c : '?';
	}
	s[o] = 0;
	*len = o;
	return s;
}

/* RISC OS's text for Windows: Latin-1 to UTF-16, CR LF line ends */
static wchar_t *win_text(const uint8_t *d, size_t n)
{
	wchar_t *w = malloc((n * 2 + 1) * sizeof *w);
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		if (d[i] == '\n')
			w[o++] = L'\r';
		w[o++] = d[i];
	}
	w[o] = 0;
	return w;
}

/* a DIB's pixels as B, G, R, X bytes, top row first; NULL if it isn't one
   RoWin reads (24 or 32 bits a pixel, uncompressed) */
static uint8_t *dib_pixels(const BITMAPINFOHEADER *bh, size_t size, int *pw, int *ph)
{
	if (size < sizeof *bh || bh->biSize < sizeof *bh || bh->biWidth <= 0 || bh->biHeight == 0 ||
	    (bh->biBitCount != 24 && bh->biBitCount != 32) ||
	    (bh->biCompression != BI_RGB && bh->biCompression != BI_BITFIELDS))
		return NULL;
	int w = bh->biWidth, h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight;
	if ((int64_t)w * h > 64LL * 1024 * 1024)
		return NULL;
	size_t off = bh->biSize + (bh->biCompression == BI_BITFIELDS && bh->biSize == sizeof *bh ? 12 : 0) +
		     bh->biClrUsed * 4;
	size_t stride = (((size_t)w * bh->biBitCount + 31) / 32) * 4;
	if (off + stride * (size_t)h > size)
		return NULL;
	const uint8_t *src = (const uint8_t *)bh + off;
	uint8_t *px = malloc((size_t)w * h * 4);
	for (int y = 0; y < h; y++) {
		const uint8_t *row = src + stride * (size_t)(bh->biHeight < 0 ? y : h - 1 - y);
		uint8_t *o = px + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			const uint8_t *p = row + (size_t)x * (bh->biBitCount / 8);
			o[4 * x] = p[0], o[4 * x + 1] = p[1], o[4 * x + 2] = p[2], o[4 * x + 3] = 0;
		}
	}
	*pw = w, *ph = h;
	return px;
}

/* an image as a RISC OS sprite file (&FF9): one 32 bpp sprite ("winclip",
   90 dpi, no mask), as RoMac's */
static uint8_t *sprite_file(const uint8_t *px, int w, int h, size_t *len)
{
	uint32_t img = 44, size = img + (uint32_t)w * (uint32_t)h * 4;
	uint8_t *f = calloc(1, 12 + (size_t)size);
	uint32_t *hd = (uint32_t *)f;
	hd[0] = 1, hd[1] = 16, hd[2] = 16 + size;
	uint32_t *sp = hd + 3;
	sp[0] = size;
	memcpy(&sp[1], "winclip\0\0\0\0\0", 12);
	sp[4] = (uint32_t)w - 1, sp[5] = (uint32_t)h - 1, sp[6] = 0, sp[7] = 31;
	sp[8] = img, sp[9] = img;
	sp[10] = (6u << 27) | (90u << 14) | (90u << 1) | 1;
	uint32_t *out = (uint32_t *)((uint8_t *)sp + img);
	for (size_t i = 0; i < (size_t)w * h; i++)	/* &00BBGGRR */
		out[i] = px[4 * i + 2] | (uint32_t)px[4 * i + 1] << 8 | (uint32_t)px[4 * i] << 16;
	*len = 12 + size;
	return f;
}

static uint32_t crc_table[256];

static uint32_t crc32_of(uint32_t c, const uint8_t *d, size_t n)
{
	if (!crc_table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t v = i;
			for (int k = 0; k < 8; k++)
				v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
			crc_table[i] = v;
		}
	c = ~c;
	for (size_t i = 0; i < n; i++)
		c = crc_table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
	return ~c;
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

/* a PNG (RGB, deflate's stored blocks: big, but simple and exact) */
static uint8_t *png_file(const uint8_t *px, int w, int h, size_t *len)
{
	size_t raw = (size_t)h * (1 + (size_t)w * 3), blocks = raw / 65535 + 1;
	size_t zlen = 2 + raw + blocks * 5 + 4;
	size_t total = 8 + 25 + 12 + zlen + 12;
	uint8_t *f = malloc(total), *p = f;
	memcpy(p, "\x89PNG\r\n\x1a\n", 8), p += 8;
	put32(p, 13), memcpy(p + 4, "IHDR", 4);
	put32(p + 8, (uint32_t)w), put32(p + 12, (uint32_t)h);
	p[16] = 8, p[17] = 2, p[18] = 0, p[19] = 0, p[20] = 0;
	put32(p + 21, crc32_of(0, p + 4, 17)), p += 25;
	put32(p, (uint32_t)zlen), memcpy(p + 4, "IDAT", 4);
	uint8_t *z = p + 8, *q = z;
	*q++ = 0x78, *q++ = 0x01;
	uint32_t a = 1, b = 0;
	size_t left = raw, row = 0, col = 0, rowlen = 1 + (size_t)w * 3;
	while (left || q == z + 2) {
		size_t n = left > 65535 ? 65535 : left;
		left -= n;
		*q++ = left ? 0 : 1;
		*q++ = (uint8_t)n, *q++ = (uint8_t)(n >> 8), *q++ = (uint8_t)~n, *q++ = (uint8_t)(~n >> 8);
		for (size_t i = 0; i < n; i++) {
			uint8_t v;
			if (col == 0)
				v = 0;	/* no filter */
			else {
				size_t x = (col - 1) / 3, k = (col - 1) % 3;
				v = px[(row * (size_t)w + x) * 4 + 2 - k];
			}
			*q++ = v;
			a = (a + v) % 65521, b = (b + a) % 65521;
			if (++col == rowlen)
				col = 0, row++;
		}
		if (!raw)
			break;
	}
	put32(q, b << 16 | a), q += 4;
	put32(q, crc32_of(0, p + 4, (size_t)(q - (p + 4))));
	p = q + 4;
	put32(p, 0), memcpy(p + 4, "IEND", 4), put32(p + 8, crc32_of(0, p + 4, 4)), p += 12;
	*len = (size_t)(p - f);
	return f;
}

static UINT cf_png(void)
{
	static UINT f;
	if (!f)
		f = RegisterClipboardFormatW(L"PNG");
	return f;
}

/* ---- the clipboard ---- */

static DWORD clip_seen = (DWORD)-1;	/* Windows's clipboard as RISC OS has it */

static void set_clip_text(const uint8_t *d, size_t n)
{
	wchar_t *w = win_text(d, n);
	size_t bytes = (wcslen(w) + 1) * sizeof *w;
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (g) {
		memcpy(GlobalLock(g), w, bytes);
		GlobalUnlock(g);
		if (OpenClipboard(win)) {
			EmptyClipboard();
			if (!SetClipboardData(CF_UNICODETEXT, g))
				GlobalFree(g);
			CloseClipboard();
			clip_seen = GetClipboardSequenceNumber();	/* not given back to RISC OS */
			rw_log("clipboard: %lu bytes of text from RISC OS", (unsigned long)n);
		} else
			GlobalFree(g);
	}
	free(w);
}

/* an image on the clipboard as pixels, and its PNG if it has one */
static uint8_t *clip_image(int *w, int *h, uint8_t **png, size_t *pnglen)
{
	uint8_t *px = NULL;
	*png = NULL;
	HANDLE d = GetClipboardData(CF_DIB);
	if (d) {
		void *p = GlobalLock(d);
		if (p)
			px = dib_pixels(p, GlobalSize(d), w, h);
		GlobalUnlock(d);
	}
	HANDLE pg = px ? GetClipboardData(cf_png()) : NULL;
	if (pg) {
		void *p = GlobalLock(pg);
		*pnglen = GlobalSize(pg);
		if (p && *pnglen > 8 && !memcmp(p, "\x89PNG", 4)) {
			*png = malloc(*pnglen);
			memcpy(*png, p, *pnglen);
		}
		GlobalUnlock(pg);
	}
	return px;
}

/* the clipboard both ways; true if Windows's has just been given to RISC
   OS (its task claims RISC OS's clipboard a moment later) */
static bool clip_sync(void)
{
	if (!on || rw_getenv("RUNWAY_NO_CLIPBOARD"))
		return false;
	wchar_t f[MAX_PATH];
	if (integ_take("clip-ro-new") && integ_find("clip-ro", f, MAX_PATH)) {
		size_t n = 0;
		uint8_t *d = read_file(f, &n);
		DeleteFileW(f);
		if (d && n)
			set_clip_text(d, n);
		free(d);
	}
	DWORD seq = GetClipboardSequenceNumber();
	if (seq == clip_seen || !OpenClipboard(win))
		return false;	/* (busy: tried again next time) */
	clip_seen = seq;
	bool given = false;
	HANDLE t = GetClipboardData(CF_UNICODETEXT);
	if (t) {
		const wchar_t *w = GlobalLock(t);
		if (w) {
			size_t n;
			char *s = ro_text(w, &n);
			integ_remove("clip-mac-spr");
			integ_remove("clip-mac-png");
			integ_write("clip-mac", s, n);
			integ_write("clip-mac-new", "", 0);
			free(s);
			given = true;
		}
		GlobalUnlock(t);
	} else {
		/* an image and no text: RISC OS's clipboard offers it as a
		   sprite and as a PNG, whichever the pasting program asks for */
		int w, h;
		uint8_t *png;
		size_t pl = 0, sl;
		uint8_t *px = clip_image(&w, &h, &png, &pl);
		if (px) {
			uint8_t *spr = sprite_file(px, w, h, &sl);
			if (!png)
				png = png_file(px, w, h, &pl);
			integ_remove("clip-mac");
			integ_write("clip-mac-spr,ff9", spr, sl);
			integ_write("clip-mac-png,b60", png, pl);
			integ_write("clip-mac-new", "", 0);
			rw_log("clipboard: an image %dx%d for RISC OS", w, h);
			free(spr);
			given = true;
		}
		free(png);
		free(px);
	}
	CloseClipboard();
	return given;
}

/* ---- drops ---- */

/* a link's title as a RISC OS leaf name: plain ASCII, no characters RISC
   OS gives meaning to, at most 40 characters; "Link" if nothing's left */
static void link_name(const wchar_t *title, char *out, size_t n)
{
	wchar_t d[512];
	int m = FoldStringW(MAP_COMPOSITE, title, -1, d, 512);	/* é: e and its accent */
	if (m <= 0)
		wcsncpy(d, title, 511), d[511] = 0;
	size_t o = 0;
	for (const wchar_t *p = d; *p && o < 40 && o + 1 < n; p++) {
		wchar_t c = *p;
		if (c >= 0x300 && c < 0x370)
			continue;	/* the accents */
		if (c == L':' && p[1] == L' ') {
			if (o + 3 < n && o < 37)
				out[o++] = ' ', out[o++] = '-';
			continue;
		}
		if (c < 32 || c > 126 || strchr("$&%@\\^:#*\"|<>/.", (int)c))
			c = c == L'.' || c == L':' || c == L'/' ? L'-' : L'_';
		out[o++] = (char)c;
	}
	out[o] = 0;
	/* trimmed of spaces, _ and - at either end */
	size_t s = 0;
	while (out[s] && strchr(" _-", out[s]))
		s++;
	memmove(out, out + s, strlen(out + s) + 1);
	size_t l = strlen(out);
	while (l && strchr(" _-", out[l - 1]))
		out[--l] = 0;
	if (!out[0])
		snprintf(out, n, "Link");
}

static bool get_hglobal(IDataObject *d, UINT cf, LONG index, STGMEDIUM *sm)
{
	FORMATETC fe = { (CLIPFORMAT)cf, NULL, DVASPECT_CONTENT, index, TYMED_HGLOBAL };
	return SUCCEEDED(IDataObject_GetData(d, &fe, sm)) && sm->tymed == TYMED_HGLOBAL;
}

/* files an app offers by their contents (Outlook's attachments, a
   browser's image, a .url for a link): written into the drop folder */
static bool virtual_files(IDataObject *d, struct list *l, wchar_t *dropw, char *dropg, bool *have_drop,
			  bool *only_links, wchar_t *title, size_t tn)
{
	STGMEDIUM sm;
	if (!get_hglobal(d, RegisterClipboardFormatW(L"FileGroupDescriptorW"), -1, &sm))
		return false;
	FILEGROUPDESCRIPTORW *g = GlobalLock(sm.hGlobal);
	bool any = false;
	*only_links = true;
	for (UINT i = 0; g && i < g->cItems; i++) {
		const wchar_t *nm = g->fgd[i].cFileName;
		size_t ln = wcslen(nm);
		if (ln < 4 || _wcsicmp(nm + ln - 4, L".url"))
			*only_links = false;
		else if (title && !title[0])
			_snwprintf(title, tn, L"%.*ls", (int)(ln - 4), nm);
	}
	for (UINT i = 0; g && !*only_links && i < g->cItems; i++) {
		FILEDESCRIPTORW *fd = &g->fgd[i];
		if (!*have_drop && !(*have_drop = drop_folder(dropw, dropg, 1100)))
			break;
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\%ls", dropw, fd->cFileName);
		bool top = !wcschr(fd->cFileName, L'\\');
		if ((fd->dwFlags & FD_ATTRIBUTES) && (fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
			CreateDirectoryW(p, NULL);
		} else {
			FORMATETC fe = { (CLIPFORMAT)RegisterClipboardFormatW(L"FileContents"), NULL, DVASPECT_CONTENT,
					 (LONG)i, TYMED_HGLOBAL | TYMED_ISTREAM };
			STGMEDIUM c;
			if (FAILED(IDataObject_GetData(d, &fe, &c))) {
				rw_log("drop: %ls wasn't given", fd->cFileName);
				continue;
			}
			HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			if (f != INVALID_HANDLE_VALUE) {
				DWORD put;
				if (c.tymed == TYMED_HGLOBAL) {
					void *b = GlobalLock(c.hGlobal);
					SIZE_T n = GlobalSize(c.hGlobal);
					if (fd->dwFlags & FD_FILESIZE && fd->nFileSizeLow < n && !fd->nFileSizeHigh)
						n = fd->nFileSizeLow;
					WriteFile(f, b, (DWORD)n, &put, NULL);
					GlobalUnlock(c.hGlobal);
				} else if (c.tymed == TYMED_ISTREAM) {
					static uint8_t buf[65536];
					ULONG got;
					while (SUCCEEDED(IStream_Read(c.pstm, buf, sizeof buf, &got)) && got)
						WriteFile(f, buf, got, &put, NULL);
				}
				CloseHandle(f);
			}
			ReleaseStgMedium(&c);
		}
		if (top) {
			char lu[1024], gp[1200], ro[1300];
			win_name_out(fd->cFileName, lu, sizeof lu);
			snprintf(gp, sizeof gp, "%s/%s", dropg, lu);
			if (ro_of_guest(gp, ro, sizeof ro))
				list_add(l, ro, false);
			rw_log("drop: given %ls", fd->cFileName);
			any = true;
		}
	}
	GlobalUnlock(sm.hGlobal);
	ReleaseStgMedium(&sm);
	return any;
}

/* what a drop (or a paste) holds, for RISC OS where the pointer is: files
   and folders (their own paths), files an app gives by their contents, a
   web link (a URL file, &B28), an image (a PNG, &B60), text (&FFF) */
static bool drop_data(IDataObject *d)
{
	struct list l = { 0 };
	wchar_t dropw[MAX_PATH];
	char dropg[1100];
	bool have_drop = false;
	STGMEDIUM sm;
	if (get_hglobal(d, CF_HDROP, -1, &sm)) {
		HDROP hd = (HDROP)sm.hGlobal;
		UINT n = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
		for (UINT i = 0; i < n; i++) {
			wchar_t p[MAX_PATH];
			if (DragQueryFileW(hd, i, p, MAX_PATH))
				add_file(&l, p, dropw, dropg, &have_drop);
		}
		ReleaseStgMedium(&sm);
		rw_log("drop: %u from Windows", n);
		if (too_big && !scripted) {	/* (a test's: the log only) */
			MessageBoxW(win, L"RISC OS can't copy a file of 4 GB or more (its copy would be cut short), so RoWin left "
					 L"it out. Copy it in Windows instead.", L"RoWin", MB_OK | MB_ICONWARNING);
			too_big = 0;
		}
		return give(&l);
	}
	bool only_links = false;
	wchar_t title[256] = L"";
	if (virtual_files(d, &l, dropw, dropg, &have_drop, &only_links, title, 256))
		return give(&l);
	if (!have_drop && !(have_drop = drop_folder(dropw, dropg, sizeof dropg)))
		return false;
	if (get_hglobal(d, RegisterClipboardFormatW(L"UniformResourceLocatorW"), -1, &sm)) {
		const wchar_t *u = GlobalLock(sm.hGlobal);
		size_t n;
		char *s = u ? ro_text(u, &n) : NULL;
		GlobalUnlock(sm.hGlobal);
		ReleaseStgMedium(&sm);
		if (s) {
			char name[64];
			link_name(title[0] ? title : L"", name, sizeof name);
			s = realloc(s, n + 2);
			s[n++] = '\n';
			bool ok = give_made(dropw, dropg, name, 0xB28, s, n);
			free(s);
			return ok;
		}
	}
	if (get_hglobal(d, cf_png(), -1, &sm)) {
		void *p = GlobalLock(sm.hGlobal);
		bool ok = p && give_made(dropw, dropg, "Image", 0xB60, p, GlobalSize(sm.hGlobal));
		GlobalUnlock(sm.hGlobal);
		ReleaseStgMedium(&sm);
		if (ok)
			return true;
	}
	if (get_hglobal(d, CF_DIB, -1, &sm)) {
		int w, h;
		void *p = GlobalLock(sm.hGlobal);
		uint8_t *px = p ? dib_pixels(p, GlobalSize(sm.hGlobal), &w, &h) : NULL;
		GlobalUnlock(sm.hGlobal);
		ReleaseStgMedium(&sm);
		if (px) {
			size_t n;
			uint8_t *png = png_file(px, w, h, &n);
			bool ok = give_made(dropw, dropg, "Image", 0xB60, png, n);
			free(png);
			free(px);
			return ok;
		}
	}
	if (get_hglobal(d, CF_UNICODETEXT, -1, &sm)) {
		const wchar_t *w = GlobalLock(sm.hGlobal);
		size_t n;
		char *s = w ? ro_text(w, &n) : NULL;
		GlobalUnlock(sm.hGlobal);
		ReleaseStgMedium(&sm);
		if (s && n) {
			bool ok = give_made(dropw, dropg, "Text", 0xFFF, s, n);
			free(s);
			return ok;
		}
		free(s);
	}
	RemoveDirectoryW(dropw);
	return false;
}

/* the window as a drop target: the pointer follows the drag, and the drop
   goes to what's under it */
static DWORD effect_for(DWORD allowed)
{
	return allowed & DROPEFFECT_COPY ? DROPEFFECT_COPY : allowed & DROPEFFECT_LINK ? DROPEFFECT_LINK
	     : allowed & DROPEFFECT_MOVE ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
}

static void point_at(POINTL pt)
{
	POINT p = { pt.x, pt.y };
	ScreenToClient(win, &p);
	win_kvm_pointer(p.x, p.y, &last_x, &last_y);
}

static HRESULT STDMETHODCALLTYPE dt_qi(IDropTarget *t, REFIID riid, void **pp)
{
	if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropTarget)) {
		*pp = t;
		return S_OK;
	}
	*pp = NULL;
	return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE dt_ref(IDropTarget *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE dt_enter(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
	(void)t, (void)d, (void)keys;
	point_at(pt);
	*eff = on ? effect_for(*eff) : DROPEFFECT_NONE;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE dt_over(IDropTarget *t, DWORD keys, POINTL pt, DWORD *eff)
{
	(void)t, (void)keys;
	point_at(pt);
	*eff = on ? effect_for(*eff) : DROPEFFECT_NONE;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE dt_leave(IDropTarget *t) { (void)t; return S_OK; }
/* RoWin's own drag out, dropped back on its window: RISC OS's own drag
   ends there, with the objects' own paths (dropped where they came from,
   nothing happens; on another Filer window, a copy, as in RISC OS), never
   Windows's files (the copies in out\N may be cut short, and went over the
   file they came from: 24 November 2026) */
static bool own_drop(void)
{
	struct list l = { 0 };
	for (const char *p = own_src; *p;) {
		const char *nl = strchr(p, '\n');
		size_t k = nl ? (size_t)(nl - p) : strlen(p);
		char line[4096];
		if (k > 1 && k < sizeof line) {
			memcpy(line, p + 1, k - 1);
			line[k - 1] = 0;
			list_add(&l, line, false);
		}
		p += k + (nl ? 1 : 0);
	}
	rw_log("drop: RoWin's own drag back: RISC OS's drag ends here (%s)", l.len ? "its objects" : "nothing");
	return give(&l);
}

static HRESULT STDMETHODCALLTYPE dt_drop(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
	(void)t, (void)keys;
	point_at(pt);
	SetForegroundWindow(win);
	if (own_drag) {
		own_drop();
		*eff = DROPEFFECT_NONE;	/* Windows gave nothing */
		return S_OK;
	}
	*eff = on && drop_data(d) ? effect_for(*eff) : DROPEFFECT_NONE;
	return S_OK;
}
static IDropTargetVtbl dt_vtbl = { dt_qi, dt_ref, dt_ref, dt_enter, dt_over, dt_leave, dt_drop };
static IDropTarget drop_target = { &dt_vtbl };

/* ---- Ctrl-V ---- */

#define PASTE_TIMER 7

/* Ctrl-V with files or an image (and no text) on the clipboard: a drop of
   them on the window with the caret (a Filer window copies files, a
   program loads them; an image to a program is pasted); false otherwise,
   for RISC OS's own Ctrl-V */
static bool paste_command(void)
{
	bool files = IsClipboardFormatAvailable(CF_HDROP);
	bool image = !files && !IsClipboardFormatAvailable(CF_UNICODETEXT) &&
		     (IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(cf_png()));
	if (!files && !image)
		return false;
	rw_log("paste: %s", files ? "files" : "an image");
	if (image)
		clip_sync();	/* claimed before the task's Ctrl-V (it looks at that first) */
	IDataObject *d;
	if (FAILED(OleGetClipboard(&d)))
		return false;
	win_kvm_last_pointer(&last_x, &last_y);
	paste_drop = true;
	drop_data(d);
	paste_drop = false;
	IDataObject_Release(d);
	return true;
}

bool integ_paste(void)
{
	if (!on)
		return false;
	if (paste_command())
		return true;
	if (!clip_sync())
		return false;	/* RISC OS's own Ctrl-V, straight away */
	/* Windows's clipboard is new: the task claims it for RISC OS first */
	rw_log("paste: Windows's clipboard is new: given first");
	SetTimer(win, PASTE_TIMER, 250, NULL);
	return true;
}

/* ---- drags out of RISC OS ---- */

enum { DO_IDLE, DO_ASKED, DO_RELEASED, DO_READY };
static int dragout_state;
static double dragout_t;
static int dragout_key;
static bool dragout_cancelled;
enum { DK_UNKNOWN, DK_OK, DK_NO };
static int drag_kind;
static wchar_t dragout_dir[MAX_PATH];

/* the screen when the button went down, and where: a selection box can
   reach the screen's edge too, and RISC OS draws it as a dotted rectangle
   from there to the pointer, so the lines from that point have changed;
   an object's drag leaves them alone */
static uint8_t *down_px;
static size_t down_cap;
static int down_w, down_h, down_x, down_y;

static void dragout_poll(double now);
static void dragout_start(void);

static double changed_along(const uint8_t *a, const uint8_t *b, int w, int h, int x0, int y0, int x1, int y1,
			    int px, int py)
{
	int n = 0, c = 0;
	int dx = x1 > x0 ? 1 : x1 < x0 ? -1 : 0, dy = y1 > y0 ? 1 : y1 < y0 ? -1 : 0;
	for (int x = x0, y = y0;; x += dx, y += dy) {
		bool near_press = abs(x - down_x) < 64 && abs(y - down_y) < 64;
		bool near_ptr = abs(x - px) < 48 && abs(y - py) < 48;
		if (x >= 0 && y >= 0 && x < w && y < h && !near_press && !near_ptr) {
			size_t o = ((size_t)y * (size_t)w + (size_t)x) * 4;
			n++;
			c += memcmp(a + o, b + o, 3) != 0;
		}
		if (x == x1 && y == y1)
			break;
	}
	return n >= 24 ? (double)c / n : -1;
}

static bool selection_box(void)
{
	static uint8_t *now_px;
	static size_t now_cap;
	int w, h, px, py;
	if (!down_px || !win_kvm_screen(&now_px, &now_cap, &w, &h) || w != down_w || h != down_h)
		return false;
	win_kvm_last_pointer(&px, &py);
	int ax = down_x, ay = down_y;
	double f[4] = { changed_along(down_px, now_px, w, h, ax, ay, px, ay, px, py),
			changed_along(down_px, now_px, w, h, ax, ay, ax, py, px, py),
			changed_along(down_px, now_px, w, h, ax, py, px, py, px, py),
			changed_along(down_px, now_px, w, h, px, ay, px, py, px, py) };
	double sum = 0;
	int k = 0;
	for (int i = 0; i < 4; i++)
		if (f[i] >= 0)
			sum += f[i], k++;
	bool box = k && sum / k >= 0.25;
	rw_log("dragout: lines from the press %.2f %.2f %.2f %.2f: %s", f[0], f[1], f[2], f[3],
	       box ? "a selection box" : "an object");
	return box;
}

/* a button went down: the task looks at what's under the pointer */
void integ_pressed(void)
{
	drag_kind = DK_UNKNOWN;
	if (!on)
		return;
	if (!win_kvm_screen(&down_px, &down_cap, &down_w, &down_h))
		down_w = down_h = 0;
	win_kvm_last_pointer(&down_x, &down_y);
	if (dragout_state != DO_IDLE || rw_getenv("RUNWAY_NO_DRAGOUT"))
		return;
	integ_remove("drag-ok");
	integ_remove("drag-no");
	integ_write("dragstart", "", 0);
}

static void drag_kind_poll(void)
{
	if (drag_kind != DK_UNKNOWN)
		return;
	if (integ_take("drag-ok"))
		drag_kind = DK_OK;
	else if (integ_take("drag-no"))
		drag_kind = DK_NO;
}

static void dragout_begin(int key)
{
	if (!on || dragout_state != DO_IDLE || rw_getenv("RUNWAY_NO_DRAGOUT"))
		return;
	static int n;
	wchar_t top[MAX_PATH];
	char req[16];
	_snwprintf(top, MAX_PATH, L"%ls\\out", dirw);
	remove_tree(top);	/* the last drag-out's files are Windows's by now */
	CreateDirectoryW(top, NULL);
	_snwprintf(dragout_dir, MAX_PATH, L"%ls\\%d", top, ++n);
	snprintf(req, sizeof req, "%d\n", n);
	integ_remove("dragout-done");
	integ_remove("dragout-cancel");
	integ_write("dragout", req, strlen(req));
	dragout_state = DO_ASKED;
	dragout_t = now_s();
	dragout_key = key;
	dragout_cancelled = false;
	rw_log("dragout: asked (%d)", n);
}

/* a move with a RISC OS button (key) held: once it's a little way out of
   the window, RISC OS is asked for a drag out; true while one has the
   pointer (RISC OS's stays where it left) */
bool integ_moved(int key, bool outside)
{
	if (!on || scripted)
		return false;
	if (dragout_state != DO_IDLE) {
		dragout_poll(now_s());
		dragout_start();
		return true;
	}
	if (!outside)
		return false;
	drag_kind_poll();
	if (drag_kind == DK_NO)
		return false;
	dragout_begin(key);
	return dragout_state != DO_IDLE;
}

/* a button went up: true if a drag out had it */
bool integ_released(void)
{
	if (dragout_state == DO_IDLE)
		return false;
	/* let go outside before the Windows drag began: RISC OS's button goes
	   up where it is (if it hasn't already), and nothing more */
	if (dragout_state == DO_ASKED)
		win_kvm_key(dragout_key, false);
	dragout_cancelled = true;
	if (dragout_state == DO_READY)
		dragout_state = DO_IDLE;
	return true;
}

/* a RISC OS path (IXFS:$...) as Windows's: the file itself, with its
   ",xxx" type if IXFS keeps one on its name */
static bool win_of_ro(const char *ro, wchar_t *out, size_t n)
{
	if (strncmp(ro, "IXFS:$", 6))
		return false;
	char g[4096];
	size_t o = 0;
	for (const char *p = ro + 6; *p && o + 2 < sizeof g; p++) {
		unsigned char c = (unsigned char)*p;
		g[o++] = c == '.' ? '/' : c == '/' ? '.' : c == 160 ? ' ' : (char)c;
	}
	g[o] = 0;
	if (!o || !win_host_path(g, out, n))
		return false;
	if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
		return true;
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls,???", out);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	FindClose(h);
	wchar_t *leaf = wcsrchr(out, L'\\');
	if (!leaf)
		return false;
	_snwprintf(leaf + 1, n - (size_t)(leaf + 1 - out), L"%ls", fd.cFileName);
	return true;
}

/* ---- Alt+Menu on a Filer window (the task's menu) ----
   The task leaves "here": the action on the first line (show, copy,
   rocopy, terminal, rish), the folder's IXFS:$ path on the second (for
   rocopy, its RISC OS path as the window's title has it). Done here, then
   deleted: for rish the task waits for that, then opens a RiSH terminal,
   whose shell starts in the folder (cmd_tty_dir). Terminal: Windows
   Terminal in its default profile, else PowerShell. */
static void here_open(const wchar_t *file, const wchar_t *args, const wchar_t *dir)
{
	if (rw_getenv("RUNWAY_HERE_LOG_ONLY")) {	/* (tests: nothing opened on the screen) */
		rw_log("here: would run %ls %ls in %ls", file, args ? args : L"", dir ? dir : L"");
		return;
	}
	INT_PTR r = (INT_PTR)ShellExecuteW(NULL, L"open", file, args, dir, SW_SHOWNORMAL);
	if (r <= 32)
		rw_log("here: %ls didn't start (%d)", file, (int)r);
}

static void here_poll(double now)
{
	static double last;
	if (now - last < 0.1)
		return;
	last = now;
	wchar_t f[MAX_PATH];
	if (!integ_find("here", f, MAX_PATH))
		return;
	size_t len = 0;
	uint8_t *d = read_file(f, &len);
	DeleteFileW(f);
	if (!d)
		return;
	char t[4200];
	size_t k = len < sizeof t - 1 ? len : sizeof t - 1;
	memcpy(t, d, k);
	t[k] = 0;
	free(d);
	char *ro = strchr(t, '\n');
	if (!ro)
		return;
	*ro++ = 0;
	ro[strcspn(ro, "\r\n")] = 0;
	if (!strcmp(t, "rocopy")) {	/* the RISC OS path, as the Filer window's title has it */
		set_clip_text((const uint8_t *)ro, strlen(ro));
		clip_seen = (DWORD)-1;	/* (given back to RISC OS too) */
		rw_log("here: rocopy %s", ro);
		return;
	}
	wchar_t w[MAX_PATH];
	if (!win_of_ro(ro, w, MAX_PATH)) {
		rw_log("here: %s: no Windows folder for %s", t, ro);
		MessageBeep(MB_OK);
		return;
	}
	rw_log("here: %s %ls", t, w);
	if (!strcmp(t, "show")) {
		wchar_t a[MAX_PATH + 4];
		_snwprintf(a, MAX_PATH + 4, L"\"%ls\"", w);
		here_open(L"explorer.exe", a, NULL);
	} else if (!strcmp(t, "terminal")) {
		/* Windows Terminal with no profile named: the user's default
		   (PowerShell, Command Prompt, ...); without it, PowerShell, as
		   Windows's own "Open PowerShell window here" */
		wchar_t wt[MAX_PATH], a[MAX_PATH + 8];
		if (SearchPathW(NULL, L"wt.exe", NULL, MAX_PATH, wt, NULL)) {
			_snwprintf(a, MAX_PATH + 8, L"-d \"%ls\"", w);
			here_open(L"wt.exe", a, w);
		} else
			here_open(L"powershell.exe", L"-NoLogo", w);
	} else if (!strcmp(t, "copy")) {
		/* (the clipboard goes on to RISC OS too, as any Windows copy does) */
		size_t bytes = (wcslen(w) + 1) * sizeof *w;
		HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (g && OpenClipboard(win)) {
			memcpy(GlobalLock(g), w, bytes);
			GlobalUnlock(g);
			EmptyClipboard();
			if (!SetClipboardData(CF_UNICODETEXT, g))
				GlobalFree(g);
			CloseClipboard();
		} else if (g)
			GlobalFree(g);
	} else if (!strcmp(t, "rish")) {
		char u[MAX_PATH * 3];
		if (WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, NULL, NULL) > 0)
			cmd_tty_dir(u);
	}
}

/* the task's dragout-src: own_src, and the files given as themselves */
static void read_src(void)
{
	for (int i = 0; i < nitself; i++)
		free(as_itself[i]);
	nitself = 0;
	own_src[0] = 0;
	wchar_t f[MAX_PATH];
	size_t len = 0;
	uint8_t *d = integ_find("dragout-src", f, MAX_PATH) ? read_file(f, &len) : NULL;
	if (!d)
		return;
	DeleteFileW(f);
	size_t k = len < sizeof own_src - 1 ? len : sizeof own_src - 1;
	memcpy(own_src, d, k);
	own_src[k] = 0;
	free(d);
	for (char *line = own_src, *nl; *line; line = nl ? nl + 1 : line + strlen(line)) {
		nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		wchar_t w[MAX_PATH];
		if (line[0] == '=' && nitself < 64 && win_of_ro(line + 1, w, MAX_PATH)) {
			as_itself[nitself++] = _wcsdup(w);
			rw_log("dragout: %ls (itself)", w);
		} else if (line[0] == '=')
			rw_log("dragout: %s: no Windows file", line + 1);
		if (nl)
			*nl = '\n';
	}
}

static void dragout_poll(double now)
{
	if (dragout_state == DO_ASKED) {
		if (integ_take("dragout-no")) {
			/* not something to drag out after all: RISC OS's drag goes
			   on, at the window's edge */
			drag_kind = DK_NO;
			dragout_state = DO_IDLE;
			rw_log("dragout: a window's frame, the desktop or a selection box: stays in RISC OS");
		} else if (integ_take("dragout-open")) {
			if (selection_box()) {
				integ_write("dragout-cancel", "", 0);
				drag_kind = DK_NO;
				dragout_state = DO_IDLE;
				return;
			}
			if (!dragout_cancelled)
				win_kvm_key(dragout_key, false);
			dragout_state = DO_RELEASED;
			dragout_t = now;
		} else if (now - dragout_t > 1.0) {
			integ_remove("dragout");
			rw_log("dragout: the RoWin task (!RoWin) didn't answer");
			if (!dragout_cancelled)
				win_kvm_key(dragout_key, false);
			dragout_state = DO_IDLE;
		}
		return;
	}
	if (dragout_state != DO_RELEASED)
		return;
	if (!integ_take("dragout-done")) {
		if (now - dragout_t > 10.0) {
			rw_log("dragout: nothing came back");
			dragout_state = DO_IDLE;
		}
		return;
	}
	read_src();
	int n = nitself;
	bool cut = false;
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dragout_dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do
			if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) {
				/* RISC OS's copy stops at 4 GB - 1: one that size was
				   (almost certainly) cut short, and is never handed on */
				bool big = !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
					   ((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow) >= 0xFFFFFFFFull;
				rw_log("dragout: %ls%s", fd.cFileName, big ? ": 4 GB, cut short" : "");
				cut |= big;
				n++;
			}
		while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	rw_log("dragout: %d from RISC OS%s", n, dragout_cancelled ? " (button let go: dropped)" : "");
	if (cut) {
		dragout_state = DO_IDLE;
		drag_kind = DK_NO;
		remove_tree(dragout_dir);
		if (!scripted)
			MessageBoxW(win, L"RISC OS could give Windows only the first 4 GB of a file in that drag, so RoWin stopped "
				 L"it. Copy the file in Windows instead.", L"RoWin", MB_OK | MB_ICONWARNING);
		return;
	}
	dragout_state = n && !dragout_cancelled && !scripted ? DO_READY : DO_IDLE;
	drag_kind = DK_NO;	/* once a press: RISC OS's drag has ended */
}

/* the files RISC OS gave, as a Windows drag, while the button is still
   held: the Explorer's own drag of them (its pictures, its copy) */
static void dragout_start(void)
{
	if (dragout_state != DO_READY)
		return;
	dragout_state = DO_IDLE;
	if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) &&
	    !(GetAsyncKeyState(VK_MBUTTON) & 0x8000)) {
		rw_log("dragout: button let go first: dropped");
		return;
	}
	/* every item by its full path, under the desktop (the namespace's
	   root): the copies in out\N and the files given as themselves can be
	   in different folders */
	PIDLIST_ABSOLUTE parent = NULL, kids[64];
	PCUITEMID_CHILD leaves[64];
	int n = 0;
	if (FAILED(SHGetFolderLocation(NULL, CSIDL_DESKTOP, NULL, 0, &parent)))
		return;
	for (int i = 0; i < nitself && n < 64; i++)
		if (SUCCEEDED(SHParseDisplayName(as_itself[i], NULL, &kids[n], 0, NULL))) {
			leaves[n] = (PCUITEMID_CHILD)kids[n];
			n++;
		}
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dragout_dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || n >= 64)
				continue;
			wchar_t p[MAX_PATH];
			_snwprintf(p, MAX_PATH, L"%ls\\%ls", dragout_dir, fd.cFileName);
			if (SUCCEEDED(SHParseDisplayName(p, NULL, &kids[n], 0, NULL))) {
				leaves[n] = (PCUITEMID_CHILD)kids[n];
				n++;
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	IDataObject *d = NULL;
	if (n && SUCCEEDED(SHCreateDataObject(parent, (UINT)n, leaves, NULL, &IID_IDataObject, (void **)&d))) {
		ReleaseCapture();
		DWORD eff = 0;
		own_drag = true;
		HRESULT r = SHDoDragDrop(win, d, NULL, DROPEFFECT_COPY, &eff);
		own_drag = false;
		rw_log("dragout: ended (%s)", r == DRAGDROP_S_DROP && eff ? "copied" : "not dropped");
		IDataObject_Release(d);
	}
	for (int i = 0; i < n; i++)
		ILFree(kids[i]);
	ILFree(parent);
}

/* ---- the window's side ---- */

/* the task's settings, read when it starts: ShowDragOutWindow (a DWORD in
   HKEY_CURRENT_USER\Software\RoWin, 1 to see the window that takes a drag
   out, for looking into a drag that goes wrong; set by hand, not at run
   time, as RoMac's), or RUNWAY_SHOW_DRAGOUT=1 */
static void integ_settings(void)
{
	const char *e = rw_getenv("RUNWAY_SHOW_DRAGOUT");
	DWORD v = 0, sz = sizeof v;
	bool show = e ? *e && *e != '0'
		      : !RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"ShowDragOutWindow", RRF_RT_REG_DWORD, NULL, &v,
				      &sz) && v;
	if (show)
		integ_write("show-dragout", "", 0);
	else
		integ_remove("show-dragout");
}

/* every 20 ms or so, on the window's thread */
void integ_tick(void)
{
	if (!on)
		return;
	static double last_clip;
	static double every;
	double t = now_s();
	if (!every) {
		const char *e = rw_getenv("RUNWAY_CLIP_POLL");	/* seconds */
		every = e && atof(e) > 0 ? atof(e) : 0.5;
	}
	if (t - last_clip >= every) {
		last_clip = t;
		clip_sync();
	}
	here_poll(t);
	dragout_poll(t);
	dragout_start();
}

/* the window's timer for a paste given late (PASTE_TIMER): V, with Ctrl
   if it's been let go meanwhile */
bool integ_timer(UINT_PTR id)
{
	if (id != PASTE_TIMER)
		return false;
	KillTimer(win, PASTE_TIMER);
	win_kvm_tap_v();
	return true;
}

/* a test's events, on the window's thread: "down" (a press), "dragout KEY"
   (as the pointer leaving with KEY held), "paste" (Ctrl-V) */
void integ_event(int what, int a)
{
	switch (what) {
	case 1: integ_pressed(); break;
	case 2: dragout_begin(a); break;
	case 3:
		if (!integ_paste())
			win_kvm_tap_v();
		break;
	}
}

/* on the window's thread, once it's made: OLE (drops, drags), the host
   folder, which tells the task it's under RoWin */
void integ_init(HWND h)
{
	win = h;
	const char *root = win_root();
	if (!root || !*root)
		return;
	scripted = rw_getenv("RUNWAY_HEADLESS_SCRIPT") != NULL;
	MultiByteToWideChar(CP_UTF8, 0, root, -1, rootw, MAX_PATH);
	for (wchar_t *p = rootw; *p; p++)
		if (*p == L'/')
			*p = L'\\';
	size_t rl = wcslen(rootw);
	while (rl && rootw[rl - 1] == L'\\')
		rootw[--rl] = 0;
	wchar_t p[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\riscos", rootw);
	CreateDirectoryW(p, NULL);
	_snwprintf(dirw, MAX_PATH, L"%ls\\riscos\\host", rootw);
	/* what a last run left (requests, dropped files): gone, so nothing
	   stale reaches RISC OS; the task's log is kept */
	_snwprintf(p, MAX_PATH, L"%ls\\*", dirw);
	WIN32_FIND_DATAW fd;
	HANDLE fh = FindFirstFileW(p, &fd);
	if (fh != INVALID_HANDLE_VALUE) {
		do {
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || !wcscmp(fd.cFileName, L"log"))
				continue;
			wchar_t q[MAX_PATH];
			_snwprintf(q, MAX_PATH, L"%ls\\%ls", dirw, fd.cFileName);
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				remove_tree(q);
			else
				DeleteFileW(q);
		} while (FindNextFileW(fh, &fd));
		FindClose(fh);
	}
	CreateDirectoryW(dirw, NULL);
	on = GetFileAttributesW(dirw) != INVALID_FILE_ATTRIBUTES;
	if (!on)
		return;
	integ_settings();
	if (FAILED(OleInitialize(NULL)))
		rw_log("integ: no OLE: no drops or drags");
	else if (FAILED(RegisterDragDrop(h, &drop_target)))
		rw_log("integ: the window can't take drops");
}
