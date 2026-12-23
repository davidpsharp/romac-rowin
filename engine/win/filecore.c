/*
 * filecore.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Discs in RISC OS's own format (FileCore) for RISC OS's SCSIFS, through
 * SCSILinux (Windows), as mac/media.c gives them on the Mac.
 *
 * RISC OS on Linux's rol-usbd lists the USB discs in FileCore format in
 * /riscos/mediactl/filecore, a line each: device, size in bytes, FileCore
 * disc name, removable (1/0). SCSILinux asks for one on the abstract socket
 * "rol-usbd-discs" ("OPEN dev") and gets "OK bytes readonly" with the open
 * disc (or "ERR errno"); rol-discd does the same for internal discs
 * ("rol-discd-discs"). Here RoWin is both: win/syscall.c makes the guest's
 * seqpacket socket one end of an in-process pair, and connecting it to
 * either name gives the other end to serve(), below, which passes the disc
 * as a descriptor (SCM_RIGHTS).
 *
 * The discs:
 *   - disc images: files in RUNWAY_FILECORE_DIR (the app's DATA\FileCore)
 *     with FileCore's boot block, and any named *.hdf (a blank one, made
 *     with fsutil file createnew, can be formatted by HForm). Added and
 *     removed while RISC OS runs; opened locked, so two RISC OSes can't
 *     share one.
 *   - real discs (USB sticks, SD cards) in RISC OS's format: below, opened
 *     with Windows's administrator permission.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include "host.h"
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MAXI 8
static struct img {
	char dev[40];			/* the name SCSILinux asks for */
	wchar_t path[MAX_PATH];		/* an image file, or a disc (\\.\PhysicalDriveN) */
	char fcname[12];
	long long bytes;
	bool present;
	HANDLE h;			/* a real disc: opened (by the helper), else NULL */
	int disk;			/* a real disc: its number, else -1 */
	uint32_t secsize;		/* a real disc: its sector size */
} imgs[MAXI];
static SRWLOCK lock = SRWLOCK_INIT;
static wchar_t img_dir[MAX_PATH], ctl[MAX_PATH];
static char img_list[4096] = "-";

/* FileCore's boot block at &C00 of data (512 bytes from there): its checksum
   (from the end, adding with the carry) and a disc record that fits a disc
   of size bytes, at least least bytes long; the disc's name */
bool filecore_block(const unsigned char *b, long long size, long long least, char *name, size_t nsz)
{
	name[0] = 0;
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

static bool read_at(HANDLE h, void *b, DWORD n, long long off)
{
	OVERLAPPED ov = { .Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32) };
	DWORD got = 0;
	return ReadFile(h, b, n, &got, &ov) && got == n;
}

static void put_list(const char *list)
{
	if (!strcmp(list, img_list))
		return;
	snprintf(img_list, sizeof img_list, "%s", list);
	wchar_t p[MAX_PATH], t[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\filecore", ctl);
	_snwprintf(t, MAX_PATH, L"%ls\\.filecore", ctl);
	HANDLE f = CreateFileW(t, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return;
	DWORD put;
	WriteFile(f, list, (DWORD)strlen(list), &put, NULL);
	CloseHandle(f);
	if (!MoveFileExW(t, p, MOVEFILE_REPLACE_EXISTING))
		DeleteFileW(t);
}

static void look_images(void)
{
	bool seen[MAXI] = { false };
	wchar_t pat[MAX_PATH];
	_snwprintf(pat, MAX_PATH, L"%ls\\*", img_dir);
	WIN32_FIND_DATAW fd;
	HANDLE fh = img_dir[0] ? FindFirstFileW(pat, &fd) : INVALID_HANDLE_VALUE;
	while (fh != INVALID_HANDLE_VALUE) {
		long long size = (long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
		size_t l = wcslen(fd.cFileName);
		if (fd.cFileName[0] != L'.' && !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && size >= 0x1000) {
			wchar_t p[MAX_PATH];
			_snwprintf(p, MAX_PATH, L"%ls\\%ls", img_dir, fd.cFileName);
			bool hdf = l > 4 && !_wcsicmp(fd.cFileName + l - 4, L".hdf");
			char nm[12] = "";
			bool fc = false;
			HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
			if (f != INVALID_HANDLE_VALUE) {
				unsigned char b[512];
				fc = read_at(f, b, sizeof b, 0xC00) && filecore_block(b, size, size / 2, nm, sizeof nm);
				CloseHandle(f);
			}
			if (fc || hdf) {
				int i;
				for (i = 0; i < MAXI && !(imgs[i].present && !_wcsicmp(imgs[i].path, p)); i++)
					;
				if (i == MAXI) {
					for (i = 0; i < MAXI && imgs[i].present; i++)
						;
					if (i < MAXI) {
						imgs[i].present = true;
						imgs[i].h = NULL;
						imgs[i].disk = -1;
						wcscpy(imgs[i].path, p);
						snprintf(imgs[i].dev, sizeof imgs[i].dev, "image%d", i + 1);
						rw_log("media: FileCore image %ls is %s", fd.cFileName, imgs[i].dev);
					}
				}
				if (i < MAXI) {
					snprintf(imgs[i].fcname, sizeof imgs[i].fcname, "%s", nm);
					imgs[i].bytes = size;
					seen[i] = true;
				}
			}
		}
		if (!FindNextFileW(fh, &fd)) {
			FindClose(fh);
			break;
		}
	}
	for (int i = 0; i < MAXI; i++)
		if (imgs[i].present && imgs[i].disk < 0 && !seen[i]) {
			imgs[i].present = false;
			rw_log("media: FileCore image %s gone", imgs[i].dev);
		}
}

static void write_list(void)
{
	char list[4096] = "";
	for (int i = 0; i < MAXI; i++)
		if (imgs[i].present) {
			char l[128];
			snprintf(l, sizeof l, "%s\t%lld\t%s\t1\n", imgs[i].dev, imgs[i].bytes, imgs[i].fcname);
			if (strlen(list) + strlen(l) < sizeof list)
				strcat(list, l);
		}
	put_list(list);
}

/* one connection from SCSILinux: "OPEN dev" -> the open disc */
static void *serve(void *arg)
{
	struct seqend *c = arg;
	char req[64], rep[64];
	void *obj;
	bool gone;
	ssize_t n = win_seq_recv(c, req, sizeof req - 1, &obj, 5000, &gone);
	if (obj)
		win_obj_put(obj);
	HANDLE h = INVALID_HANDLE_VALUE;
	int err = EINVAL, ro = 0;
	long long bytes = 0;
	uint32_t secsize = 0;
	char gp[64] = "";
	if (n > 5 && !strncmp(req, "OPEN ", 5)) {
		req[n] = 0;
		req[strcspn(req, "\n")] = 0;
		err = ENOENT;
		AcquireSRWLockShared(&lock);
		for (int i = 0; i < MAXI; i++) {
			if (!imgs[i].present || strcmp(imgs[i].dev, req + 5))
				continue;
			bytes = imgs[i].bytes;
			snprintf(gp, sizeof gp, "/dev/%s", imgs[i].dev);
			if (imgs[i].h) {	/* a real disc: the helper's handle, again */
				secsize = imgs[i].secsize;
				err = DuplicateHandle(GetCurrentProcess(), imgs[i].h, GetCurrentProcess(), &h, 0, FALSE,
						      DUPLICATE_SAME_ACCESS) ? 0 : EIO;
				if (err)
					h = INVALID_HANDLE_VALUE;
				continue;
			}
			/* an image, locked: not two RISC OSes on one */
			h = CreateFileW(imgs[i].path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
			if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
				h = CreateFileW(imgs[i].path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
				ro = 1;
			}
			DWORD e = GetLastError();
			err = h != INVALID_HANDLE_VALUE ? 0 : e == ERROR_SHARING_VIOLATION ? EBUSY : e == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
		}
		ReleaseSRWLockShared(&lock);
	}
	if (h != INVALID_HANDLE_VALUE) {
		snprintf(rep, sizeof rep, "OK %lld %d", bytes, ro);
		if (win_seq_send_obj(c, rep, strlen(rep) + 1, win_file_obj(h, gp, ro, secsize, secsize ? (uint64_t)bytes : 0)) < 0)
			rw_log("media: %s: SCSILinux had gone", req + 5);
		else
			rw_log("media: %s opened for RISC OS%s", req + 5, ro ? " (read-only)" : "");
	} else {
		snprintf(rep, sizeof rep, "ERR %d", err);	/* (Linux's errno numbers) */
		win_seq_send(c, rep, strlen(rep) + 1);
		rw_log("media: %s for RISC OS: error %d", n > 5 ? req + 5 : "(no request)", err);
	}
	win_seq_close(c);
	return NULL;
}

bool win_disc_connect(const char *name, size_t len, struct seqend *peer)
{
	if (!((len == 14 && !memcmp(name, "rol-usbd-discs", 14)) || (len == 15 && !memcmp(name, "rol-discd-discs", 15))))
		return false;
	pthread_t th;
	if (pthread_create(&th, NULL, serve, peer))
		return false;
	pthread_detach(th);
	return true;
}

static void look_discs(void);
bool filecore_eject(const char *dev);

static void *watch(void *arg)
{
	(void)arg;
	for (;;) {
		look_discs();
		AcquireSRWLockExclusive(&lock);
		look_images();
		write_list();
		ReleaseSRWLockExclusive(&lock);
		Sleep(1000);
	}
	return NULL;
}

/* riscos: ROOT\riscos (win/media.c's) */
void filecore_win_init(const wchar_t *riscos)
{
	_snwprintf(ctl, MAX_PATH, L"%ls\\mediactl", riscos);
	const char *d = rw_getenv("RUNWAY_FILECORE_DIR");
	if (d && *d) {
		MultiByteToWideChar(CP_UTF8, 0, d, -1, img_dir, MAX_PATH);
		CreateDirectoryW(img_dir, NULL);
		rw_log("media: FileCore disc images from %ls", img_dir);
	}
	for (int i = 0; i < MAXI; i++)
		imgs[i].disk = -1;
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}

/* ---- real discs: USB sticks and SD cards in RISC OS's format ----
   Windows can't read FileCore, so such a disc has no volume Windows mounted
   (no drive letter, or only RAW ones). Each second the PC's discs are looked
   at without opening them for reading (which needs an administrator): a
   USB, SD or MMC disc (or one Windows calls removable) none of whose
   volumes has a file system Windows knows is a candidate, once each time
   it's put in. For a candidate, RoWin starts itself through Windows's
   administrator prompt (RoWin.exe --rowin-disc-open N PID): that copy opens
   \\.\PhysicalDriveN for reading and writing, checks FileCore's boot block
   (over most of the disc, or to the end of the furthest RISC OS partition
   in an MBR), and if it's there gives RoWin the open handle
   (DuplicateHandle) as its exit code; else it says so and RoWin leaves the
   disc alone until it's put in again. RISC OS then has it as a SCSI::
   drive until it's taken out or RISC OS ejects it (/riscos/mediactl/
   eject-DEV: RoWin lets it go and asks Windows to eject it).
   Not yet: a RISC OS Pi card (its FAT partition is Windows's).
   RUNWAY_FILECORE_ANY_DISC=1 (tests): virtual discs (an attached VHD) too. */

#define MAXD 16
static struct { bool seen; long long bytes; } considered[MAXD];

/* the end (bytes) of the furthest RISC OS (&AD) partition in an MBR, or 0 */
static long long mbr_ad_end(const unsigned char *b)
{
	if (b[510] != 0x55 || b[511] != 0xAA)
		return 0;
	long long end = 0;
	for (int i = 0; i < 4; i++) {
		const unsigned char *e = b + 446 + 16 * i;
		uint32_t lba = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
		uint32_t n = e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24;
		if (e[4] == 0xAD && n && (long long)(lba + (uint64_t)n) * 512 > end)
			end = (long long)(lba + (uint64_t)n) * 512;
	}
	return end;
}

/* disc h (open for reading), bytes long: FileCore? its name */
static bool disc_filecore(HANDLE h, long long bytes, char *name, size_t nsz)
{
	unsigned char *b = VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!b)
		return false;
	bool fc = false;
	if (read_at(h, b, 0x1000, 0)) {
		long long ad = mbr_ad_end(b);
		fc = filecore_block(b + 0xC00, bytes, ad ? ad : bytes / 2, name, nsz);
	}
	VirtualFree(b, 0, MEM_RELEASE);
	return fc;
}

/* which discs have a volume with a file system Windows knows (bit n: disc n) */
static uint32_t windows_discs(void)
{
	uint32_t has = 0;
	wchar_t v[MAX_PATH];
	HANDLE f = FindFirstVolumeW(v, MAX_PATH);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	do {
		wchar_t fs[32] = L"";
		bool known = GetVolumeInformationW(v, NULL, 0, NULL, NULL, NULL, fs, 32) && fs[0];
		size_t l = wcslen(v);
		if (l && v[l - 1] == L'\\')
			v[l - 1] = 0;	/* (the volume itself, not its root) */
		HANDLE h = CreateFileW(v, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		if (h != INVALID_HANDLE_VALUE) {
			union { VOLUME_DISK_EXTENTS x; char b[512]; } u;
			DWORD got;
			if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &u, sizeof u, &got, NULL))
				for (DWORD i = 0; i < u.x.NumberOfDiskExtents; i++)
					if (known && u.x.Extents[i].DiskNumber < 32)
						has |= 1u << u.x.Extents[i].DiskNumber;
			CloseHandle(h);
		}
	} while (FindNextVolumeW(f, v, MAX_PATH));
	FindVolumeClose(f);
	return has;
}

/* disc n: there, and a USB, SD or removable one (*bytes, *ss) */
static bool disc_info(int n, long long *bytes, uint32_t *ss, bool *any_bus)
{
	wchar_t dev[32];
	_snwprintf(dev, 32, L"\\\\.\\PhysicalDrive%d", n);
	HANDLE h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
	union { STORAGE_DEVICE_DESCRIPTOR d; char b[1024]; } u;
	DISK_GEOMETRY_EX g;
	DWORD got;
	bool ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &u, sizeof u, &got, NULL) &&
		  DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &g, sizeof g, &got, NULL);
	CloseHandle(h);
	if (!ok)
		return false;
	int bus = u.d.BusType;
	*any_bus = bus == BusTypeUsb || bus == BusTypeSd || bus == BusTypeMmc || u.d.RemovableMedia ||
		   (bus == BusTypeFileBackedVirtual && rw_getenv("RUNWAY_FILECORE_ANY_DISC"));
	*bytes = g.DiskSize.QuadPart;
	*ss = g.Geometry.BytesPerSector ? g.Geometry.BytesPerSector : 512;
	return true;
}

static wchar_t self_exe[MAX_PATH];

/* the administrator's copy of RoWin opens disc n: the handle, in RoWin */
static HANDLE ask_open(int n)
{
	wchar_t args[64];
	_snwprintf(args, 64, L"--rowin-disc-open %d %lu", n, GetCurrentProcessId());
	SHELLEXECUTEINFOW se = { .cbSize = sizeof se, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE | SEE_MASK_FLAG_NO_UI,
				 .lpVerb = L"runas", .lpFile = self_exe, .lpParameters = args, .nShow = SW_HIDE };
	rw_log("media: disc %d may be RISC OS's: asking Windows for an administrator's permission to read it", n);
	if (!ShellExecuteExW(&se) || !se.hProcess) {
		DWORD e = GetLastError();
		rw_log("media: disc %d: %s", n, e == ERROR_CANCELLED ? "permission not given" : "the helper didn't start");
		return NULL;
	}
	WaitForSingleObject(se.hProcess, 30000);
	DWORD code = 2;
	GetExitCodeProcess(se.hProcess, &code);
	CloseHandle(se.hProcess);
	if (code == 1)
		rw_log("media: disc %d isn't in RISC OS's format: left to Windows", n);
	else if (code < 4 || code % 4)
		rw_log("media: disc %d couldn't be opened (helper: %lu)", n, code);
	return code >= 4 && code % 4 == 0 ? (HANDLE)(uintptr_t)code : NULL;
}

/* (the administrator's side) RoWin.exe --rowin-disc-open N PID: exit code
   the handle in process PID, 1 not FileCore, 2 failed */
int filecore_helper(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	int n = atoi(argv[0]);
	DWORD pid = (DWORD)strtoul(argv[1], NULL, 10);
	wchar_t dev[32];
	_snwprintf(dev, 32, L"\\\\.\\PhysicalDrive%d", n);
	HANDLE h = CreateFileW(dev, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 2;
	GET_LENGTH_INFORMATION li;
	DWORD got;
	char nm[12];
	if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof li, &got, NULL) ||
	    !disc_filecore(h, li.Length.QuadPart, nm, sizeof nm)) {
		CloseHandle(h);
		return 1;
	}
	HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid), out = NULL;
	if (!p || !DuplicateHandle(GetCurrentProcess(), h, p, &out, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return 2;
	return (int)(uintptr_t)out;
}

static void look_discs(void)
{
	if (!self_exe[0])
		GetModuleFileNameW(NULL, self_exe, MAX_PATH);
	uint32_t windows = windows_discs();
	for (int n = 0; n < MAXD; n++) {
		long long bytes = 0;
		uint32_t ss = 512;
		bool candidate = false;
		bool there = disc_info(n, &bytes, &ss, &candidate);
		AcquireSRWLockExclusive(&lock);
		int have = -1;
		for (int i = 0; i < MAXI; i++)
			if (imgs[i].present && imgs[i].disk == n)
				have = i;
		if (have >= 0 && (!there || bytes != imgs[have].bytes)) {	/* taken out */
			rw_log("media: %s (disc %d) gone", imgs[have].dev, n);
			CloseHandle(imgs[have].h);
			imgs[have].h = NULL;
			imgs[have].present = false;
			imgs[have].disk = -1;
			have = -1;
		}
		if (!there)
			considered[n].seen = false;
		bool ask = there && candidate && have < 0 && !(windows & (1u << n)) &&
			   !(considered[n].seen && considered[n].bytes == bytes) && bytes >= 0x1000;
		if (there) {
			considered[n].seen = true;
			considered[n].bytes = bytes;
		}
		ReleaseSRWLockExclusive(&lock);
		if (!ask)
			continue;
		HANDLE h = ask_open(n);
		char nm[12] = "";
		if (!h)
			continue;
		if (!disc_filecore(h, bytes, nm, sizeof nm)) {
			CloseHandle(h);
			continue;
		}
		AcquireSRWLockExclusive(&lock);
		int i;
		for (i = 0; i < MAXI && imgs[i].present; i++)
			;
		if (i < MAXI) {
			imgs[i].present = true;
			imgs[i].h = h;
			imgs[i].disk = n;
			imgs[i].secsize = ss;
			imgs[i].bytes = bytes;
			_snwprintf(imgs[i].path, MAX_PATH, L"\\\\.\\PhysicalDrive%d", n);
			snprintf(imgs[i].dev, sizeof imgs[i].dev, "disc%d", n);
			snprintf(imgs[i].fcname, sizeof imgs[i].fcname, "%s", nm);
			rw_log("media: disc %d is RISC OS's (FileCore \"%s\", %lld MB): %s", n, nm, bytes >> 20, imgs[i].dev);
		} else
			CloseHandle(h);
		ReleaseSRWLockExclusive(&lock);
	}
}

/* RISC OS ejecting one (SCSILinux's name): let it go, and ask Windows to
   eject it; it stays Windows's until it's put in again */
bool filecore_eject(const char *dev)
{
	bool r = false;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < MAXI; i++)
		if (imgs[i].present && imgs[i].h && !strcmp(imgs[i].dev, dev)) {
			DWORD got;
			DeviceIoControl(imgs[i].h, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &got, NULL);
			CloseHandle(imgs[i].h);
			imgs[i].h = NULL;
			imgs[i].present = false;
			imgs[i].disk = -1;
			rw_log("media: %s let go and ejected", dev);
			r = true;
		}
	ReleaseSRWLockExclusive(&lock);
	return r;
}
