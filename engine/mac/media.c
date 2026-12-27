/*
 * media.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The Mac's discs (USB sticks, SD cards, disc images, network shares) for
 * RISC OS's icon bar (macOS).
 *
 * RISC OS on Linux's rol-usbd mounts USB discs and SD cards in
 * /riscos/media/NAME and lists their names, one a line, in
 * /riscos/mediactl/discs. HardDisc4's !DiscIcon reads the list every second
 * and puts an icon on the icon bar for each disc (IXFS:$.riscos.media.NAME).
 * To eject one it makes the file /riscos/mediactl/eject-NAME; the disc then
 * leaves the list, or, if a file on it is still open, rol-usbd makes
 * /riscos/mediactl/busy-NAME, which !DiscIcon reports. Free asks statfs64 of
 * /riscos/media/NAME.
 *
 * Here the guest's /riscos is a folder of Runway's own ($TMPDIR/Runway-PID:
 * mediactl and, for listings, an empty folder in media for each disc), but
 * /riscos/media/NAME/... is the Mac volume itself (/Volumes/Its Name/...).
 * The discs are the volumes mounted under /Volumes that the Finder shows,
 * each named for RISC OS from its own name (characters RISC OS can't have in
 * a name become _). Eject is diskutil's. A thread looks every second.
 *
 * RUNWAY_NO_MEDIA=1 leaves /riscos as the Mac has it (nothing there).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "runway.h"
#include "discs.h"

#include <CoreFoundation/CoreFoundation.h>
#include <DiskArbitration/DiskArbitration.h>
#include <dispatch/dispatch.h>
#include <Security/Authorization.h>
#include <Security/AuthorizationTags.h>

extern char **environ;

extern char **environ;

#define MAXV 12			/* !DiscIcon has room for 12 */
#define MAXALL 32		/* known: on the icon bar or hidden */

struct vol {
	char name[32];		/* RISC OS's name for it */
	char mnt[MAXPATHLEN];	/* where macOS mounted it */
	dev_t dev;		/* its files' st_dev */
	bool present;
	char key[200];		/* what it's remembered by (discs.h) */
	char kind[12];		/* hard, removable, cd, image, network */
	bool hidden;		/* hidden by the user: no icon */
};
static struct vol vols[MAXALL];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char top_dir[MAXPATHLEN];	/* $TMPDIR/RoMac-PID: the guest's / when protected (mac/root.c) */
static char base[MAXPATHLEN];	/* the guest's /riscos: top_dir/riscos */
static char real_base[MAXPATHLEN];	/* as F_GETPATH gives it (/private/var/...) */
static bool on;

/* /riscos/... as the host path; p is rewritten in place (n bytes) */
void media_path(char *p, size_t n)
{
	if (!on || strncmp(p, "/riscos", 7) || (p[7] && p[7] != '/'))
		return;
	const char *rest = p + 7;
	char out[MAXPATHLEN + 1024];
	out[0] = 0;
	if (!strncmp(rest, "/media/", 7) && rest[7]) {
		const char *nm = rest + 7;
		size_t l = strcspn(nm, "/");
		pthread_mutex_lock(&lock);
		for (int i = 0; i < MAXALL; i++)
			if (vols[i].present && strlen(vols[i].name) == l && !strncasecmp(vols[i].name, nm, l)) {
				snprintf(out, sizeof out, "%s%s", vols[i].mnt, nm + l);
				break;
			}
		pthread_mutex_unlock(&lock);
	}
	if (!out[0])
		snprintf(out, sizeof out, "%s%s", base, rest);
	if (strlen(out) < n)
		strcpy(p, out);
}

/* A path relative to a directory (IXFS looks names up one at a time, from
   "/"): "riscos" in "/", or a name in Runway's /riscos folder, becomes the
   absolute guest path, translated. Gives the descriptor to use with p. */
int media_at(int dirfd, char *p, size_t n)
{
	if (!on || dirfd < 0 || p[0] == '/' || !p[0])
		return dirfd;
	char d[MAXPATHLEN], g[MAXPATHLEN + 1024];
	if (fcntl(dirfd, F_GETPATH, d) < 0)
		return dirfd;
	size_t bl = strlen(real_base);
	if (!strcmp(d, "/")) {
		if (strncmp(p, "riscos", 6) || (p[6] && p[6] != '/'))
			return dirfd;
		snprintf(g, sizeof g, "/%s", p);
	} else if (!strncmp(d, real_base, bl) && (!d[bl] || d[bl] == '/'))
		snprintf(g, sizeof g, "/riscos%s/%s", d + bl, p);
	else
		return dirfd;
	media_path(g, sizeof g);
	if (strlen(g) < n)
		strcpy(p, g);
	return dirfd;
}

/* A file on one of the discs: not executable to RISC OS, as rol-usbd mounts
   them (fmask 0133). IXFS shows an executable file with no RISC OS type as
   "UNIX Ex"; without the bit it types the file from its extension (MimeMap:
   /zip is a Zip archive). FAT, exFAT and network shares all say every file
   is executable on a Mac. */
bool media_noexec(dev_t dev)
{
	if (!on)
		return false;
	for (int i = 0; i < MAXALL; i++)
		if (vols[i].present && vols[i].dev == dev)
			return true;
	return false;
}

/* a volume's name as RISC OS can have it: letters, digits, - and _ */
static void riscos_name(const char *from, char *to, size_t n)
{
	size_t k = 0;
	for (const unsigned char *s = (const unsigned char *)from; *s && k + 1 < n && k < 24; s++) {
		char c = (char)*s;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
		if (*s >= 0x80) {
			/* a UTF-8 character: one _ for all its bytes */
			while ((s[1] & 0xC0) == 0x80)
				s++;
			ok = false;
		}
		if (!ok) {
			if (k > 0 && to[k - 1] == '_')
				continue;
			c = '_';
		}
		to[k++] = c;
	}
	while (k > 0 && to[k - 1] == '_')
		k--;
	to[k] = 0;
	if (!k)
		snprintf(to, n, "Disc");
}

static bool name_used(const char *nm)
{
	for (int i = 0; i < MAXALL; i++)
		if (vols[i].present && !strcasecmp(vols[i].name, nm))
			return true;
	return false;
}

/* the list !DiscIcon reads (those not hidden, up to 12), and all of them
   with their state, for RISC OS's own use (discs.h) */
static void write_list(void)
{
	char p[MAXPATHLEN], tmp[MAXPATHLEN];
	snprintf(p, sizeof p, "%s/mediactl/discs", base);
	snprintf(tmp, sizeof tmp, "%s/mediactl/.discs", base);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	for (int i = 0, k = 0; i < MAXALL && k < MAXV; i++)
		if (vols[i].present && !vols[i].hidden) {
			fprintf(f, "%s\n", vols[i].name);
			k++;
		}
	fclose(f);
	rename(tmp, p);
	snprintf(p, sizeof p, "%s/mediactl/all", base);
	snprintf(tmp, sizeof tmp, "%s/mediactl/.all", base);
	if (!(f = fopen(tmp, "w")))
		return;
	for (int i = 0; i < MAXALL; i++)
		if (vols[i].present)
			fprintf(f, "%s\t%s\t%s\t%s\n", vols[i].name, vols[i].hidden ? "hidden" : "shown", vols[i].kind,
				strrchr(vols[i].mnt, '/') + 1);
	fclose(f);
	rename(tmp, p);
}

/* ---- discs the user has hidden (discs.h) ----

   Kept in RoMac's settings (HiddenDrives: the keys of the discs hidden;
   KnownDrives: those seen, for Hide New Drives; HideNewDrives), RoMac's own
   (com.davidsharp.romac); RUNWAY_SETTINGS_DOMAIN names another, for tests */
#define MAXHID 64
static char hid[MAXHID][200];
static int nhid;
static char known[MAXHID][200];
static int nknown;
static bool hide_new;
static DASessionRef da;
static bool cf_bool(CFDictionaryRef d, CFStringRef k);

static CFStringRef app_domain(void)
{
	static CFStringRef d;
	if (!d) {
		const char *e = rw_getenv("RUNWAY_SETTINGS_DOMAIN");
		d = e && *e ? CFStringCreateWithCString(NULL, e, kCFStringEncodingUTF8) : kCFPreferencesCurrentApplication;
	}
	return d;
}

static void prefs_read(const char *key, char (*list)[200], int *n)
{
	*n = 0;
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFPropertyListRef v = CFPreferencesCopyAppValue(k, app_domain());
	CFRelease(k);
	if (!v)
		return;
	if (CFGetTypeID(v) == CFArrayGetTypeID())
		for (CFIndex i = 0; i < CFArrayGetCount(v) && *n < MAXHID; i++) {
			CFStringRef e = CFArrayGetValueAtIndex(v, i);
			if (CFGetTypeID(e) == CFStringGetTypeID() &&
			    CFStringGetCString(e, list[*n], sizeof list[*n], kCFStringEncodingUTF8))
				(*n)++;
		}
	CFRelease(v);
}

static void prefs_write(const char *key, char (*list)[200], int n)
{
	CFMutableArrayRef a = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);
	for (int i = 0; i < n; i++) {
		CFStringRef e = CFStringCreateWithCString(NULL, list[i], kCFStringEncodingUTF8);
		if (e) {
			CFArrayAppendValue(a, e);
			CFRelease(e);
		}
	}
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFPreferencesSetAppValue(k, a, app_domain());
	CFPreferencesAppSynchronize(app_domain());
	CFRelease(k);
	CFRelease(a);
}

static int key_at(char (*list)[200], int n, const char *key)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(list[i], key))
			return i;
	return -1;
}

/* key added to (or taken from) a list kept in the settings; the oldest
   goes when it's full */
static void key_set(const char *pref, char (*list)[200], int *n, const char *key, bool in)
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
	prefs_write(pref, list, *n);
}

/* what volume mp (mounted from from, with statfs's flags) is remembered by,
   and its kind: a network share by its address (without a user name), a
   disc by its volume UUID, else by its name */
static void vol_key(const char *mp, const char *from, uint32_t flags, char *key, size_t kn, char *kind, size_t kdn)
{
	snprintf(key, kn, "name:%s", mp + 9);
	snprintf(kind, kdn, "removable");
	if (!(flags & MNT_LOCAL)) {
		snprintf(kind, kdn, "network");
		const char *at = strchr(from, '@');
		if (!strncmp(from, "//", 2) && at)
			snprintf(key, kn, "net://%s", at + 1);
		else
			snprintf(key, kn, "net:%s", from);
		return;
	}
	if (!da || strncmp(from, "/dev/", 5))
		return;
	DADiskRef dk = DADiskCreateFromBSDName(NULL, da, from + 5);
	CFDictionaryRef d = dk ? DADiskCopyDescription(dk) : NULL;
	if (d) {
		CFUUIDRef u = CFDictionaryGetValue(d, kDADiskDescriptionVolumeUUIDKey);
		if (u && CFGetTypeID(u) == CFUUIDGetTypeID()) {
			CFStringRef us = CFUUIDCreateString(NULL, u);
			char b[64];
			if (us && CFStringGetCString(us, b, sizeof b, kCFStringEncodingUTF8))
				snprintf(key, kn, "uuid:%s", b);
			if (us)
				CFRelease(us);
		}
		char mk[64] = "", model[64] = "";
		CFStringRef k = CFDictionaryGetValue(d, kDADiskDescriptionMediaKindKey);
		if (k)
			CFStringGetCString(k, mk, sizeof mk, kCFStringEncodingUTF8);
		CFStringRef m = CFDictionaryGetValue(d, kDADiskDescriptionDeviceModelKey);
		if (m)
			CFStringGetCString(m, model, sizeof model, kCFStringEncodingUTF8);
		if (strstr(mk, "CD") || strstr(mk, "DVD") || strstr(mk, "BD"))
			snprintf(kind, kdn, "cd");
		else if (strstr(model, "Disk Image"))
			snprintf(kind, kdn, "image");
		else if (cf_bool(d, kDADiskDescriptionDeviceInternalKey) && !cf_bool(d, kDADiskDescriptionMediaRemovableKey))
			snprintf(kind, kdn, "hard");
		CFRelease(d);
	}
	if (dk)
		CFRelease(dk);
}

/* a volume new to this run: hidden if the user hid it before, or if Hide
   New Drives is on and it has never been seen */
static bool vol_hidden(const char *key)
{
	if (key_at(hid, nhid, key) >= 0)
		return true;
	if (key_at(known, nknown, key) < 0) {
		key_set("KnownDrives", known, &nknown, key, true);
		if (hide_new) {
			key_set("HiddenDrives", hid, &nhid, key, true);
			return true;
		}
	}
	return false;
}

/* hide disc name, or show it again (lock not held) */
void media_hide(const char *name, bool hide)
{
	if (!on)
		return;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXALL; i++)
		if (vols[i].present && !strcasecmp(vols[i].name, name) && vols[i].hidden != hide) {
			vols[i].hidden = hide;
			key_set("HiddenDrives", hid, &nhid, vols[i].key, hide);
			rw_log("media: %s (%s) %s", vols[i].name, vols[i].key, hide ? "hidden" : "shown");
			write_list();
		}
	pthread_mutex_unlock(&lock);
}

bool media_hide_new(int set)
{
	if (set >= 0 && (set != 0) != hide_new) {
		hide_new = set != 0;
		CFPreferencesSetAppValue(CFSTR("HideNewDrives"), hide_new ? kCFBooleanTrue : kCFBooleanFalse,
					 app_domain());
		CFPreferencesAppSynchronize(app_domain());
	}
	return hide_new;
}

int media_discs(struct media_disc *d, int max)
{
	int n = 0;
	if (!on)
		return 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXALL && n < max; i++)
		if (vols[i].present) {
			memset(&d[n], 0, sizeof d[n]);
			snprintf(d[n].name, sizeof d[n].name, "%s", vols[i].name);
			snprintf(d[n].label, sizeof d[n].label, "%s", strrchr(vols[i].mnt, '/') + 1);
			snprintf(d[n].kind, sizeof d[n].kind, "%s", vols[i].kind);
			d[n].hidden = vols[i].hidden;
			n++;
		}
	pthread_mutex_unlock(&lock);
	return n;
}

/* RoMac's Show Network Shares setting: shares (SMB, AFP, NFS, WebDAV: no
   MNT_LOCAL) on the icon bar too, or only the Mac's own discs */
static volatile bool show_net = true;

/* the volumes now mounted; true if the list changed */
static bool look(void)
{
	struct statfs *m;
	int n = getmntinfo(&m, MNT_NOWAIT);
	bool seen[MAXALL] = { false }, changed = false;
	pthread_mutex_lock(&lock);
	for (int j = 0; j < n; j++) {
		const char *mp = m[j].f_mntonname;
		if (strncmp(mp, "/Volumes/", 9) || (m[j].f_flags & MNT_DONTBROWSE))
			continue;
		if (!show_net && !(m[j].f_flags & MNT_LOCAL))
			continue;
		int i;
		for (i = 0; i < MAXALL; i++)
			if (vols[i].present && !strcmp(vols[i].mnt, mp))
				break;
		if (i == MAXALL) {
			/* new: a free slot and a name */
			for (i = 0; i < MAXALL && vols[i].present; i++)
				;
			if (i == MAXALL)
				continue;
			char nm[32], try[32];
			riscos_name(mp + 9, nm, sizeof nm);
			snprintf(try, sizeof try, "%s", nm);
			for (int k = 2; name_used(try) && k < 100; k++)
				snprintf(try, sizeof try, "%.20s%d", nm, k);
			snprintf(vols[i].name, sizeof vols[i].name, "%s", try);
			snprintf(vols[i].mnt, sizeof vols[i].mnt, "%s", mp);
			vols[i].present = true;
			struct stat vs;
			vols[i].dev = stat(mp, &vs) == 0 ? vs.st_dev : (dev_t)-1;
			vol_key(mp, m[j].f_mntfromname, m[j].f_flags, vols[i].key, sizeof vols[i].key, vols[i].kind,
				sizeof vols[i].kind);
			vols[i].hidden = vol_hidden(vols[i].key);
			char d[MAXPATHLEN];
			snprintf(d, sizeof d, "%s/media/%s", base, vols[i].name);
			mkdir(d, 0755);
			changed = true;
			rw_log("media: %s is %s (%s, %s)%s", mp, vols[i].name, vols[i].kind, vols[i].key,
			       vols[i].hidden ? ": hidden" : "");
		}
		seen[i] = true;
	}
	for (int i = 0; i < MAXALL; i++)
		if (vols[i].present && !seen[i]) {
			char d[MAXPATHLEN];
			snprintf(d, sizeof d, "%s/media/%s", base, vols[i].name);
			rmdir(d);
			vols[i].present = false;
			changed = true;
			rw_log("media: %s gone", vols[i].name);
		}
	if (changed)
		write_list();
	pthread_mutex_unlock(&lock);
	return changed;
}

static int run(const char *verb, const char *mnt)
{
	const char *argv[] = { "/usr/sbin/diskutil", verb, mnt, NULL };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	int st = -1;
	if (posix_spawn(&pid, argv[0], &fa, NULL, (char **)argv, environ) == 0)
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
	posix_spawn_file_actions_destroy(&fa);
	return st;
}

static bool disc_eject(const char *dev);

/* RISC OS asking for discs to be ejected */
static void ejects(void)
{
	char d[MAXPATHLEN];
	snprintf(d, sizeof d, "%s/mediactl", base);
	DIR *c = opendir(d);
	struct dirent *e;
	while (c && (e = readdir(c))) {
		bool hide = !strncmp(e->d_name, "hide-", 5), show = !strncmp(e->d_name, "show-", 5);
		if (hide || show) {
			/* RISC OS hiding a disc or showing it again (discs.h) */
			char req[MAXPATHLEN], nm[64];
			snprintf(req, sizeof req, "%s/%s", d, e->d_name);
			unlink(req);
			snprintf(nm, sizeof nm, "%s", e->d_name + 5);
			nm[strcspn(nm, ",")] = 0;	/* (a RISC OS file type) */
			media_hide(nm, hide);
			continue;
		}
		if (strncmp(e->d_name, "eject-", 6))
			continue;
		char req[MAXPATHLEN], mnt[MAXPATHLEN] = "", nm[32] = "";
		snprintf(req, sizeof req, "%s/%s", d, e->d_name);
		unlink(req);
		/* a real FileCore disc RISC OS has (SCSILinux's name for it) */
		if (disc_eject(e->d_name + 6))
			continue;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < MAXALL; i++)
			if (vols[i].present && !strcasecmp(vols[i].name, e->d_name + 6)) {
				snprintf(mnt, sizeof mnt, "%s", vols[i].mnt);
				snprintf(nm, sizeof nm, "%s", vols[i].name);
			}
		pthread_mutex_unlock(&lock);
		if (!mnt[0])
			continue;
		/* a program may be just finishing with it: try for a second, as
		   rol-usbd does; an internal disc's volume can only be unmounted */
		int st = -1;
		for (int t = 0; t < 3 && st != 0; t++) {
			st = run("eject", mnt);
			if (st != 0)
				st = run("unmount", mnt);
			if (st != 0)
				usleep(300000);
		}
		if (st == 0) {
			rw_log("media: %s ejected", nm);
			look();
		} else {
			char b[MAXPATHLEN];
			snprintf(b, sizeof b, "%s/busy-%s", d, nm);
			int f = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (f >= 0)
				close(f);
			rw_log("media: %s is in use: not ejected", nm);
		}
	}
	if (c)
		closedir(c);
}

/* ---- FileCore disc images, for RISC OS's SCSIFS (through SCSILinux) ----

   rol-usbd lists the USB discs in RISC OS's own format (FileCore) in
   /riscos/mediactl/filecore, a line each: device, size in bytes, FileCore
   disc name, removable (1/0). SCSILinux asks for one on the abstract
   socket "rol-usbd-discs" ("OPEN dev") and gets "OK bytes readonly" with
   the open disc (or "ERR errno"); rol-discd does the same for internal
   discs ("filecore-internal", "rol-discd-discs"). A Mac's raw discs need
   root: here the discs are image files, those in RUNWAY_FILECORE_DIR with
   FileCore's boot block and any named *.hdf (a blank one, made with dd or
   mkfile, can be formatted by HForm), and real discs (USB sticks, SD cards)
   in RISC OS's format: an external or removable disc that macOS has
   mounted nothing of is opened (with an administrator's permission, asked
   for once through authopen, when it is the system's) and, if it has
   FileCore's boot block, given to RISC OS the same way. So is a RISC OS Pi
   card (or any disc FileCore across the whole disc whose FAT "Loader"
   partition, inside it, macOS has mounted: RISCOS.IMG and CMOS on it):
   its partitions are unmounted first, and macOS is refused while RISC OS
   has it, as RISC OS on Linux's rol-usbd gives such a disc whole. RISC OS
   asking to eject one (/riscos/mediactl/eject-DEV) releases it: off the
   list (SCSILinux lets it go), then a Pi card's partitions are mounted for
   the Mac again, or another disc is ejected; a disc released stays the
   Mac's until it is put in again. macOS has no abstract
   sockets, nor Unix seqpacket ones: the guest's seqpacket socket is one end
   of a datagram pair (mac/syscall.c), and connecting it to either name
   gives the other end to serve(), below. */

#define MAXI 8
static struct img {
	char dev[40];		/* the name SCSILinux asks for */
	char path[MAXPATHLEN];
	char fcname[12];
	long long bytes;
	bool present;
	int fd;			/* a real disc: open (else -1, and opened per request) */
	bool part;		/* a real disc's partition of RISC OS's type (&AD): the rest of
				   the disc stays the Mac's */
	bool remount;		/* a real disc whose partitions macOS had mounted (a RISC OS
				   Pi card's FAT "Loader"): given back to macOS on release */
	pid_t watcher;		/* gives them back if Runway ends first */
} imgs[MAXI] = { [0 ... MAXI - 1] = { .fd = -1 } };
static char img_dir[MAXPATHLEN];
static char img_list[4096];

/* FileCore's boot block at &C00: its checksum (from the end, adding with
   the carry) and a disc record that fits the file */
static bool filecore_check(int f, off_t size, off_t least, char *name, size_t nsz);
static bool filecore_image(int f, off_t size, char *name, size_t nsz)
{
	return filecore_check(f, size, size / 2, name, nsz);
}

/* the end (bytes) of the furthest RISC OS (&AD) partition in disc f's
   partition table (MBR), or 0 */
static off_t mbr_ad_end(int f)
{
	unsigned char b[512];
	if (pread(f, b, sizeof b, 0) != (ssize_t)sizeof b || b[510] != 0x55 || b[511] != 0xAA)
		return 0;
	off_t end = 0;
	for (int i = 0; i < 4; i++) {
		const unsigned char *e = b + 446 + 16 * i;
		uint32_t lba = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
		uint32_t n = e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24;
		if (e[4] == 0xAD && n && (off_t)(lba + (uint64_t)n) * 512 > end)
			end = (off_t)(lba + (uint64_t)n) * 512;
	}
	return end;
}

/* FileCore's boot block, with a disc at least least bytes long (most of
   the disc for an image; for a disc whose partition table has a RISC OS
   partition, to its end: a RISC OS Pi image written to a larger card
   and never grown is FileCore over the first few GB only) */
static bool filecore_check(int f, off_t size, off_t least, char *name, size_t nsz)
{
	unsigned char b[512];
	name[0] = 0;
	if (pread(f, b, sizeof b, 0xC00) != (ssize_t)sizeof b)
		return false;
	unsigned sum = 0, c = 0;
	for (int i = 510; i >= 0; i--) {
		sum += b[i] + c;
		c = sum >> 8;
		sum &= 0xFF;
	}
	if (sum != b[511])
		return false;
	const unsigned char *dr = b + 0x1C0;
	unsigned log2ss = dr[0], nzones = dr[9] | (dr[42] << 8);
	if (log2ss < 8 || log2ss > 12 || dr[5] > 16 || !nzones || dr[4] < 8 || dr[4] > 21)
		return false;
	unsigned long long ds = (unsigned long long)(dr[16] | dr[17] << 8 | dr[18] << 16 | (unsigned)dr[19] << 24) |
				(unsigned long long)(dr[36] | dr[37] << 8 | dr[38] << 16 | (unsigned)dr[39] << 24) << 32;
	if (!ds || ds > (unsigned long long)size || ds < (unsigned long long)least)
		return false;
	size_t k = 0;
	for (int i = 0; i < 10 && k + 1 < nsz; i++) {
		unsigned ch = dr[22 + i];
		if (ch < 32 || ch >= 127)
			break;
		name[k++] = (char)ch;
	}
	while (k && name[k - 1] == ' ')
		k--;
	name[k] = 0;
	return true;
}

static void look_images(void)
{
	bool seen[MAXI] = { false };
	DIR *d = img_dir[0] ? opendir(img_dir) : NULL;
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		char p[MAXPATHLEN];
		snprintf(p, sizeof p, "%s/%s", img_dir, e->d_name);
		struct stat st;
		if (stat(p, &st) || !S_ISREG(st.st_mode) || st.st_size < 0x1000)
			continue;
		size_t l = strlen(e->d_name);
		bool hdf = l > 4 && !strcasecmp(e->d_name + l - 4, ".hdf");
		int f = open(p, O_RDONLY | O_CLOEXEC);
		if (f < 0)
			continue;
		char nm[12];
		bool fc = filecore_image(f, st.st_size, nm, sizeof nm);
		close(f);
		if (!fc && !hdf)
			continue;
		int i;
		for (i = 0; i < MAXI && !(imgs[i].present && !strcmp(imgs[i].path, p)); i++)
			;
		if (i == MAXI) {
			for (i = 0; i < MAXI && (imgs[i].present || imgs[i].fd >= 0); i++)
				;
			if (i == MAXI)
				continue;
			imgs[i].present = true;
			snprintf(imgs[i].path, sizeof imgs[i].path, "%s", p);
			snprintf(imgs[i].dev, sizeof imgs[i].dev, "image%d", i + 1);
			rw_log("media: FileCore image %s is %s", e->d_name, imgs[i].dev);
		}
		snprintf(imgs[i].fcname, sizeof imgs[i].fcname, "%s", nm);
		imgs[i].bytes = st.st_size;
		seen[i] = true;
	}
	if (d)
		closedir(d);
	char list[4096] = "";
	for (int i = 0; i < MAXI; i++) {
		if (imgs[i].present && imgs[i].fd < 0 && !seen[i]) {
			imgs[i].present = false;
			rw_log("media: FileCore image %s gone", imgs[i].dev);
		}
		if (imgs[i].present) {
			char l[128];
			snprintf(l, sizeof l, "%s\t%lld\t%s\t1\n", imgs[i].dev, imgs[i].bytes, imgs[i].fcname);
			strlcat(list, l, sizeof list);
		}
	}
	if (strcmp(list, img_list)) {
		snprintf(img_list, sizeof img_list, "%s", list);
		char p[MAXPATHLEN], tmp[MAXPATHLEN];
		snprintf(p, sizeof p, "%s/mediactl/filecore", base);
		snprintf(tmp, sizeof tmp, "%s/mediactl/.filecore", base);
		FILE *f = fopen(tmp, "w");
		if (f) {
			fputs(list, f);
			fclose(f);
			rename(tmp, p);
		}
	}
}

/* ---- real discs in RISC OS's format ---- */

static DASessionRef da;
#define MAXD 16
static char considered[MAXD][16];	/* whole discs looked at (BSD names), until they go */

static bool cf_bool(CFDictionaryRef d, CFStringRef k)
{
	CFBooleanRef b = CFDictionaryGetValue(d, k);
	return b && CFGetTypeID(b) == CFBooleanGetTypeID() && CFBooleanGetValue(b);
}

/* anything of disc bsd (diskN, or its partitions diskNsM) mounted */
/* the mounted file systems, on the heap (a struct statfs is 2 KB: a table
   of them on a thread's stack overflowed it); *n of them, free() after */
static struct statfs *mounts(int *n)
{
	int k = getfsstat(NULL, 0, MNT_NOWAIT);
	struct statfs *m = k > 0 ? calloc((size_t)k + 8, sizeof *m) : NULL;
	*n = m ? getfsstat(m, (int)(((size_t)k + 8) * sizeof *m), MNT_NOWAIT) : 0;
	if (*n < 0)
		*n = 0;
	return m;
}

static bool disc_mounted(const char *bsd)
{
	int n;
	struct statfs *m = mounts(&n);
	size_t l = strlen(bsd);
	bool r = false;
	for (int i = 0; i < n && !r; i++) {
		const char *f = m[i].f_mntfromname;
		if (!strncmp(f, "/dev/", 5) && !strncmp(f + 5, bsd, l) && (f[5 + l] == 0 || f[5 + l] == 's'))
			r = true;
	}
	free(m);
	return r;
}

/* path opened read/write with an administrator's permission (asked for
   with our own words, then authopen(1) opens it and passes it back) */
static AuthorizationRef authref;
static int auth_open(const char *path, const char *prompt_text)
{
	if (!authref && AuthorizationCreate(NULL, kAuthorizationEmptyEnvironment, kAuthorizationFlagDefaults, &authref))
		return -1;
	char right[MAXPATHLEN + 32], prompt[512];
	snprintf(right, sizeof right, "sys.openfile.readwrite.%s", path);
	snprintf(prompt, sizeof prompt, "%s", prompt_text);
	AuthorizationItem it = { right, 0, NULL, 0 };
	AuthorizationRights rs = { 1, &it };
	AuthorizationItem ei = { kAuthorizationEnvironmentPrompt, strlen(prompt), prompt, 0 };
	AuthorizationEnvironment env = { 1, &ei };
	if (AuthorizationCopyRights(authref, &rs, &env,
				    kAuthorizationFlagInteractionAllowed | kAuthorizationFlagExtendRights |
				    kAuthorizationFlagPreAuthorize, NULL) != errAuthorizationSuccess)
		return -1;
	AuthorizationExternalForm ext;
	if (AuthorizationMakeExternalForm(authref, &ext) != errAuthorizationSuccess)
		return -1;
	int sv[2], in[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
		return -1;
	if (pipe(in)) {
		close(sv[0]), close(sv[1]);
		return -1;
	}
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, in[0], 0);
	posix_spawn_file_actions_adddup2(&fa, sv[1], 1);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);	/* nothing else of ours */
	char *argv[] = { "authopen", "-stdoutpipe", "-extauth", "-o", "2", (char *)path, NULL };
	pid_t pid;
	int e = posix_spawn(&pid, "/usr/libexec/authopen", &fa, &at, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(in[0]);
	close(sv[1]);
	int fd = -1;
	if (!e) {
		ssize_t w = write(in[1], &ext, sizeof ext);
		(void)w;
		close(in[1]);
		char b[16];
		union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } ctl;
		struct iovec iov = { b, sizeof b };
		struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf, .msg_controllen = sizeof ctl.buf };
		if (recvmsg(sv[0], &m, 0) >= 0) {
			struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
			if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
				memcpy(&fd, CMSG_DATA(cm), sizeof fd);
		}
		int st;
		waitpid(pid, &st, 0);
	} else
		close(in[1]);
	close(sv[0]);
	if (fd >= 0)
		fcntl(fd, F_SETFD, FD_CLOEXEC);
	return fd;
}

/* a mounted volume of disc bsd is a RISC OS Pi card's FAT "Loader": the
   Pi's RISC OS and its CMOS settings on it (FAT: any case) */
static bool pi_loader(const char *bsd)
{
	int n;
	struct statfs *m = mounts(&n);
	size_t l = strlen(bsd);
	bool r = false;
	for (int i = 0; i < n && !r; i++) {
		const char *f = m[i].f_mntfromname;
		if (strncmp(f, "/dev/", 5) || strncmp(f + 5, bsd, l) || f[5 + l] != 's')
			continue;
		char a[MAXPATHLEN], b[MAXPATHLEN];
		snprintf(a, sizeof a, "%s/RISCOS.IMG", m[i].f_mntonname);
		snprintf(b, sizeof b, "%s/CMOS", m[i].f_mntonname);
		r = !access(a, F_OK) && !access(b, F_OK);
	}
	free(m);
	return r;
}

/* macOS mounting anything of a disc RISC OS has: refused */
static DASessionRef da_q;
static DADissenterRef approve_mount(DADiskRef disk, void *ctx)
{
	(void)ctx;
	const char *b = DADiskGetBSDName(disk);
	if (!b)
		return NULL;
	bool ours = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXI; i++) {
		size_t l = strlen(imgs[i].dev);
		if (imgs[i].fd >= 0 && l && !strncmp(b, imgs[i].dev, l) && (b[l] == 0 || b[l] == 's'))
			ours = true;
	}
	pthread_mutex_unlock(&lock);
	return ours ? DADissenterCreate(NULL, kDAReturnExclusiveAccess, CFSTR("RISC OS is using this disc")) : NULL;
}

/* a process that mounts disc bsd's partitions for the Mac again when
   Runway ends, however it ends */
static pid_t remount_watcher(const char *bsd)
{
	char sc[256];
	snprintf(sc, sizeof sc,
		 "while /bin/kill -0 %d 2>/dev/null; do sleep 1; done; exec /usr/sbin/diskutil mountDisk %s >/dev/null 2>&1",
		 (int)getpid(), bsd);
	char *argv[] = { "sh", "-c", sc, NULL };
	posix_spawnattr_t at;
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&at, 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	if (posix_spawn(&pid, "/bin/sh", &fa, &at, argv, environ))
		pid = 0;
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	return pid;
}

static void stop_watcher(pid_t w)
{
	if (w > 0) {
		kill(w, SIGTERM);
		waitpid(w, NULL, WNOHANG);
	}
}

static void take_disc(const char *dev, const char *path, int fd, long long size, const char *fcname, bool pi, bool part);
static int give_partitions(const char *bsd, const char *model);
static bool has_ad_partition(const char *bsd);

/* whole disc bsd, new: RISC OS's if it's in RISC OS's format */
static void *probe_disc(void *arg)
{
	char bsd[16];
	snprintf(bsd, sizeof bsd, "%s", (char *)arg);
	free(arg);
	DADiskRef dk = DADiskCreateFromBSDName(NULL, da, bsd);
	CFDictionaryRef d = dk ? DADiskCopyDescription(dk) : NULL;
	if (!d) {
		if (dk)
			CFRelease(dk);
		return NULL;
	}
	long long size = 0;
	CFNumberRef sz = CFDictionaryGetValue(d, kDADiskDescriptionMediaSizeKey);
	if (sz)
		CFNumberGetValue(sz, kCFNumberLongLongType, &size);
	char model[64] = "";
	CFStringRef nm = CFDictionaryGetValue(d, kDADiskDescriptionMediaNameKey);
	if (nm)
		CFStringGetCString(nm, model, sizeof model, kCFStringEncodingUTF8);
	bool whole = cf_bool(d, kDADiskDescriptionMediaWholeKey);
	bool outside = !cf_bool(d, kDADiskDescriptionDeviceInternalKey) || cf_bool(d, kDADiskDescriptionMediaRemovableKey) ||
		       cf_bool(d, kDADiskDescriptionMediaEjectableKey);
	/* a GUID or Apple partition map is the Mac's (or a PC's) way of laying
	   out a disc, never RISC OS's. Its volumes may be mounted from another
	   disc altogether (APFS: a container disc that macOS makes up), so
	   "nothing of it mounted" says nothing about it: never ask for it */
	char content[64] = "";
	CFStringRef ct = CFDictionaryGetValue(d, kDADiskDescriptionMediaContentKey);
	if (ct)
		CFStringGetCString(ct, content, sizeof content, kCFStringEncodingUTF8);
	bool mac_map = !strcmp(content, "GUID_partition_scheme") || !strcmp(content, "Apple_partition_scheme");
	/* an APFS container is a disc macOS makes up over another (its
	   physical store), and macOS mounts its volumes a moment after it
	   appears, so it may look unread when it is new (2026-12-07: a 254 MB
	   disk image's container had every RoMac asking for it): never RISC
	   OS's */
	bool apfs = !strcmp(content, "EF57347C-0000-11AA-AA11-00306543ECAC");
	CFRelease(d);
	CFRelease(dk);
	if (!whole || !outside || size < (1 << 20))
		return NULL;
	if (apfs) {
		rw_log("media: %s (%lld MB) is an APFS container: left to macOS", bsd, size >> 20);
		return NULL;
	}
	if (mac_map && !disc_mounted(bsd)) {
		rw_log("media: %s (%lld MB) has a %s: left to macOS", bsd, size >> 20,
		       content[0] == 'G' ? "GUID partition table" : "Mac partition map");
		return NULL;
	}
	/* the whole disc first, as rol-usbd does: when nothing of it is
	   mounted (macOS can't read it), or it's a RISC OS Pi card whose
	   FileCore covers it from the start, with the FAT Loader inside; else
	   its RISC OS (&AD) partitions by themselves */
	bool pi = false;
	if (disc_mounted(bsd) && !(pi = pi_loader(bsd) || has_ad_partition(bsd))) {
		give_partitions(bsd, model);
		return NULL;
	}
	/* the raw device: no cache between RISC OS and the disc, so what
	   FileCore writes is on the disc when it says so (a stick can be pulled
	   out); mac/syscall.c makes transfers whole sectors */
	char path[32], prompt[400];
	snprintf(path, sizeof path, "/dev/r%s", bsd);
	if (pi)
		snprintf(prompt, sizeof prompt,
			 "RISC OS wants to use the RISC OS Pi card \"%s\" (%s, %lld MB) as its own disc. Its Loader "
			 "partition leaves the Finder while RISC OS has it, and comes back when RISC OS ejects it "
			 "or quits.", model[0] ? model : bsd, bsd, size >> 20);
	else
		snprintf(prompt, sizeof prompt,
			 "RISC OS wants to use the disc \"%s\" (%s, %lld MB), which macOS can't read. If it is a "
			 "disc in RISC OS's own format (FileCore), RISC OS can read and write it.",
			 model[0] ? model : bsd, bsd, size >> 20);
	/* a Pi card: its Loader off the Finder first (macOS won't open a disc
	   for writing while it has some of it mounted; never both at once) */
	if (pi && run("unmountDisk", bsd) != 0) {
		rw_log("media: %s looks like a RISC OS Pi card, but its partitions are in use on the Mac: "
		       "not given to RISC OS", bsd);
		return NULL;
	}
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0 && (errno == EACCES || errno == EPERM)) {
		rw_log("media: %s (%lld MB)%s: asking to open it", bsd, size >> 20,
		       pi ? " looks like a RISC OS Pi card" : " can't be read by macOS");
		fd = auth_open(path, prompt);
	}
	char fcname[12];
	off_t ad = fd >= 0 ? mbr_ad_end(fd) : 0;
	if (fd < 0 || !filecore_check(fd, size, ad ? ad : size / 2, fcname, sizeof fcname)) {
		rw_log("media: %s %s", bsd, fd < 0 ? "not opened" : "isn't in RISC OS's format as a whole");
		if (fd >= 0)
			close(fd);
		if (pi)
			run("mountDisk", bsd);	/* the Mac's, as it was */
		if (fd >= 0)
			give_partitions(bsd, model);
		return NULL;
	}
	take_disc(bsd, path, fd, size, fcname, pi, false);
	return NULL;
}

/* fd (path, size bytes, FileCore disc name fcname) is RISC OS's, as dev:
   listed for SCSILinux; a Pi card's partitions are watched for */
static void take_disc(const char *dev, const char *path, int fd, long long size, const char *fcname, bool pi, bool part)
{
	const char *bsd = dev;
	pthread_mutex_lock(&lock);
	int i;
	for (i = 0; i < MAXI && (imgs[i].present || imgs[i].fd >= 0); i++)
		;
	if (i == MAXI) {
		pthread_mutex_unlock(&lock);
		close(fd);
		if (pi)
			run("mountDisk", bsd);
		return;
	}
	/* held from here: macOS is refused (approve_mount) */
	imgs[i].fd = fd;
	snprintf(imgs[i].dev, sizeof imgs[i].dev, "%s", bsd);
	imgs[i].remount = pi;
	imgs[i].part = part;
	imgs[i].watcher = 0;
	pthread_mutex_unlock(&lock);
	if (pi) {
		pid_t w = remount_watcher(bsd);
		pthread_mutex_lock(&lock);
		imgs[i].watcher = w;
		pthread_mutex_unlock(&lock);
	}
	pthread_mutex_lock(&lock);
	imgs[i].present = true;
	imgs[i].bytes = size;
	snprintf(imgs[i].path, sizeof imgs[i].path, "%s", path);
	snprintf(imgs[i].fcname, sizeof imgs[i].fcname, "%s", fcname);
	img_list[0] = 1;	/* (the list is written again) */
	pthread_mutex_unlock(&lock);
	rw_log("media: %s is a RISC OS %s%s, %s (%lld MB)", bsd, part ? "partition" : "disc",
	       pi ? " (a Pi card: its Loader is off the Finder)" : "", fcname[0] ? fcname : "unnamed", size >> 20);
}

/* partition part's content (its partition type, "0xAD" for RISC OS's)
   and size */
static void part_info(const char *part, char *content, size_t csz, long long *size)
{
	content[0] = 0;
	*size = 0;
	DADiskRef dk = DADiskCreateFromBSDName(NULL, da, part);
	CFDictionaryRef d = dk ? DADiskCopyDescription(dk) : NULL;
	if (d) {
		CFStringRef c = CFDictionaryGetValue(d, kDADiskDescriptionMediaContentKey);
		if (c)
			CFStringGetCString(c, content, (CFIndex)csz, kCFStringEncodingUTF8);
		CFNumberRef sz = CFDictionaryGetValue(d, kDADiskDescriptionMediaSizeKey);
		if (sz)
			CFNumberGetValue(sz, kCFNumberLongLongType, size);
		CFRelease(d);
	}
	if (dk)
		CFRelease(dk);
}

/* disc bsd has a partition of RISC OS's type (&AD) */
static bool has_ad_partition(const char *bsd)
{
	bool r = false;
	size_t l = strlen(bsd);
	DIR *dd = opendir("/dev");
	struct dirent *e;
	while (dd && (e = readdir(dd)) && !r) {
		int n;
		char tail, content[64];
		long long size;
		if (strncmp(e->d_name, bsd, l) || e->d_name[l] != 's' || sscanf(e->d_name + l + 1, "%d%c", &n, &tail) != 1)
			continue;
		part_info(e->d_name, content, sizeof content, &size);
		r = !strcasecmp(content, "0xAD");
	}
	if (dd)
		closedir(dd);
	return r;
}

/* disc bsd's partitions of type &AD with FileCore's boot block: given to
   RISC OS; how many */
static int give_partitions(const char *bsd, const char *model)
{
	int given = 0;
	size_t l = strlen(bsd);
	DIR *dd = opendir("/dev");
	struct dirent *e;
	while (dd && (e = readdir(dd))) {
		int n;
		char tail;
		if (strncmp(e->d_name, bsd, l) || e->d_name[l] != 's' || sscanf(e->d_name + l + 1, "%d%c", &n, &tail) != 1)
			continue;
		char part[24], content[64];
		long long size;
		snprintf(part, sizeof part, "%s", e->d_name);
		part_info(part, content, sizeof content, &size);
		if (strcasecmp(content, "0xAD") || size < (1 << 20) || disc_mounted(part))
			continue;
		char path[32], prompt[400];
		snprintf(path, sizeof path, "/dev/r%s", part);
		snprintf(prompt, sizeof prompt,
			 "RISC OS wants to use the RISC OS partition (%lld MB) of the disc \"%s\" (%s) as its own "
			 "disc. The rest of the disc stays the Mac's.", size >> 20, model[0] ? model : bsd, bsd);
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0 && (errno == EACCES || errno == EPERM)) {
			rw_log("media: %s is a RISC OS partition (%lld MB): asking to open it", part, size >> 20);
			fd = auth_open(path, prompt);
		}
		char fcname[12];
		if (fd < 0 || !filecore_image(fd, size, fcname, sizeof fcname)) {
			rw_log("media: %s %s", part, fd < 0 ? "not opened" : "has no FileCore boot block");
			if (fd >= 0)
				close(fd);
			continue;
		}
		take_disc(part, path, fd, size, fcname, false, true);
		given++;
	}
	if (dd)
		closedir(dd);
	return given;
}

/* RISC OS asked for real disc i to be ejected: off SCSILinux's list (it
   lets the disc go within a second), then the Mac's again: a Pi card's
   partitions mounted, another disc ejected */
static void *release_disc(void *arg)
{
	int i = (int)(intptr_t)arg;
	pthread_mutex_lock(&lock);
	char bsd[40];
	snprintf(bsd, sizeof bsd, "%s", imgs[i].dev);
	bool remount = imgs[i].remount, part = imgs[i].part;
	imgs[i].present = false;
	img_list[0] = 1;
	pthread_mutex_unlock(&lock);
	usleep(2500000);	/* the list is rewritten, and SCSILinux looks, each second */
	pthread_mutex_lock(&lock);
	int fd = imgs[i].fd;
	pid_t w = imgs[i].watcher;
	imgs[i].fd = -1;	/* (macOS may mount it now) */
	imgs[i].watcher = 0;
	pthread_mutex_unlock(&lock);
	if (fd >= 0)
		close(fd);
	stop_watcher(w);
	if (part) {
		/* a partition: the rest of the disc is the Mac's, so the disc
		   is left in (the Finder ejects it) */
		rw_log("media: %s released", bsd);
		return NULL;
	}
	int st = -1;
	for (int t = 0; t < 4 && st != 0; t++) {
		st = run(remount ? "mountDisk" : "eject", bsd);
		if (st != 0)
			usleep(500000);
	}
	rw_log("media: %s released%s", bsd,
	       st != 0 ? " (macOS didn't take it back: it can be pulled out)" : remount ? ": its Loader is back in the Finder" : ", ejected");
	return NULL;
}

/* an eject request for a real disc RISC OS has: released (true) */
static bool disc_eject(const char *dev)
{
	int di = -1;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXI; i++)
		if (imgs[i].present && imgs[i].fd >= 0 && !strcmp(imgs[i].dev, dev))
			di = i;
	pthread_mutex_unlock(&lock);
	if (di < 0)
		return false;
	pthread_t th;
	if (!pthread_create(&th, NULL, release_disc, (void *)(intptr_t)di))
		pthread_detach(th);
	return true;
}

/* whole discs come and go: new ones looked at (each in a thread of its own,
   as one may wait for a password), gone ones' drives taken away */
static void look_discs(void)
{
	if (!da)
		return;
	DIR *dd = opendir("/dev");
	struct dirent *e;
	char now[MAXD][16];
	int nn = 0;
	while (dd && (e = readdir(dd))) {
		int n;
		char tail;
		if (sscanf(e->d_name, "disk%d%c", &n, &tail) != 1 || nn == MAXD)
			continue;
		snprintf(now[nn++], 16, "%s", e->d_name);
	}
	if (dd)
		closedir(dd);
	/* gone */
	for (int k = 0; k < MAXD; k++) {
		if (!considered[k][0])
			continue;
		bool still = false;
		for (int j = 0; j < nn; j++)
			still |= !strcmp(now[j], considered[k]);
		if (still)
			continue;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < MAXI; i++)
			if (imgs[i].fd >= 0 && !strncmp(imgs[i].dev, considered[k], strlen(considered[k])) &&
			    (!imgs[i].dev[strlen(considered[k])] || imgs[i].dev[strlen(considered[k])] == 's')) {
				close(imgs[i].fd);
				imgs[i].fd = -1;
				stop_watcher(imgs[i].watcher);
				imgs[i].watcher = 0;
				imgs[i].present = false;
				img_list[0] = 1;
				rw_log("media: %s gone", considered[k]);
			}
		pthread_mutex_unlock(&lock);
		considered[k][0] = 0;
	}
	/* new */
	for (int j = 0; j < nn; j++) {
		bool known = false;
		for (int k = 0; k < MAXD; k++)
			known |= !strcmp(considered[k], now[j]);
		if (known)
			continue;
		int k;
		for (k = 0; k < MAXD && considered[k][0]; k++)
			;
		if (k == MAXD)
			break;
		snprintf(considered[k], 16, "%s", now[j]);
		pthread_t th;
		char *a = strdup(now[j]);
		if (a && !pthread_create(&th, NULL, probe_disc, a))
			pthread_detach(th);
		else
			free(a);
	}
}

/* one connection from SCSILinux: "OPEN dev" -> the open image */
static void *serve(void *arg)
{
	int c = (int)(intptr_t)arg;
	char req[64], rep[64];
	struct pollfd pf = { c, POLLIN, 0 };
	ssize_t n = poll(&pf, 1, 5000) == 1 ? recv(c, req, sizeof req - 1, 0) : -1;
	int fd = -1, err = EINVAL, ro = 0;
	long long bytes = 0;
	if (n > 5 && !strncmp(req, "OPEN ", 5)) {
		req[n] = 0;
		req[strcspn(req, "\n")] = 0;
		err = ENOENT;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < MAXI; i++)
			if (imgs[i].present && !strcmp(imgs[i].dev, req + 5) && imgs[i].fd >= 0) {
				fd = dup(imgs[i].fd);
				err = fd < 0 ? errno : 0;
				bytes = imgs[i].bytes;
			} else if (imgs[i].present && !strcmp(imgs[i].dev, req + 5)) {
				/* locked: not two RISC OSes on one image */
				fd = open(imgs[i].path, O_RDWR | O_EXLOCK | O_NONBLOCK | O_CLOEXEC);
				if (fd < 0 && (errno == EACCES || errno == EROFS || errno == EPERM)) {
					fd = open(imgs[i].path, O_RDONLY | O_SHLOCK | O_NONBLOCK | O_CLOEXEC);
					ro = 1;
				}
				err = fd < 0 ? (errno == EWOULDBLOCK ? EBUSY : errno) : 0;
				if (fd >= 0)
					fcntl(fd, F_SETFL, 0);
				bytes = imgs[i].bytes;
			}
		pthread_mutex_unlock(&lock);
	}
	if (fd >= 0) {
		snprintf(rep, sizeof rep, "OK %lld %d", bytes, ro);
		union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } ctl;
		struct iovec iov = { rep, strlen(rep) + 1 };
		struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf, .msg_controllen = sizeof ctl.buf };
		struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &fd, sizeof fd);
		sendmsg(c, &m, 0);
		close(fd);
		rw_log("media: %s opened for RISC OS%s", req + 5, ro ? " (read-only)" : "");
	} else {
		/* (Linux's errno numbers: these are the same on macOS) */
		snprintf(rep, sizeof rep, "ERR %d", err == EBUSY ? 16 : err);
		send(c, rep, strlen(rep) + 1, 0);
	}
	close(c);
	return NULL;
}

/* a guest's connect to an abstract socket name: the disc services are
   ours (peer: the other end of the guest socket's pair); true if served */
bool media_connect(const char *name, size_t len, int peer)
{
	if (!((len == 14 && !memcmp(name, "rol-usbd-discs", 14)) || (len == 15 && !memcmp(name, "rol-discd-discs", 15))))
		return false;
	int one = 1;
	setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	pthread_t th;
	if (pthread_create(&th, NULL, serve, (void *)(intptr_t)peer))
		return false;
	pthread_detach(th);
	return true;
}

static void *watch(void *arg)
{
	(void)arg;
	pthread_setname_np("RoMac discs");
	for (;;) {
		look();
		ejects();
		look_discs();
		pthread_mutex_lock(&lock);
		look_images();
		pthread_mutex_unlock(&lock);
		sleep(1);
	}
	return NULL;
}

/* remove a folder of Runway's own: files, and folders (never followed
   through a link: the volumes are never in it, only empty stand-ins) */
void rm_tree(const char *p)
{
	struct stat st;
	if (lstat(p, &st))
		return;
	if (!S_ISDIR(st.st_mode)) {
		unlink(p);
		return;
	}
	DIR *d = opendir(p);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		char q[MAXPATHLEN];
		snprintf(q, sizeof q, "%s/%s", p, e->d_name);
		rm_tree(q);
	}
	if (d)
		closedir(d);
	rmdir(p);
}

/* the host folder RISC OS sees as /riscos, or NULL before media_init */
const char *media_dir(void)
{
	return on ? base : NULL;
}

static void tidy(void)
{
	if (top_dir[0] && strstr(top_dir, "/RoMac-"))
		rm_tree(top_dir);
}

/* a Mac path in a volume or Runway's /riscos folder: its guest path
   (/riscos/...) in out; gives the length of the Mac part matched (0: none) */
size_t media_guest(const char *m, char *out, size_t n)
{
	if (!on)
		return 0;
	size_t best = 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXALL; i++) {
		size_t l = strlen(vols[i].mnt);
		if (vols[i].present && l > best && !strncmp(m, vols[i].mnt, l) && (!m[l] || m[l] == '/')) {
			best = l;
			snprintf(out, n, "/riscos/media/%s%s", vols[i].name, m + l);
		}
	}
	pthread_mutex_unlock(&lock);
	const char *bs[] = { real_base, base };
	for (int i = 0; i < 2; i++) {
		size_t l = strlen(bs[i]);
		if (l > best && !strncmp(m, bs[i], l) && (!m[l] || m[l] == '/')) {
			best = l;
			snprintf(out, n, "/riscos%s", m + l);
		}
	}
	return best;
}

void media_init(void)
{
	if (rw_getenv("RUNWAY_NO_MEDIA"))
		return;
	const char *t = getenv("TMPDIR");
	snprintf(top_dir, sizeof top_dir, "%s/RoMac-%d", t && *t ? t : "/tmp", (int)getpid());
	/* no doubled / from TMPDIR's own trailing one */
	for (char *s; (s = strstr(top_dir, "//"));)
		memmove(s, s + 1, strlen(s));
	snprintf(base, sizeof base, "%s/riscos", top_dir);
	char d[MAXPATHLEN];
	/* folders left by Runways that have gone (Runway usually ends without
	   running atexit's) */
	char top[MAXPATHLEN];
	snprintf(top, sizeof top, "%s", top_dir);
	*strrchr(top, '/') = 0;
	DIR *td = opendir(top);
	struct dirent *te;
	char keep[MAXPATHLEN];
	snprintf(keep, sizeof keep, "%s", top_dir);
	while (td && (te = readdir(td))) {
		int pid;
		char tail;
		if (sscanf(te->d_name, "RoMac-%d%c", &pid, &tail) != 1 || pid == getpid() ||
		    (kill(pid, 0) && errno == ESRCH) == 0)
			continue;
		snprintf(top_dir, sizeof top_dir, "%s/%s", top, te->d_name);
		tidy();
	}
	if (td)
		closedir(td);
	snprintf(top_dir, sizeof top_dir, "%s", keep);
	mkdir(top_dir, 0700);
	mkdir(base, 0755);
	snprintf(d, sizeof d, "%s/media", base);
	mkdir(d, 0755);
	snprintf(d, sizeof d, "%s/mediactl", base);
	mkdir(d, 0755);
	if (!realpath(base, real_base))
		snprintf(real_base, sizeof real_base, "%s", base);
	on = true;
	/* Show Network Shares on the Icon Bar (RoMac's setting, default on;
	   RUNWAY_NETWORK_SHARES=0|1 overrides it), before the first look */
	const char *nsh = rw_getenv("RUNWAY_NETWORK_SHARES");
	Boolean have = false;
	Boolean pref = CFPreferencesGetAppBooleanValue(CFSTR("ShowNetworkShares"), CFSTR("com.davidsharp.romac"), &have);
	show_net = nsh ? atoi(nsh) != 0 : have ? pref : true;
	/* the discs hidden (discs.h) */
	prefs_read("HiddenDrives", hid, &nhid);
	prefs_read("KnownDrives", known, &nknown);
	hide_new = CFPreferencesGetAppBooleanValue(CFSTR("HideNewDrives"), app_domain(), &have) && have;
	if (nhid)
		rw_log("media: %d disc%s hidden", nhid, nhid == 1 ? "" : "s");
	const char *fd = rw_getenv("RUNWAY_FILECORE_DIR");
	if (fd && *fd) {
		snprintf(img_dir, sizeof img_dir, "%s", fd);
		mkdir(img_dir, 0755);
	}
	da = DASessionCreate(NULL);	/* (descriptions only: no run loop needed) */
	/* macOS's mounts asked about, so those of discs RISC OS has are refused */
	da_q = DASessionCreate(NULL);
	if (da_q) {
		DASessionSetDispatchQueue(da_q, dispatch_queue_create("RoMac discs", DISPATCH_QUEUE_SERIAL));
		DARegisterDiskMountApprovalCallback(da_q, NULL, approve_mount, NULL);
	}
	net_init(base);		/* mac/net.m: /riscos/net/status */
	battery_init(base);	/* mac/battery.c: /riscos/battery/status */
	cmd_init(base);		/* mac/cmd.c: /riscos/cmd, *Linux */
	root_init(top_dir, base);	/* mac/root.c: IXFS:$ as on Linux */
	look();
	write_list();
	atexit(tidy);
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}

/* the watching thread's next look adds or removes them */
void media_show_network(bool show)
{
	show_net = show;
}
