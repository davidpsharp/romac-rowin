/*
 * root.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RISC OS's own view of the files (macOS): IXFS:$ as RISC OS on Linux has
 * it, made by Runway's path translation.
 *
 * On Linux, RISC OS on Linux's display helper gives RISC OS a private root
 * (a new mount namespace and pivot_root) holding only /riscos (HardDisc4,
 * the discs, its control folders), /opt/riscos (the ROM, NativeSupport),
 * /etc, /tmp, /run, /proc and a few /dev entries, as an ordinary user. macOS
 * has no mount namespaces (and chroot needs root), so here every path the
 * guest gives is resolved within the same tree, and paths given back
 * (getcwd, readlink) are put into it:
 *
 *   /                      a folder of Runway's own, listing the Mac's
 *                          useful folders (RoMac's places):
 *     Home                 the user's home folder (the same name for everyone)
 *     Shared               /Users/Shared
 *     Applications         /Applications: read only
 *     iCloud               iCloud Drive, as the Finder shows it: its own
 *                          folder, and each app's that the app makes public
 *                          (Pages, Numbers...: the Documents of ~/Library/
 *                          Mobile Documents/...~APP), by the app's name
 *     NAME                 each cloud drive in ~/Library/CloudStorage
 *                          (Google Drive, OneDrive...), by its provider; one
 *                          holding just one folder (Google Drive's My Drive)
 *                          is that folder
 *   and, unlisted (its paths work; HardDisc4 and the discs are on the icon bar):
 *     riscos               Runway's folder for RISC OS (mac/media.c), with
 *       HardDisc4          the data folder's hd4
 *       media/NAME         each Mac volume on the icon bar (mac/media.c)
 *       drops/N/NAME       a Mac file or folder dropped from outside the rest
 *       Mac                the home folder again (unlisted; the old name)
 *   and, unlisted, what the guest's own programs use, as on Linux:
 *   /opt/riscos            the data folder's native (NativeSupport, the boot
 *                          file): read only
 *   /etc                   resolv.conf and hosts, copied at start: read only
 *   /tmp                   the data folder's tmp, emptied at each start
 *   /dev/null, zero, random, urandom
 *   /proc, /sys, /run/riscos-sound   Runway's own, as before
 *
 * A path is made absolute (relative ones from the directory or working
 * directory's place in the tree), '.' and '..' are worked out by name ('..'
 * stops at /), and the result is looked up in the table. Anything else
 * doesn't exist. Opens are checked after the event: a Mac symlink that
 * leads outside the tree gives ENOENT. This is a view, not a sandbox: Runway
 * is one process with the user's rights, where Linux's kernel enforces it.
 *
 * On when the launcher gives the places (RUNWAY_ROOT_HD4, RUNWAY_ROOT_OPT,
 * RUNWAY_ROOT_TMP) and RUNWAY_PROTECT isn't "off"; Runway run by hand, and
 * the tests, see the Mac's own / as before.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>

#include "runway.h"
#include "usbfs.h"

static bool on;
static char root[MAXPATHLEN];		/* the guest's / */
static char riscos_dir[MAXPATHLEN];	/* the guest's /riscos (mac/media.c's) */

struct place {
	char guest[NAME_MAX + 2];
	char mac[MAXPATHLEN];
	bool ro;
};
#define MAXPLACES 128
static struct place places[MAXPLACES];
static int nplaces;

static const char *const devs[] = { "null", "zero", "random", "urandom" };	/* macOS has no /dev/full */

/* Mac files dropped from outside the tree: /riscos/drops/N/NAME */
#define NGRANTS 256
static struct grant {
	char *mac;	/* the dropped object (real path) */
	char *name;	/* its name (the last part of mac) */
} grants[NGRANTS];
static int ngrants;
static pthread_mutex_t grant_lock = PTHREAD_MUTEX_INITIALIZER;

bool root_on(void)
{
	return on;
}

/* Show Hidden Mac Files (RoMac's setting, default off; RUNWAY_HIDDEN_FILES=0|1
   overrides it): off, listings of the Mac's folders leave out what the
   Finder hides. RoMac's data folder (HardDisc4) and Runway's own are shown
   whole: there a name starting with '.' is a RISC OS file's '/'. */
static bool show_hidden, hidden_ready;
/* iCloud Drive's apps' folders, listed in it as the Finder does */
#define MAXAPPS 80
static char icloud_mac[MAXPATHLEN];
static const char *icloud_apps[MAXAPPS];
static int nicloud_apps;

/* name: one in /'s listing (m, the folder being listed, is /). Whether
   it's a place whose Mac folder has gone since (a cloud drive
   disconnected): left out, as RISC OS's Filer can't show it */
bool root_gone(const char *m, const char *name)
{
	if (!on || strcmp(m, root))
		return false;
	struct stat st;
	for (int i = 0; i < nplaces; i++)
		if (places[i].guest[0] == '/' && !strcmp(places[i].guest + 1, name))
			return stat(places[i].mac, &st) != 0;
	return false;
}

const char *const *root_extra(const char *m, int *n)
{
	*n = 0;
	if (!on || !icloud_mac[0] || strcmp(m, icloud_mac))
		return NULL;
	*n = nicloud_apps;
	return icloud_apps;
}
static char own_data[MAXPATHLEN], own_top[MAXPATHLEN];

void root_show_hidden(bool show)
{
	show_hidden = show;
}

static void hidden_init(const char *top)
{
	const char *e = rw_getenv("RUNWAY_HIDDEN_FILES"), *d = rw_getenv("RUNWAY_DATA");
	Boolean have = false;
	Boolean pref = CFPreferencesGetAppBooleanValue(CFSTR("ShowHiddenMacFiles"), CFSTR("com.davidsharp.romac"), &have);
	show_hidden = e ? atoi(e) != 0 : have && pref;
	if (!realpath(top, own_top))
		snprintf(own_top, sizeof own_top, "%s", top);
	if (!d || !*d || !realpath(d, own_data))
		own_data[0] = 0;
	hidden_ready = true;
}

static const char *under(const char *q, const char *p);

/* m: a Mac folder being listed. Whether its listing leaves out hidden files. */
/* whether Finder's own files (.DS_Store) are left out even where nothing
   else is (the data folder, HardDisc4): unless Show Hidden Mac Files */
bool root_hides_finder_files(void)
{
	return hidden_ready && !show_hidden;
}

bool root_hides_in(const char *m)
{
	if (on && !strcmp(m, root))
		return true;	/* /'s system folders (etc, dev...): always */
	return hidden_ready && !show_hidden && !(own_top[0] && under(m, own_top)) && !(own_data[0] && under(m, own_data));
}

/* m: a Mac file's path. Whether it's outside RoMac's own folders (the data
   folder, Runway's), where its execute bits mean nothing to RISC OS */
bool root_noexec(const char *m)
{
	return on && hidden_ready && m[0] == '/' && !(own_top[0] && under(m, own_top)) &&
	       !(own_data[0] && under(m, own_data));
}

/* p (n bytes) as its real path, if it exists */
static void real(char *p, size_t n)
{
	char r[MAXPATHLEN];
	if (realpath(p, r) && strlen(r) < n)
		strcpy(p, r);
}

/* within: q is p or under it; gives what follows (empty, or from the /) */
static const char *under(const char *q, const char *p)
{
	size_t l = strlen(p);
	if (l && p[l - 1] == '/')
		l--;
	if (strncmp(q, p, l) || (q[l] && q[l] != '/'))
		return NULL;
	return q + l;
}

static void empty_tree(const char *d)
{
	char cmd[MAXPATHLEN + 64];
	if (!strstr(d, "/RoMac") && !strstr(d, "/tmp"))
		return;
	/* only what's inside: the folder stays */
	DIR *dd = opendir(d);
	struct dirent *e;
	while (dd && (e = readdir(dd))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(cmd, sizeof cmd, "%s/%s", d, e->d_name);
		rm_tree(cmd);
	}
	if (dd)
		closedir(dd);
}

static void copy_file(const char *from, const char *to)
{
	FILE *f = fopen(from, "rb"), *t = f ? fopen(to, "wb") : NULL;
	char b[4096];
	size_t n;
	while (t && (n = fread(b, 1, sizeof b, f)) > 0)
		fwrite(b, 1, n, t);
	if (f)
		fclose(f);
	if (t)
		fclose(t);
}

/* a place: guest path g for Mac folder m (if it's there), listed in / */
static void add_place(const char *g, const char *m, bool ro, bool listed)
{
	struct stat st;
	if (nplaces >= MAXPLACES || stat(m, &st) || !S_ISDIR(st.st_mode))
		return;
	for (int i = 0; i < nplaces; i++)
		if (!strcmp(places[i].guest, g))
			return;
	struct place *p = &places[nplaces++];
	snprintf(p->guest, sizeof p->guest, "%s", g);
	snprintf(p->mac, sizeof p->mac, "%s", m);
	real(p->mac, sizeof p->mac);
	p->ro = ro;
	if (listed) {
		char d[MAXPATHLEN];
		snprintf(d, sizeof d, "%s%s", root, g);
		mkdir(d, 0755);
	}
}

/* m: a cloud drive's folder. If all it shows (as the Finder would) is one
   folder, that folder (Google Drive's My Drive, with no Shared drives or
   Other computers beside it), so the drive opens on the files. Gives how
   many things it shows (0, 1, or 2 for more). */
static int one_level(char *m, size_t n)
{
	DIR *dd = opendir(m);
	struct dirent *e;
	struct stat st;
	char only[NAME_MAX + 1] = "";
	int k = 0;
	while (dd && k < 2 && (e = readdir(dd))) {
		if (e->d_name[0] == '.' || (fstatat(dirfd(dd), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && (st.st_flags & UF_HIDDEN)))
			continue;
		snprintf(only, sizeof only, "%s", e->d_name);
		k++;
	}
	if (dd)
		closedir(dd);
	char one[MAXPATHLEN];
	if (k == 1 && snprintf(one, sizeof one, "%s/%s", m, only) < (int)sizeof one && !stat(one, &st) && S_ISDIR(st.st_mode))
		snprintf(m, n, "%s", one);
	return k;
}

/* shortest name first: OneDrive-Personal before a leftover
   OneDrive-Personal(3), so it's the one named OneDrive */
static int by_length(const struct dirent **a, const struct dirent **b)
{
	size_t la = strlen((*a)->d_name), lb = strlen((*b)->d_name);
	return la != lb ? (la < lb ? -1 : 1) : strcmp((*a)->d_name, (*b)->d_name);
}

/* each cloud drive (~/Library/CloudStorage/PROVIDER-ACCOUNT) as PROVIDER, or
   by its whole name if two share it; names RISC OS can't use (':') and
   empty ones (a provider's leftover, holding only its hidden Trash) left
   out */
static void cloud_places(const char *home)
{
	char cs[MAXPATHLEN], m[MAXPATHLEN], g[NAME_MAX + 2];
	snprintf(cs, sizeof cs, "%s/Library/CloudStorage", home);
	struct dirent **es = NULL;
	int ne = scandir(cs, &es, NULL, by_length);
	for (int j = 0; j < ne; j++) {
		struct dirent *e = es[j];
		if (e->d_name[0] == '.' || strchr(e->d_name, ':'))
			continue;
		snprintf(m, sizeof m, "%s/%s", cs, e->d_name);
		if (!one_level(m, sizeof m))
			continue;
		snprintf(g, sizeof g, "/%.*s", (int)strcspn(e->d_name, "-"), e->d_name);
		bool taken = false;
		for (int i = 0; i < nplaces; i++)
			taken |= !strcmp(places[i].guest, g);
		if (taken)
			snprintf(g, sizeof g, "/%s", e->d_name);
		add_place(g, m, false, true);
	}
	for (int j = 0; j < ne; j++)
		free(es[j]);
	free(es);
}

/* The apps that show a folder in iCloud Drive, as the Finder has them: an
   app's Info.plist lists its iCloud containers (NSUbiquitousContainers);
   those it makes public (NSUbiquitousContainerIsDocumentScopePublic) are
   shown, by the app's name. Others (games' saves...) are private. */
#define MAXPUB 96
static struct pub {
	char dir[NAME_MAX + 1];		/* the container's folder: com~apple~Pages */
	char alt[NAME_MAX + 1];		/* or, for an id with a team prefix, without it */
	char name[NAME_MAX + 1];	/* the app's name: Pages */
} pubs[MAXPUB];
static int npubs;

static bool cfstr(CFTypeRef v, char *out, size_t n)
{
	return v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, out, (CFIndex)n, kCFStringEncodingUTF8);
}

static void app_containers(const char *app, const char *plist)
{
	FILE *f = fopen(plist, "rb");
	if (!f)
		return;
	static uint8_t b[1 << 20];
	size_t l = fread(b, 1, sizeof b, f);
	fclose(f);
	CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, b, (CFIndex)l, kCFAllocatorNull);
	CFPropertyListRef pl = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
	if (data)
		CFRelease(data);
	if (!pl)
		return;
	CFTypeRef cs = CFGetTypeID(pl) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(pl, CFSTR("NSUbiquitousContainers")) : NULL;
	if (cs && CFGetTypeID(cs) == CFDictionaryGetTypeID()) {
		char name[NAME_MAX + 1];
		if (!cfstr(CFDictionaryGetValue(pl, CFSTR("CFBundleDisplayName")), name, sizeof name) &&
		    !cfstr(CFDictionaryGetValue(pl, CFSTR("CFBundleName")), name, sizeof name)) {
			const char *a = strrchr(app, '/');
			snprintf(name, sizeof name, "%.*s", (int)strcspn(a ? a + 1 : app, "."), a ? a + 1 : app);
		}
		CFIndex k = CFDictionaryGetCount(cs);
		const void **keys = calloc((size_t)k, sizeof *keys), **vals = calloc((size_t)k, sizeof *vals);
		CFDictionaryGetKeysAndValues(cs, keys, vals);
		for (CFIndex i = 0; i < k && npubs < MAXPUB; i++) {
			CFTypeRef pub = CFGetTypeID(vals[i]) == CFDictionaryGetTypeID() ?
				CFDictionaryGetValue(vals[i], CFSTR("NSUbiquitousContainerIsDocumentScopePublic")) : NULL;
			char id[NAME_MAX + 1], cname[NAME_MAX + 1];
			if (!pub || CFGetTypeID(pub) != CFBooleanGetTypeID() || !CFBooleanGetValue(pub) || !cfstr(keys[i], id, sizeof id))
				continue;
			/* the folder is the id with '~' for '.'; an id with a
			   developer's team prefix (F3LWYJ7GM7.com.apple.mobilegarageband)
			   is looked for with it, then without */
			for (char *c = id; *c; c++)
				if (*c == '.')
					*c = '~';
			const char *alt = "";
			if (strlen(id) > 11 && id[10] == '~' && strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == 10)
				alt = id + 11;
			/* its name: the one the app gives it (GarageBand for iOS), or the app's */
			if (!cfstr(CFDictionaryGetValue(vals[i], CFSTR("NSUbiquitousContainerName")), cname, sizeof cname))
				snprintf(cname, sizeof cname, "%s", name);
			snprintf(pubs[npubs].dir, sizeof pubs[npubs].dir, "%s", id);
			snprintf(pubs[npubs].alt, sizeof pubs[npubs].alt, "%s", alt);
			snprintf(pubs[npubs].name, sizeof pubs[npubs].name, "%s", cname);
			npubs++;
		}
		free(keys);
		free(vals);
	}
	CFRelease(pl);
}

/* the apps in folder d (and an iOS app's wrapped one) */
static void apps_in(const char *d)
{
	DIR *dd = opendir(d);
	struct dirent *e;
	char a[MAXPATHLEN], p[MAXPATHLEN];
	while (dd && (e = readdir(dd))) {
		size_t l = strlen(e->d_name);
		if (l < 5 || strcmp(e->d_name + l - 4, ".app"))
			continue;
		snprintf(a, sizeof a, "%s/%s", d, e->d_name);
		snprintf(p, sizeof p, "%s/Contents/Info.plist", a);
		if (!access(p, R_OK)) {
			app_containers(a, p);
			continue;
		}
		snprintf(p, sizeof p, "%s/Wrapper", a);
		DIR *w = opendir(p);
		struct dirent *we;
		while (w && (we = readdir(w)))
			if (strstr(we->d_name, ".app")) {
				char q[MAXPATHLEN];
				snprintf(q, sizeof q, "%s/%s/Info.plist", p, we->d_name);
				app_containers(a, q);
			}
		if (w)
			closedir(w);
	}
	if (dd)
		closedir(dd);
}

/* each public app folder in iCloud with something in it (~/Library/Mobile Documents/com~apple~
   Pages/Documents) as /iCloud/Pages; before /iCloud itself, as the first
   place that matches is used */
static void icloud_places(const char *home, const char *md)
{
	static const char *const dirs[] = { "/Applications", "/Applications/Utilities", "/System/Applications",
					     "/System/Applications/Utilities" };
	for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++)
		apps_in(dirs[i]);
	char m[MAXPATHLEN], g[NAME_MAX + 2];
	snprintf(m, sizeof m, "%s/Applications", home);
	apps_in(m);
	for (int i = 0; i < npubs && nicloud_apps < MAXAPPS; i++) {
		if (strchr(pubs[i].name, ':') || strchr(pubs[i].name, '/'))
			continue;
		snprintf(m, sizeof m, "%s/%s/Documents", md, pubs[i].dir);
		struct stat st;
		if (stat(m, &st) && pubs[i].alt[0])
			snprintf(m, sizeof m, "%s/%s/Documents", md, pubs[i].alt);
		char m2[MAXPATHLEN];
		snprintf(m2, sizeof m2, "%s", m);
		if (stat(m, &st)) {
			rw_log("protect: iCloud: %s (%s) has no folder", pubs[i].name, pubs[i].dir);
			continue;
		}
		if (!one_level(m2, sizeof m2)) {
			rw_log("protect: iCloud: %s is empty, not listed", pubs[i].name);
			continue;	/* nothing in it: the Finder doesn't show it */
		}
		snprintf(g, sizeof g, "/iCloud/%s", pubs[i].name);
		int before = nplaces;
		add_place(g, m, false, false);
		if (nplaces > before) {
			icloud_apps[nicloud_apps++] = places[nplaces - 1].guest + 8;
			rw_log("protect: iCloud: %s listed (%s)", pubs[i].name, m);
		}
	}
}

/* /'s names left from an earlier start in this folder (Restart keeps the
   process): the empty ones go, made again below if they're still wanted */
static void tidy_root(void)
{
	DIR *dd = opendir(root);
	struct dirent *e;
	char d[MAXPATHLEN];
	while (dd && (e = readdir(dd)))
		if (e->d_name[0] != '.' && strcmp(e->d_name, "riscos")) {
			snprintf(d, sizeof d, "%s/%s", root, e->d_name);
			rmdir(d);
		}
	if (dd)
		closedir(dd);
}

void root_init(const char *top, const char *riscos)
{
	hidden_init(top);
	const char *hd4 = rw_getenv("RUNWAY_ROOT_HD4"), *opt = rw_getenv("RUNWAY_ROOT_OPT"),
		   *tmp = rw_getenv("RUNWAY_ROOT_TMP"), *pr = rw_getenv("RUNWAY_PROTECT"), *home = getenv("HOME");
	if (!hd4 || !*hd4 || !opt || !*opt || !tmp || !*tmp || !home || !*home || (pr && !strcmp(pr, "off")))
		return;
	snprintf(root, sizeof root, "%s", top);
	real(root, sizeof root);
	snprintf(riscos_dir, sizeof riscos_dir, "%s", riscos);
	real(riscos_dir, sizeof riscos_dir);
	mkdir(tmp, 0700);
	empty_tree(tmp);
	/* the Mac's useful folders, listed in / (the home folder first: the
	   longest match finds a place's Mac path, and the first of equals) */
	char g[NAME_MAX + 2], d[MAXPATHLEN];
	tidy_root();
	snprintf(g, sizeof g, "/Home");
	add_place(g, home, false, true);
	/* RISC OS's own (the boot needs them): before any of the Mac's */
	add_place("/riscos/HardDisc4", hd4, false, false);
	add_place("/opt/riscos", opt, true, false);
	add_place("/tmp", tmp, false, false);
	add_place("/riscos/Mac", home, false, false);
	add_place("/Shared", "/Users/Shared", false, true);
	add_place("/Applications", "/Applications", true, true);
	snprintf(d, sizeof d, "%s/Library/Mobile Documents", home);
	icloud_places(home, d);
	snprintf(d, sizeof d, "%s/Library/Mobile Documents/com~apple~CloudDocs", home);
	add_place("/iCloud", d, false, true);
	for (int i = 0; i < nplaces; i++)
		if (!strcmp(places[i].guest, "/iCloud"))
			snprintf(icloud_mac, sizeof icloud_mac, "%s", places[i].mac);
	cloud_places(home);
	/* what the guest's own programs use (as on Linux): there, but left out
	   of /'s listing (root_hides_in) */
	static const char *const tops[] = { "opt", "etc", "tmp", "dev", "proc", "run" };
	for (size_t i = 0; i < sizeof tops / sizeof *tops; i++) {
		snprintf(d, sizeof d, "%s/%s", root, tops[i]);
		mkdir(d, 0755);
		chflags(d, UF_HIDDEN);
	}
	/* /riscos too: RISC OS on Linux's folder, whose useful parts (HardDisc4,
	   the discs) are on the icon bar and the rest RoMac's plumbing (host,
	   cmd, mediactl...); its paths all still work */
	chflags(riscos_dir, UF_HIDDEN);
	snprintf(d, sizeof d, "%s/opt/riscos", root);
	mkdir(d, 0755);
	for (size_t i = 0; i < sizeof devs / sizeof *devs; i++) {
		snprintf(d, sizeof d, "%s/dev/%s", root, devs[i]);
		close(open(d, O_CREAT | O_WRONLY, 0644));
	}
	/* /dev/bus/usb, for the game controllers (usbfs.c makes it) */
	snprintf(d, sizeof d, "%s/dev/bus/usb", root);
	usbfs_dir(d);
	static const char *const etc[] = { "resolv.conf", "hosts" };
	for (size_t i = 0; i < sizeof etc / sizeof *etc; i++) {
		char from[64];
		snprintf(from, sizeof from, "/etc/%s", etc[i]);
		snprintf(d, sizeof d, "%s/etc/%s", root, etc[i]);
		copy_file(from, d);
	}
	static const char *const rs[] = { "HardDisc4", "drops" };
	for (size_t i = 0; i < sizeof rs / sizeof *rs; i++) {
		snprintf(d, sizeof d, "%s/%s", riscos_dir, rs[i]);
		mkdir(d, 0755);
	}
	on = true;
	if (chdir(riscos_dir))	/* where RISC OS on Linux starts it */
		rw_log("protect: can't go to %s", riscos_dir);
	rw_log("protect: RISC OS sees its own tree (IXFS:$.riscos.HardDisc4; IXFS:$.Home for %s; %d places)", home, nplaces);
}

/* an absolute guest path with '.', '..' and doubled '/' worked out by name
   ('..' stops at /), in place */
static void tidy_path(char *p)
{
	char out[PATH_MAX * 2];
	size_t o = 0;
	const char *s = p;
	while (*s) {
		while (*s == '/')
			s++;
		if (!*s)
			break;
		size_t l = strcspn(s, "/");
		if (l == 1 && s[0] == '.') {
		} else if (l == 2 && s[0] == '.' && s[1] == '.') {
			while (o > 0 && out[o - 1] != '/')
				o--;
			if (o > 0)
				o--;
		} else if (o + l + 2 < sizeof out) {
			out[o++] = '/';
			memcpy(out + o, s, l);
			o += l;
		}
		s += l;
	}
	if (!o)
		out[o++] = '/';
	out[o] = 0;
	strcpy(p, out);
}

/* paths Runway serves itself, left as they are */
static bool runway_own(const char *g)
{
	const char *r;
	return ((r = under(g, "/proc")) && *r) || under(g, "/sys") || !strcmp(g, "/run/riscos-sound");
}

/* g: an absolute guest path. The Mac's path for it in out (n bytes), and
   whether it's read only; false if it isn't in the tree. */
bool root_map(const char *g0, char *out, size_t n, bool *ro)
{
	char g[PATH_MAX * 2];
	snprintf(g, sizeof g, "%s", g0);
	tidy_path(g);
	*ro = false;
	const char *rest;
	if (runway_own(g)) {
		snprintf(out, n, "%s", g);
		return true;
	}
	for (int i = 0; i < nplaces; i++)
		if ((rest = under(g, places[i].guest))) {
			*ro = places[i].ro;
			return snprintf(out, n, "%s%s", places[i].mac, rest) < (int)n;
		}
	if ((rest = under(g, "/riscos/drops")) && *rest) {
		char *end;
		long k = strtol(rest + 1, &end, 10);
		if (end != rest + 1 && *end == '/') {
			const char *nm = end + 1;
			size_t l = strcspn(nm, "/");
			bool ok = false;
			pthread_mutex_lock(&grant_lock);
			if (k >= 0 && k < ngrants && strlen(grants[k].name) == l && !strncmp(grants[k].name, nm, l))
				ok = snprintf(out, n, "%s%s", grants[k].mac, nm + l) < (int)n;
			pthread_mutex_unlock(&grant_lock);
			return ok;
		}
	}
	if (under(g, "/riscos")) {
		snprintf(out, n, "%s", g);
		media_path(out, n);	/* the volumes, and Runway's folder */
		/* the names in /riscos, /riscos/media and /riscos/drops are
		   Runway's, in its own folder (removed at quit): read only, so
		   nothing can be made or moved there and lost */
		char par[PATH_MAX * 2];
		snprintf(par, sizeof par, "%s", g);
		char *sl = strrchr(par, '/');
		*sl = 0;
		bool vol = !strcmp(par, "/riscos/media") && !strstr(out, "/riscos/media/");
		if (!vol && (!strcmp(g, "/riscos") || !strcmp(par, "/riscos") ||
			     !strcmp(par, "/riscos/media") || !strcmp(par, "/riscos/drops")))
			*ro = true;
		return true;
	}
	if ((rest = under(g, "/dev")) && *rest) {
		/* game controllers: usbfs.c's nodes, /dev/bus/usb/BBB/DDD, are
		   files in Runway's folder; only the nodes can be written */
		if (under(g, "/dev/bus")) {
			const char *u = under(g, "/dev/bus/usb");
			*ro = !(u && u[0] == '/' && strchr(u + 1, '/') && !strchr(strchr(u + 1, '/') + 1, '/'));
			return snprintf(out, n, "%s%s", root, g) < (int)n;
		}
		for (size_t i = 0; i < sizeof devs / sizeof *devs; i++)
			if (!strcmp(rest + 1, devs[i]))
				return snprintf(out, n, "/dev/%s", devs[i]) < (int)n;
		return false;
	}
	/* the rest of / (opt, etc, dev, proc, run, and names that aren't
	   there): Runway's folder, read only, as Linux's root is to the user
	   RISC OS runs as */
	*ro = true;
	return snprintf(out, n, "%s%s", root, strcmp(g, "/") ? g : "") < (int)n;
}

/* m: a Mac path. Its place in the tree in out (n bytes); false if it has
   none. */
bool root_guest(const char *m0, char *out, size_t n)
{
	char m[PATH_MAX];
	snprintf(m, sizeof m, "%s", m0);
	const char *rest;
	if (!strncmp(m, "/dev/", 5)) {
		for (size_t i = 0; i < sizeof devs / sizeof *devs; i++)
			if (!strcmp(m + 5, devs[i]))
				return snprintf(out, n, "%s", m) < (int)n;
	}
	/* the longest match: hd4 and tmp are inside the home folder */
	size_t best = 0;
	char res[PATH_MAX * 2] = "";
	for (int i = 0; i < nplaces; i++)
		if ((rest = under(m, places[i].mac)) && strlen(places[i].mac) > best) {
			best = strlen(places[i].mac);
			snprintf(res, sizeof res, "%s%s", places[i].guest, rest);
		}
	char mg[PATH_MAX * 2];
	size_t ml = media_guest(m, mg, sizeof mg);
	if (ml > best) {
		best = ml;
		snprintf(res, sizeof res, "%s", mg);
	}
	pthread_mutex_lock(&grant_lock);
	for (int i = 0; i < ngrants; i++)
		if ((rest = under(m, grants[i].mac)) && strlen(grants[i].mac) > best) {
			best = strlen(grants[i].mac);
			snprintf(res, sizeof res, "/riscos/drops/%d/%s%s", i, grants[i].name, rest);
		}
	pthread_mutex_unlock(&grant_lock);
	if (!best && (rest = under(m, root))) {
		best = 1;
		snprintf(res, sizeof res, "%s", *rest ? rest : "/");
	}
	if (!best)
		return false;
	return snprintf(out, n, "%s", res) < (int)n;
}

/* A Mac file or folder given to RISC OS (a drop): its place in the tree,
   made for it under /riscos/drops if it has none */
bool root_grant(const char *m0, char *out, size_t n)
{
	char m[MAXPATHLEN];
	snprintf(m, sizeof m, "%s", m0);
	real(m, sizeof m);
	if (!on) {
		snprintf(out, n, "%s", m0);
		return true;
	}
	if (root_guest(m, out, n))
		return true;
	const char *nm = strrchr(m, '/');
	if (!nm || !nm[1])
		return false;
	nm++;
	pthread_mutex_lock(&grant_lock);
	int k = -1;
	for (int i = 0; i < ngrants; i++)
		if (!strcmp(grants[i].mac, m))
			k = i;
	if (k < 0 && ngrants < NGRANTS) {
		k = ngrants++;
		grants[k].mac = strdup(m);
		grants[k].name = strdup(nm);
		char d[MAXPATHLEN];
		snprintf(d, sizeof d, "%s/drops/%d", riscos_dir, k);
		mkdir(d, 0755);
		/* its name in the folder too, an empty stand-in (root_map
		   gives the real one): IXFS finds "Song" by looking through
		   the folder for "Song,af1" */
		size_t l = strlen(d);
		snprintf(d + l, sizeof d - l, "/%s", nm);
		struct stat st;
		if (!stat(m, &st) && S_ISDIR(st.st_mode))
			mkdir(d, 0755);
		else
			close(open(d, O_CREAT | O_WRONLY, 0644));
	}
	pthread_mutex_unlock(&grant_lock);
	if (k < 0)
		return false;
	return snprintf(out, n, "/riscos/drops/%d/%s", k, nm) < (int)n;
}

/* the guest's environment: HOME is the home folder's place and TMPDIR /tmp; the
   Mac's own folders (PWD and the like) go */
char **root_env(char **env)
{
	if (!on)
		return env;
	size_t k = 0;
	while (env[k])
		k++;
	char **e = calloc(k + 3, sizeof *e);
	size_t o = 0;
	for (size_t i = 0; i < k; i++)
		if (strncmp(env[i], "HOME=", 5) && strncmp(env[i], "TMPDIR=", 7) && strncmp(env[i], "PWD=", 4) &&
		    strncmp(env[i], "OLDPWD=", 7))
			e[o++] = env[i];
	static char h[NAME_MAX + 8];
	snprintf(h, sizeof h, "HOME=%s", places[0].guest);
	e[o++] = h;
	e[o++] = "TMPDIR=/tmp";
	return e;
}

/* the guest's arguments: Mac files named on Runway's command line (the
   image, --nvram's file) by their places in the tree */
char **root_args(int n, char **v)
{
	if (!on)
		return v;
	char **o = calloc((size_t)n + 1, sizeof *o);
	for (int i = 0; i < n; i++) {
		char g[MAXPATHLEN];
		struct stat st;
		o[i] = v[i][0] == '/' && !stat(v[i], &st) && root_grant(v[i], g, sizeof g) ? strdup(g) : v[i];
	}
	return o;
}
