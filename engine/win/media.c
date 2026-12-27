/*
 * media.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The PC's drives for RISC OS's icon bar (Windows), as mac/media.c gives
 * the Mac's volumes.
 *
 * RISC OS on Linux's !DiscIcon (HardDisc4) reads /riscos/mediactl/discs, a
 * disc name a line, every second, and puts an icon on the icon bar for each
 * (IXFS:$.riscos.media.NAME). To eject one it makes /riscos/mediactl/
 * eject-NAME; the disc then leaves the list. Free asks statfs64 of
 * /riscos/media/NAME (win/syscall.c).
 *
 * Here the discs are the PC's drives that are ready (C:, USB sticks, SD
 * cards, DVDs), each named from its label (characters RISC OS can't have in
 * a name become _; no label: "Drive_C"), and the network's servers.
 * /riscos/media/NAME/... is the drive itself (win_media_path, used by
 * win/syscall.c's path translation); ROOT\riscos\media keeps an empty folder
 * for each, for listings. Eject on a removable drive asks Windows to eject
 * it (the Explorer's Eject); on others it takes the icon away until RoWin
 * starts again. A thread looks every second.
 *
 * Fixed drives (C: and other internal discs) only while Settings > Show
 * Local Drives on the Icon Bar is ticked (media_show_local); removable ones
 * always.
 *
 * Network shares: one icon for each server Windows is connected to (each
 * share in use, lettered or not, WNetOpenEnum's; the servers of Explorer's
 * network locations; and the computers in Explorer's Network view, which
 * network discovery finds, looked at every 30 s), named after the server, while Settings >
 * Show Network Shares on the Icon Bar is ticked (media_show_network), as
 * RoMac's. Its folder holds a folder for each of the server's shares
 * (NetShareEnum, asked in a thread of its own when the server appears and
 * every minute after, as it can be slow; with the shares in use too, for a
 * server that won't say; a server that needs a password Windows hasn't got
 * shows an empty folder): ROOT\riscos\media\SERVER\SHARE, empty folders
 * for listings, while /riscos/media/SERVER/SHARE/... is \\SERVER\SHARE\...
 * itself. Eject takes the server's icon away until RoWin starts again.
 *
 * RUNWAY_NO_MEDIA=1: no drives on the icon bar.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "host.h"
#include "win.h"
#include "../discs.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <winnetwk.h>
#include <lm.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <knownfolders.h>
#include <pthread.h>

#define MAXV 12			/* !DiscIcon has room for 12 */
#define MAXALL 40		/* known: on the icon bar or hidden by a setting */

#define SRVLEN 64
struct vol {
	char name[32];		/* RISC OS's name for it */
	wchar_t letter;		/* its drive letter, or 0 for a server */
	wchar_t server[SRVLEN];	/* a server's name */
	bool shown;		/* on the icon bar (else hidden: its paths still
				   work, for Filer windows still open) */
	bool off;		/* left off by a setting (Show Local Drives, ...) */
	bool hidden;		/* hidden by the user (discs.h) */
	char key[200];		/* what it's remembered by */
	char kind[12];		/* hard, removable, cd, network */
	char label[80];		/* Windows's name for it ("Data (D:)", \\SERVER) */
};
static struct vol vols[MAXALL];
static int nvols;
static uint32_t hidden;		/* drive letters ejected (not removable): bit 0 A: */
static wchar_t hidden_srv[MAXV][SRVLEN];	/* servers ejected */
static int nhidden_srv;
static volatile bool show_net = true;	/* Show Network Shares on the Icon Bar */
static volatile bool show_local = true;	/* Show Local Drives on the Icon Bar */
static SRWLOCK lock = SRWLOCK_INIT;
static wchar_t base[MAX_PATH];	/* ROOT\riscos */

/* a drive's name as RISC OS can have it: letters, digits, - and _ */
static void riscos_name(const wchar_t *from, char *to, size_t n)
{
	size_t k = 0;
	for (const wchar_t *s = from; *s && k + 1 < n && k < 24; s++) {
		wchar_t c = *s;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
		if (!ok) {
			if (k > 0 && to[k - 1] == '_')
				continue;
			c = '_';
		}
		to[k++] = (char)c;
	}
	while (k > 0 && to[k - 1] == '_')
		k--;
	to[k] = 0;
}

/* a share's own folder (\\SERVER\SHARE) Windows won't open (no access,
   a password it hasn't got, a disc that's gone): RoWin's empty folder for it
   instead, so it lists as a plain folder (stat'ing it failed, and the Filer
   gave "abort on data transfer" opening the server). Asked of Windows at
   most every 30 s for each share, as it can be slow */
#define MAXROOTS 64
static struct { wchar_t unc[SRVLEN + 84]; bool ok; ULONGLONG at; } roots[MAXROOTS];
static int nroots;
static SRWLOCK roots_lock = SRWLOCK_INIT;
static bool share_ok(const wchar_t *unc)
{
	ULONGLONG now = GetTickCount64();
	AcquireSRWLockShared(&roots_lock);
	for (int i = 0; i < nroots; i++)
		if (!_wcsicmp(roots[i].unc, unc) && now - roots[i].at < 30000) {
			bool ok = roots[i].ok;
			ReleaseSRWLockShared(&roots_lock);
			return ok;
		}
	ReleaseSRWLockShared(&roots_lock);
	DWORD at = GetFileAttributesW(unc);
	DWORD e = at == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
	bool ok = at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY);
	AcquireSRWLockExclusive(&roots_lock);
	int i;
	for (i = 0; i < nroots; i++)
		if (!_wcsicmp(roots[i].unc, unc))
			break;
	bool was = i < nroots ? roots[i].ok : true;
	if (i == nroots && nroots < MAXROOTS)
		wcscpy(roots[nroots++].unc, unc);
	if (i < nroots) {
		roots[i].ok = ok;
		roots[i].at = now;
	}
	ReleaseSRWLockExclusive(&roots_lock);
	if (!ok && was)
		rw_log("media: Windows won't open %ls (error %lu): an empty folder instead", unc, (unsigned long)e);
	return ok;
}

bool win_media_path(const char *g, wchar_t *out, size_t n)
{
	if (strncmp(g, "/riscos/media/", 14) || !nvols)
		return false;
	const char *nm = g + 14, *rest = strchr(nm, '/');
	size_t l = rest ? (size_t)(rest - nm) : strlen(nm);
	wchar_t letter = 0, server[SRVLEN] = L"";
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nvols; i++)
		if (strlen(vols[i].name) == l && !strncmp(vols[i].name, nm, l)) {
			letter = vols[i].letter;
			wcscpy(server, vols[i].server);
		}
	ReleaseSRWLockShared(&lock);
	if (!letter && !server[0])
		return false;
	int w;
	if (server[0]) {
		/* the server's own folder is RoWin's (a folder for each share);
		   SHARE/... is \\SERVER\SHARE\... */
		if (!rest || !rest[1])
			return false;
		w = _snwprintf(out, n, L"\\\\%ls\\", server);
		if (w > 0 && !strchr(rest + 1, '/') && win_name_in(rest + 1, out + w, n - (size_t)w) && !share_ok(out)) {
			/* (ROOT\riscos\media\NAME\SHARE: RoWin's own) */
			wchar_t sh[100];
			wcsncpy(sh, out + w, 99);
			sh[99] = 0;
			_snwprintf(out, n, L"%ls\\media\\%.*hs\\%ls", base, (int)l, nm, sh);
			CreateDirectoryW(out, NULL);
			return true;
		}
	} else
		/* "X:\" and the rest, \ for / */
		w = _snwprintf(out, n, L"%lc:\\", letter);
	if (w < 0)
		return false;
	if (rest && rest[1]) {
		if (!win_name_in(rest + 1, out + w, n - (size_t)w))	/* (RISC OS's characters) */
			return false;
		for (wchar_t *p = out + w; *p; p++)
			if (*p == L'/')
				*p = L'\\';
	}
	return true;
}

bool win_media_name(wchar_t letter, char *out, size_t n)
{
	bool found = false;
	letter = (wchar_t)towupper(letter);
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nvols; i++)
		if (vols[i].letter == letter) {
			snprintf(out, n, "%s", vols[i].name);
			found = true;
		}
	ReleaseSRWLockShared(&lock);
	return found;
}

static bool split_unc(const wchar_t *r, wchar_t *server, wchar_t *share);

/* a Windows path on a network share (\\SERVER\SHARE\..., or a drive
   letter for one) whose server is on the icon bar: RISC OS's
   /riscos/media/NAME for the server, and the rest from the share's name on
   (\SHARE\...), for win/integ.c */
bool win_media_unc(const wchar_t *full, char *head, size_t hn, wchar_t *rest, size_t rn)
{
	wchar_t unc[MAX_PATH];
	const wchar_t *tail = L"";
	if (full[0] == L'\\' && full[1] == L'\\')
		_snwprintf(unc, MAX_PATH, L"%ls", full);
	else if (full[0] && full[1] == L':' && (full[2] == L'\\' || !full[2])) {
		wchar_t dev[3] = { full[0], L':', 0 };
		DWORD l = MAX_PATH;
		if (WNetGetConnectionW(dev, unc, &l) != NO_ERROR)
			return false;
		tail = full + 2;
	} else
		return false;
	wchar_t server[SRVLEN], share[80];
	if (!split_unc(unc, server, share))
		return false;
	bool found = false;
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nvols; i++)
		if (!_wcsicmp(vols[i].server, server)) {
			snprintf(head, hn, "/riscos/media/%s", vols[i].name);
			found = true;
		}
	ReleaseSRWLockShared(&lock);
	if (!found)
		return false;
	const wchar_t *after = unc + 2 + wcslen(server);	/* \SHARE... */
	_snwprintf(rest, rn, L"%ls%ls", after, tail);
	return true;
}

static void write_list(void)
{
	char text[MAXV * 34] = "";
	for (int i = 0, k = 0; i < nvols && k < MAXV; i++) {
		if (!vols[i].shown)
			continue;
		k++;
		strcat(text, vols[i].name);
		strcat(text, "\n");
	}
	wchar_t p[MAX_PATH], tmp[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\mediactl\\discs", base);
	_snwprintf(tmp, MAX_PATH, L"%ls\\mediactl\\.discs", base);
	HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	DWORD put;
	WriteFile(f, text, (DWORD)strlen(text), &put, NULL);
	CloseHandle(f);
	MoveFileExW(tmp, p, MOVEFILE_REPLACE_EXISTING);
	/* every disc, with its state (discs.h); one left off by a setting is
	   "hidden" too */
	static char all[MAXALL * 340];
	all[0] = 0;
	for (int i = 0; i < nvols; i++) {
		char one[340];
		snprintf(one, sizeof one, "%s\t%s\t%s\t%s\n", vols[i].name, vols[i].shown ? "shown" : "hidden", vols[i].kind,
			 vols[i].label);
		strcat(all, one);
	}
	_snwprintf(p, MAX_PATH, L"%ls\\mediactl\\all", base);
	_snwprintf(tmp, MAX_PATH, L"%ls\\mediactl\\.all", base);
	f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	WriteFile(f, all, (DWORD)strlen(all), &put, NULL);
	CloseHandle(f);
	MoveFileExW(tmp, p, MOVEFILE_REPLACE_EXISTING);
}

/* ---- discs the user has hidden (discs.h) ----

   Kept in RoWin's settings (HKCU\Software\RoWin: HiddenDrives, the keys of
   the discs hidden; KnownDrives, those seen, for Hide New Drives;
   HideNewDrives); RUNWAY_SETTINGS_KEY names another key under Software, for
   tests */
#define MAXHID 64
static char hid[MAXHID][200];
static int nhid;
static char known[MAXHID][200];
static int nknown;
static volatile bool hide_new;
static SRWLOCK hid_lock = SRWLOCK_INIT;

static HKEY settings(void)
{
	wchar_t path[200] = L"Software\\RoWin";
	const char *e = rw_getenv("RUNWAY_SETTINGS_KEY");
	if (e && *e)
		_snwprintf(path, 200, L"Software\\%hs", e);
	HKEY k;
	return RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &k, NULL) ? NULL : k;
}

static void keys_read(const wchar_t *name, char (*list)[200], int *n)
{
	*n = 0;
	HKEY k = settings();
	if (!k)
		return;
	static wchar_t buf[MAXHID * 201 + 2];
	DWORD sz = sizeof buf - 2 * sizeof buf[0], type;
	if (!RegQueryValueExW(k, name, NULL, &type, (BYTE *)buf, &sz) && type == REG_MULTI_SZ) {
		buf[sz / sizeof buf[0]] = 0;
		buf[sz / sizeof buf[0] + 1] = 0;
		for (wchar_t *q = buf; *q && *n < MAXHID; q += wcslen(q) + 1)
			if (WideCharToMultiByte(CP_UTF8, 0, q, -1, list[*n], 200, NULL, NULL))
				(*n)++;
	}
	RegCloseKey(k);
}

static void keys_write(const wchar_t *name, char (*list)[200], int n)
{
	HKEY k = settings();
	if (!k)
		return;
	static wchar_t buf[MAXHID * 201 + 2];
	size_t o = 0;
	for (int i = 0; i < n; i++) {
		int w = MultiByteToWideChar(CP_UTF8, 0, list[i], -1, buf + o, 201);
		if (w > 0)
			o += (size_t)w;
	}
	buf[o++] = 0;
	RegSetValueExW(k, name, 0, REG_MULTI_SZ, (const BYTE *)buf, (DWORD)(o * sizeof buf[0]));
	RegCloseKey(k);
}

static int key_at(char (*list)[200], int n, const char *key)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(list[i], key))
			return i;
	return -1;
}

/* key added to (or taken from) a list kept in the settings; the oldest
   goes when it's full (hid_lock held) */
static void key_set(const wchar_t *name, char (*list)[200], int *n, const char *key, bool in)
{
	int i = key_at(list, *n, key);
	if (in == (i >= 0))
		return;
	if (in) {
		if (*n == MAXHID) {
			memmove(list[0], list[1], (MAXHID - 1) * sizeof list[0]);
			(*n)--;
		}
		snprintf(list[(*n)++], sizeof list[0], "%s", key);
	} else {
		memmove(list[i], list[i + 1], (size_t)(*n - i - 1) * sizeof list[0]);
		(*n)--;
	}
	keys_write(name, list, *n);
}

/* whether the disc remembered as key is hidden: hidden by the user before,
   or new while Hide New Drives is on */
static bool key_hidden(const char *key)
{
	AcquireSRWLockExclusive(&hid_lock);
	bool h = key_at(hid, nhid, key) >= 0;
	if (!h && key_at(known, nknown, key) < 0) {
		key_set(L"KnownDrives", known, &nknown, key, true);
		if (hide_new) {
			key_set(L"HiddenDrives", hid, &nhid, key, true);
			h = true;
		}
	}
	ReleaseSRWLockExclusive(&hid_lock);
	return h;
}

void media_hide(const char *name, bool hide)
{
	char key[200] = "";
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nvols; i++)
		if (!_stricmp(vols[i].name, name))
			snprintf(key, sizeof key, "%s", vols[i].key);
	ReleaseSRWLockShared(&lock);
	if (!key[0])
		return;
	AcquireSRWLockExclusive(&hid_lock);
	key_set(L"HiddenDrives", hid, &nhid, key, hide);
	ReleaseSRWLockExclusive(&hid_lock);
	rw_log("media: %s (%s) %s", name, key, hide ? "hidden" : "shown");
	/* (the watching thread's next look, within a second, takes it off the
	   icon bar or puts it back) */
}

bool media_hide_new(int set)
{
	if (set >= 0 && (set != 0) != hide_new) {
		hide_new = set != 0;
		HKEY k = settings();
		if (k) {
			DWORD v = hide_new;
			RegSetValueExW(k, L"HideNewDrives", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
			RegCloseKey(k);
		}
	}
	return hide_new;
}

int media_discs(struct media_disc *d, int max)
{
	int n = 0;
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nvols && n < max; i++) {
		memset(&d[n], 0, sizeof d[n]);
		snprintf(d[n].name, sizeof d[n].name, "%s", vols[i].name);
		snprintf(d[n].label, sizeof d[n].label, "%s", vols[i].label);
		snprintf(d[n].kind, sizeof d[n].kind, "%s", vols[i].kind);
		d[n].hidden = vols[i].hidden;
		d[n].off = vols[i].off;
		n++;
	}
	ReleaseSRWLockShared(&lock);
	return n;
}

/* the drives Windows's Explorer hides (its NoDrives policy, for the user or
   the PC: bit 0 A:): left off the icon bar too */
static uint32_t explorer_hides(void)
{
	uint32_t m = 0;
	HKEY roots[2] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
	for (int i = 0; i < 2; i++) {
		DWORD v = 0, sz = sizeof v;
		if (!RegGetValueW(roots[i], L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoDrives",
				  RRF_RT_REG_DWORD | RRF_RT_REG_BINARY, NULL, &v, &sz))
			m |= v;
	}
	return m & 0x3ffffff;
}

/* ---- network servers ---- */

#define MAXSRV 16
#define MAXSHARE 64
/* the servers known, with the shares in use on each (for a server that
   won't list its shares) and when its shares were last asked for */
static struct srv {
	wchar_t name[SRVLEN];
	wchar_t inuse[16][80];
	int ninuse;
	ULONGLONG asked;
	volatile bool asking;
	volatile int usable;	/* 0 not known yet, 1 a share opens, 2 none does */
	bool remembered;	/* in the list kept from last time */
} srvs[MAXSRV];
static int nsrvs;
static SRWLOCK srv_lock = SRWLOCK_INIT;

/* "\\SERVER\SHARE..." -> SERVER and SHARE */
static bool split_unc(const wchar_t *r, wchar_t *server, wchar_t *share)
{
	if (!r || r[0] != L'\\' || r[1] != L'\\')
		return false;
	const wchar_t *s = r + 2, *e = wcschr(s, L'\\');
	size_t l = e ? (size_t)(e - s) : wcslen(s);
	if (!l || l >= SRVLEN)
		return false;
	wcsncpy(server, s, l);
	server[l] = 0;
	share[0] = 0;
	if (e) {
		const wchar_t *t = e + 1, *te = wcschr(t, L'\\');
		size_t tl = te ? (size_t)(te - t) : wcslen(t);
		if (tl >= 80)
			tl = 79;
		wcsncpy(share, t, tl);
		share[tl] = 0;
	}
	return true;
}

/* a server (and a share in use there) noted in the list being made */
static void note(wchar_t (*list)[SRVLEN], int *n, const wchar_t *unc)
{
	wchar_t server[SRVLEN], share[80];
	if (!split_unc(unc, server, share))
		return;
	int i;
	for (i = 0; i < *n; i++)
		if (!_wcsicmp(list[i], server))
			break;
	if (i == *n && *n < MAXSRV)
		wcscpy(list[(*n)++], server);
	if (!share[0])
		return;
	AcquireSRWLockExclusive(&srv_lock);
	for (i = 0; i < nsrvs; i++)
		if (!_wcsicmp(srvs[i].name, server))
			break;
	if (i == nsrvs && nsrvs < MAXSRV) {
		memset(&srvs[i], 0, sizeof srvs[i]);
		wcscpy(srvs[nsrvs++].name, server);
	}
	if (i < nsrvs) {
		struct srv *v = &srvs[i];
		int k;
		for (k = 0; k < v->ninuse; k++)
			if (!_wcsicmp(v->inuse[k], share))
				break;
		if (k == v->ninuse && k < 16)
			wcscpy(v->inuse[v->ninuse++], share);
	}
	ReleaseSRWLockExclusive(&srv_lock);
}

/* Explorer's network locations (%APPDATA%\Microsoft\Windows\Network
   Shortcuts\NAME\target.lnk): their targets, looked at every 10 s */
static wchar_t shortcut_targets[MAXSRV][MAX_PATH];
static int nshortcuts;
static ULONGLONG shortcuts_at;
static void read_shortcuts(void)
{
	ULONGLONG now = GetTickCount64();
	if (shortcuts_at && now - shortcuts_at < 10000)
		return;
	shortcuts_at = now;
	nshortcuts = 0;
	wchar_t dir[MAX_PATH], pat[MAX_PATH];
	DWORD l = GetEnvironmentVariableW(L"APPDATA", dir, MAX_PATH);
	if (!l || l >= MAX_PATH - 64)
		return;
	wcscat(dir, L"\\Microsoft\\Windows\\Network Shortcuts");
	_snwprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.' || nshortcuts >= MAXSRV)
			continue;
		wchar_t lnk[MAX_PATH];
		_snwprintf(lnk, MAX_PATH, L"%ls\\%ls\\target.lnk", dir, fd.cFileName);
		IShellLinkW *sl = NULL;
		if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl)))
			continue;
		IPersistFile *pf = NULL;
		if (SUCCEEDED(sl->lpVtbl->QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
			wchar_t t[MAX_PATH] = L"";
			if (SUCCEEDED(pf->lpVtbl->Load(pf, lnk, STGM_READ)) &&
			    SUCCEEDED(sl->lpVtbl->GetPath(sl, t, MAX_PATH, NULL, SLGP_RAWPATH)) && t[0] == L'\\' && t[1] == L'\\')
				wcscpy(shortcut_targets[nshortcuts++], t);
			pf->lpVtbl->Release(pf);
		}
		sl->lpVtbl->Release(sl);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

/* Explorer's Network view (the shell's Network folder, FOLDERID_NetworkFolder):
   the computers network discovery finds, those whose parsing name is
   \\NAME. Slow, so a thread of its own looks every 30 s */
static wchar_t found[MAXSRV][SRVLEN];
static int nfound;
static SRWLOCK found_lock = SRWLOCK_INIT;
/* the last list found, kept in the registry (HKCU\Software\RoWin,
   NetworkServers) so the icons are there at once next time */
static void servers_saved(bool save)
{
	HKEY k;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\RoWin", 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &k, NULL))
		return;
	wchar_t buf[MAXSRV * (SRVLEN + 1) + 1];
	if (save) {
		size_t o = 0;
		for (int i = 0; i < nfound; i++) {
			wcscpy(buf + o, found[i]);
			o += wcslen(found[i]) + 1;
		}
		buf[o++] = 0;
		RegSetValueExW(k, L"NetworkServers", 0, REG_MULTI_SZ, (const BYTE *)buf, (DWORD)(o * sizeof buf[0]));
	} else {
		DWORD sz = sizeof buf - 2 * sizeof buf[0], type;
		if (!RegQueryValueExW(k, L"NetworkServers", NULL, &type, (BYTE *)buf, &sz) && type == REG_MULTI_SZ) {
			buf[sz / sizeof buf[0]] = 0;
			buf[sz / sizeof buf[0] + 1] = 0;
			for (wchar_t *p = buf; *p && nfound < MAXSRV; p += wcslen(p) + 1)
				if (wcslen(p) < SRVLEN)
					wcscpy(found[nfound++], p);
		}
	}
	RegCloseKey(k);
}

static void *discover(void *arg)
{
	(void)arg;
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	ULONGLONG start = GetTickCount64();
	for (;;) {
		wchar_t now[MAXSRV][SRVLEN];
		int n = 0;
		PIDLIST_ABSOLUTE net = NULL;
		IShellFolder *desk = NULL, *nf = NULL;
		IEnumIDList *en = NULL;
		if (SUCCEEDED(SHGetKnownFolderIDList(&FOLDERID_NetworkFolder, 0, NULL, &net)) &&
		    SUCCEEDED(SHGetDesktopFolder(&desk)) &&
		    SUCCEEDED(desk->lpVtbl->BindToObject(desk, (PCUIDLIST_RELATIVE)net, NULL, &IID_IShellFolder, (void **)&nf)) &&
		    nf->lpVtbl->EnumObjects(nf, NULL, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &en) == S_OK && en) {
			PITEMID_CHILD it;
			while (n < MAXSRV && en->lpVtbl->Next(en, 1, &it, NULL) == S_OK) {
				STRRET sr;
				wchar_t pn[MAX_PATH];
				if (SUCCEEDED(nf->lpVtbl->GetDisplayNameOf(nf, it, SHGDN_FORPARSING, &sr)) &&
				    SUCCEEDED(StrRetToBufW(&sr, it, pn, MAX_PATH)) && pn[0] == L'\\' && pn[1] == L'\\' &&
				    pn[2] && !wcschr(pn + 2, L'\\') && wcslen(pn + 2) < SRVLEN)
					wcscpy(now[n++], pn + 2);
				CoTaskMemFree(it);
			}
		}
		if (en)
			en->lpVtbl->Release(en);
		if (nf)
			nf->lpVtbl->Release(nf);
		if (desk)
			desk->lpVtbl->Release(desk);
		if (net)
			CoTaskMemFree(net);
		/* discovery finds nothing at first (Explorer's own view fills in
		   over a few seconds): looked at every 3 s for the first minute,
		   keeping the list remembered from last time until it finds some */
		bool early = GetTickCount64() - start < 60000;
		if (!n && early) {
			Sleep(3000);
			continue;
		}
		AcquireSRWLockExclusive(&found_lock);
		bool changed = n != nfound;
		for (int i = 0; !changed && i < n; i++)
			changed = wcscmp(now[i], found[i]) != 0;
		memcpy(found, now, sizeof now);
		nfound = n;
		if (changed)
			servers_saved(true);
		ReleaseSRWLockExclusive(&found_lock);
		if (changed) {
			char names[MAXSRV * (SRVLEN + 2)] = "";
			for (int i = 0; i < n; i++) {
				char one[SRVLEN + 4];
				snprintf(one, sizeof one, "%s%ls", i ? ", " : "", now[i]);
				strcat(names, one);
			}
			rw_log("media: Explorer's Network view: %s", n ? names : "no computers");
		}
		Sleep(early ? 3000 : 30000);
	}
	return NULL;
}

/* the servers now: those with shares in use, Explorer's network locations'
   and those in its Network view */
static int servers(wchar_t (*list)[SRVLEN])
{
	int n = 0;
	HANDLE e;
	if (WNetOpenEnumW(RESOURCE_CONNECTED, RESOURCETYPE_DISK, 0, NULL, &e) == NO_ERROR) {
		static BYTE buf[16384];
		for (;;) {
			DWORD count = (DWORD)-1, size = sizeof buf;
			DWORD r = WNetEnumResourceW(e, &count, buf, &size);
			if (r != NO_ERROR)
				break;
			NETRESOURCEW *nr = (NETRESOURCEW *)buf;
			for (DWORD i = 0; i < count; i++)
				note(list, &n, nr[i].lpRemoteName);
		}
		WNetCloseEnum(e);
	}
	read_shortcuts();
	for (int i = 0; i < nshortcuts; i++)
		note(list, &n, shortcut_targets[i]);
	AcquireSRWLockShared(&found_lock);
	for (int i = 0; i < nfound; i++) {
		wchar_t unc[SRVLEN + 2];
		_snwprintf(unc, SRVLEN + 2, L"\\\\%ls", found[i]);
		note(list, &n, unc);
	}
	ReleaseSRWLockShared(&found_lock);
	return n;
}

/* a server's shares, as folders in its folder (ROOT\riscos\media\NAME):
   asked of the server in a thread of its own (NetShareEnum can take a
   while), with the shares in use there too */
struct ask { wchar_t server[SRVLEN]; char name[32]; };
static void *ask_shares(void *arg)
{
	struct ask *a = arg;
	wchar_t names[MAXSHARE][80];
	int n = 0;
	SHARE_INFO_1 *si = NULL;
	DWORD read = 0, total = 0;
	wchar_t unc[SRVLEN + 2];
	_snwprintf(unc, SRVLEN + 2, L"\\\\%ls", a->server);
	NET_API_STATUS st = NetShareEnum(unc, 1, (LPBYTE *)&si, MAX_PREFERRED_LENGTH, &read, &total, NULL);
	if ((st == NERR_Success || st == ERROR_MORE_DATA) && si) {
		for (DWORD i = 0; i < read && n < MAXSHARE; i++) {
			const wchar_t *nm = si[i].shi1_netname;
			size_t l = wcslen(nm);
			if ((si[i].shi1_type & 0xff) != STYPE_DISKTREE || (si[i].shi1_type & STYPE_SPECIAL) || !l ||
			    nm[l - 1] == L'$' || l >= 80)
				continue;
			wcscpy(names[n++], nm);
		}
	}
	if (si)
		NetApiBufferFree(si);
	AcquireSRWLockShared(&srv_lock);
	for (int i = 0; i < nsrvs; i++)
		if (!_wcsicmp(srvs[i].name, a->server))
			for (int k = 0; k < srvs[i].ninuse && n < MAXSHARE; k++) {
				int j;
				for (j = 0; j < n; j++)
					if (!_wcsicmp(names[j], srvs[i].inuse[k]))
						break;
				if (j == n)
					wcscpy(names[n++], srvs[i].inuse[k]);
			}
	ReleaseSRWLockShared(&srv_lock);
	wchar_t d[MAX_PATH];
	_snwprintf(d, MAX_PATH, L"%ls\\media\\%hs", base, a->name);
	CreateDirectoryW(d, NULL);
	/* folders for shares gone (empty: RoWin's own) go too, when the server
	   said which it has (not when it wouldn't: the last list stays) */
	bool said = st == NERR_Success || st == ERROR_MORE_DATA;
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", d);
	WIN32_FIND_DATAW fd;
	HANDLE h = said ? FindFirstFileW(pat, &fd) : INVALID_HANDLE_VALUE;
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.cFileName[0] == L'.')
				continue;
			int j;
			for (j = 0; j < n; j++)
				if (!_wcsicmp(names[j], fd.cFileName))
					break;
			if (j == n) {
				wchar_t p[MAX_PATH];
				_snwprintf(p, MAX_PATH, L"%ls\\%ls", d, fd.cFileName);
				RemoveDirectoryW(p);
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	for (int j = 0; j < n; j++) {
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\%ls", d, names[j]);
		CreateDirectoryW(p, NULL);
	}
	/* usable: one of its shares opens (a server with no password Windows
	   knows, or no shares, gets no icon) */
	int usable = 2;
	for (int j = 0; j < n && usable == 2; j++) {
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"\\\\%ls\\%ls", a->server, names[j]);
		DWORD at = GetFileAttributesW(p);
		if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY))
			usable = 1;
	}
	AcquireSRWLockExclusive(&srv_lock);
	for (int i = 0; i < nsrvs; i++)
		if (!_wcsicmp(srvs[i].name, a->server)) {
			if (srvs[i].usable != usable)
				rw_log("media: %ls has %d share%s (NetShareEnum %lu, %lu listed): %s", a->server, n,
				       n == 1 ? "" : "s", (unsigned long)st, (unsigned long)read,
				       usable == 1 ? "usable" : "none opens, no icon");
			srvs[i].usable = usable;
			srvs[i].asked = GetTickCount64();
			srvs[i].asking = false;
		}
	ReleaseSRWLockExclusive(&srv_lock);
	free(a);
	return NULL;
}

/* each server's shares asked for when it appears and every 30 s after;
   whether it may have an icon now (usable, or not known yet and remembered
   from last time) */
static bool refresh_shares(const struct vol *v)
{
	ULONGLONG now = GetTickCount64();
	bool go = false;
	AcquireSRWLockExclusive(&srv_lock);
	int i;
	for (i = 0; i < nsrvs; i++)
		if (!_wcsicmp(srvs[i].name, v->server))
			break;
	if (i == nsrvs && nsrvs < MAXSRV) {
		memset(&srvs[i], 0, sizeof srvs[i]);
		wcscpy(srvs[nsrvs++].name, v->server);
	}
	if (i < nsrvs && !srvs[i].asking && (!srvs[i].asked || now - srvs[i].asked > 30000)) {
		srvs[i].asking = true;
		go = true;
	}
	bool may = i < nsrvs && (srvs[i].usable == 1 || (srvs[i].usable == 0 && srvs[i].remembered));
	ReleaseSRWLockExclusive(&srv_lock);
	if (!go)
		return may;
	struct ask *a = calloc(1, sizeof *a);
	wcscpy(a->server, v->server);
	snprintf(a->name, sizeof a->name, "%s", v->name);
	pthread_t th;
	if (pthread_create(&th, NULL, ask_shares, a) == 0)
		pthread_detach(th);
	else {
		free(a);
		AcquireSRWLockExclusive(&srv_lock);
		srvs[i].asking = false;
		ReleaseSRWLockExclusive(&srv_lock);
	}
	return may;
}

static bool srv_hidden(const wchar_t *s)
{
	for (int i = 0; i < nhidden_srv; i++)
		if (!_wcsicmp(hidden_srv[i], s))
			return true;
	return false;
}

/* the drives now: those ready, not ejected, and the servers */
static void scan(void)
{
	struct vol now[MAXALL];
	int n = 0, shown = 0;
	DWORD mask = GetLogicalDrives();
	/* Explorer's hidden drives, looked at every 10 s */
	static uint32_t nodrives;
	static ULONGLONG nodrives_at;
	if (!nodrives_at || GetTickCount64() - nodrives_at > 10000) {
		uint32_t m = explorer_hides();
		if (m != nodrives || !nodrives_at) {
			char l[80] = "";
			for (int d = 0; d < 26; d++)
				if (m & (1u << d))
					snprintf(l + strlen(l), sizeof l - strlen(l), "%c: ", 'A' + d);
			if (m)
				rw_log("media: Explorer hides %sso the icon bar does too", l);
		}
		nodrives = m;
		nodrives_at = GetTickCount64();
	}
	mask &= ~nodrives;
	UINT old = SetErrorMode(SEM_FAILCRITICALERRORS);	/* no "insert a disc" boxes */
	for (int d = 0; d < 26 && n < MAXALL; d++) {
		if (!(mask & (1u << d)) || (hidden & (1u << d)))
			continue;
		wchar_t root[4] = { (wchar_t)('A' + d), L':', L'\\', 0 };
		UINT type = GetDriveTypeW(root);
		if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_REMOTE && type != DRIVE_CDROM &&
		    type != DRIVE_RAMDISK)
			continue;
		/* a network drive's server has an icon instead */
		if (type == DRIVE_REMOTE)
			continue;
		wchar_t label[MAX_PATH + 1] = L"";
		if (!GetVolumeInformationW(root, label, MAX_PATH + 1, NULL, NULL, NULL, NULL, 0))
			continue;	/* not ready: an empty card reader, a DVD drive with no disc */
		struct vol *v = &now[n];
		riscos_name(label, v->name, sizeof v->name);
		if (!v->name[0])
			snprintf(v->name, sizeof v->name, "Drive_%c", 'A' + d);
		for (int i = 0; i < n; i++)
			if (!_stricmp(now[i].name, v->name)) {	/* two the same: the letter tells them apart */
				size_t l = strlen(v->name);
				snprintf(v->name + (l > 26 ? 26 : l), sizeof v->name - (l > 26 ? 26 : l), "_%c", 'A' + d);
				break;
			}
		v->letter = root[0];
		v->server[0] = 0;
		snprintf(v->kind, sizeof v->kind, "%s", type == DRIVE_REMOVABLE ? "removable" : type == DRIVE_CDROM ? "cd" : "hard");
		char lb[60];
		if (!WideCharToMultiByte(CP_UTF8, 0, label[0] ? label : L"Local Disk", -1, lb, sizeof lb, NULL, NULL))
			snprintf(lb, sizeof lb, "Drive");
		snprintf(v->label, sizeof v->label, "%s (%c:)", lb, 'A' + d);
		/* remembered by its volume's GUID (\\?\Volume{...}\), else its label */
		wchar_t guid[64];
		if (GetVolumeNameForVolumeMountPointW(root, guid, 64) && wcsstr(guid, L"{"))
			snprintf(v->key, sizeof v->key, "vol:%ls", wcsstr(guid, L"{"));
		else
			snprintf(v->key, sizeof v->key, "name:%s", lb);
		{
			char *b = strchr(v->key, '}');
			if (b)
				b[1] = 0;
		}
		v->off = !show_local && (type == DRIVE_FIXED || type == DRIVE_RAMDISK);
		v->hidden = key_hidden(v->key);
		v->shown = !v->off && !v->hidden && shown < MAXV;
		shown += v->shown;
		n++;
	}
	SetErrorMode(old);
	{
		wchar_t list[MAXSRV][SRVLEN];
		int ns = servers(list);
		for (int k = 0; k < ns && n < MAXALL; k++) {
			if (srv_hidden(list[k]))
				continue;
			struct vol *v = &now[n];
			riscos_name(list[k], v->name, sizeof v->name);
			if (!v->name[0])
				continue;
			for (int i = 0; i < n; i++)
				if (!_stricmp(now[i].name, v->name)) {
					size_t l = strlen(v->name);
					snprintf(v->name + (l > 26 ? 26 : l), sizeof v->name - (l > 26 ? 26 : l), "_%d", k);
					break;
				}
			v->letter = 0;
			wcscpy(v->server, list[k]);
			if (!refresh_shares(v))
				continue;	/* (none of its shares opens, or not known yet) */
			snprintf(v->kind, sizeof v->kind, "network");
			snprintf(v->label, sizeof v->label, "\\\\%ls", list[k]);
			snprintf(v->key, sizeof v->key, "srv:%ls", list[k]);
			for (char *c = v->key; *c; c++)
				*c = (char)tolower((unsigned char)*c);
			v->off = !show_net;
			v->hidden = key_hidden(v->key);
			v->shown = !v->off && !v->hidden && shown < MAXV;
			shown += v->shown;
			n++;
		}
	}
	bool same = n == nvols;
	for (int i = 0; same && i < n; i++)
		same = now[i].letter == vols[i].letter && !strcmp(now[i].name, vols[i].name) &&
		       !wcscmp(now[i].server, vols[i].server) && now[i].shown == vols[i].shown &&
		       now[i].hidden == vols[i].hidden && now[i].off == vols[i].off;
	/* (the first look writes the list even when there's nothing: one
	   left from the last run would stay) */
	static bool listed;
	if (same && listed)
		return;
	listed = true;
	for (int i = 0; i < n; i++) {
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\media\\%hs", base, now[i].name);
		CreateDirectoryW(p, NULL);
	}
	AcquireSRWLockExclusive(&lock);
	memcpy(vols, now, sizeof now);
	nvols = n;
	ReleaseSRWLockExclusive(&lock);
	write_list();
	char names[MAXALL * 130] = "";
	for (int i = 0; i < n; i++) {
		char one[130];
		if (vols[i].server[0])
			snprintf(one, sizeof one, "%s%s=\\\\%ls%s", i ? ", " : "", vols[i].name, vols[i].server,
				 vols[i].shown ? "" : vols[i].hidden ? " (hidden by you)" : " (hidden)");
		else
			snprintf(one, sizeof one, "%s%s=%c:%s", i ? ", " : "", vols[i].name, (char)vols[i].letter,
				 vols[i].shown ? "" : vols[i].hidden ? " (hidden by you)" : " (hidden)");
		strcat(names, one);
	}
	rw_log("media: %s", n ? names : "no drives");
}

/* the Explorer's Eject, for a USB stick or card: Windows makes it safe to
   remove (or says why not) */
static void eject_drive(wchar_t letter)
{
	wchar_t cmd[400];
	_snwprintf(cmd, 400,
		   L"powershell.exe -NoProfile -NonInteractive -Command \"(New-Object -ComObject Shell.Application)"
		   L".Namespace(17).ParseName('%lc:').InvokeVerb('Eject')\"",
		   letter);
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi;
	if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, 20000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

/* RISC OS hiding a disc or showing it again: hide-NAME, show-NAME (discs.h) */
static void hides(void)
{
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\mediactl\\*", base);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		bool hide = !_wcsnicmp(fd.cFileName, L"hide-", 5), show = !_wcsnicmp(fd.cFileName, L"show-", 5);
		if (!hide && !show)
			continue;
		char nm[64];
		WideCharToMultiByte(CP_UTF8, 0, fd.cFileName + 5, -1, nm, sizeof nm, NULL, NULL);
		nm[strcspn(nm, ",")] = 0;	/* (a RISC OS file type) */
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\mediactl\\%ls", base, fd.cFileName);
		DeleteFileW(p);
		media_hide(nm, hide);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static void ejects(void)
{
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\mediactl\\eject-*", base);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		char nm[64];
		WideCharToMultiByte(CP_UTF8, 0, fd.cFileName + 6, -1, nm, sizeof nm, NULL, NULL);
		char *comma = strchr(nm, ',');	/* (a RISC OS file type) */
		if (comma)
			*comma = 0;
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH, L"%ls\\mediactl\\%ls", base, fd.cFileName);
		DeleteFileW(p);
		if (filecore_eject(nm))	/* a real FileCore disc RISC OS has (SCSILinux's name) */
			continue;
		wchar_t letter = 0, server[SRVLEN] = L"";
		for (int i = 0; i < nvols; i++)
			if (!strcmp(vols[i].name, nm)) {
				letter = vols[i].letter;
				wcscpy(server, vols[i].server);
			}
		if (server[0] && nhidden_srv < MAXV) {
			rw_log("media: eject %s (\\\\%ls): hidden until RoWin starts again", nm, server);
			wcscpy(hidden_srv[nhidden_srv++], server);
			scan();
			continue;
		}
		if (!letter)
			continue;
		wchar_t root[4] = { letter, L':', L'\\', 0 };
		rw_log("media: eject %s (%c:)", nm, (char)letter);
		if (GetDriveTypeW(root) == DRIVE_REMOVABLE)
			eject_drive(letter);
		else
			hidden |= 1u << (letter - 'A');
		scan();
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static void *watch(void *arg)
{
	(void)arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);	/* (the network locations' shortcuts) */
	for (;;) {
		ejects();
		hides();
		scan();
		Sleep(1000);
	}
	return NULL;
}

/* Settings > Show Network Shares on the Icon Bar: the next look (within a
   second) adds or takes away the network drives */
void media_show_network(bool on)
{
	show_net = on;
}

/* Settings > Show Local Drives on the Icon Bar: the PC's fixed drives */
void media_show_local(bool on)
{
	show_local = on;
}

void media_win_init(const char *root)
{
	if (!root || !*root)
		return;
	wchar_t r[MAX_PATH], p[MAX_PATH];
	MultiByteToWideChar(CP_UTF8, 0, root, -1, r, MAX_PATH);
	if (rw_getenv("RUNWAY_NO_MEDIA")) {
		/* (the data folder is kept between runs: no list from the last) */
		_snwprintf(p, MAX_PATH, L"%ls\\riscos\\mediactl\\discs", r);
		DeleteFileW(p);
		return;
	}
	/* (RoWin's Settings, or for tests without the window) */
	const char *e;
	if ((e = rw_getenv("RUNWAY_LOCAL_DRIVES")))
		show_local = atoi(e) != 0;
	if ((e = rw_getenv("RUNWAY_NETWORK_SHARES")))
		show_net = atoi(e) != 0;
	/* the discs hidden (discs.h) */
	keys_read(L"HiddenDrives", hid, &nhid);
	keys_read(L"KnownDrives", known, &nknown);
	{
		HKEY k = settings();
		DWORD v = 0, sz = sizeof v;
		if (k && !RegQueryValueExW(k, L"HideNewDrives", NULL, NULL, (BYTE *)&v, &sz))
			hide_new = v != 0;
		if (k)
			RegCloseKey(k);
	}
	if (nhid)
		rw_log("media: %d disc%s hidden", nhid, nhid == 1 ? "" : "s");
	_snwprintf(base, MAX_PATH, L"%ls\\riscos", r);
	CreateDirectoryW(base, NULL);
	_snwprintf(p, MAX_PATH, L"%ls\\mediactl", base);
	CreateDirectoryW(p, NULL);
	_snwprintf(p, MAX_PATH, L"%ls\\media", base);
	CreateDirectoryW(p, NULL);
	net_status_init(base);	/* Configure's network panel (win/net.c) */
	filecore_win_init(base);	/* FileCore discs for SCSIFS (win/filecore.c) */
	servers_saved(false);	/* (the servers found last time, at once) */
	for (int i = 0; i < nfound && nsrvs < MAXSRV; i++) {
		memset(&srvs[nsrvs], 0, sizeof srvs[nsrvs]);
		wcscpy(srvs[nsrvs].name, found[i]);
		srvs[nsrvs++].remembered = true;
	}
	if (nfound)
		rw_log("media: %d network server%s remembered from last time", nfound, nfound == 1 ? "" : "s");
	pthread_t th;
	if (pthread_create(&th, NULL, discover, NULL) == 0)
		pthread_detach(th);
	scan();
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}
