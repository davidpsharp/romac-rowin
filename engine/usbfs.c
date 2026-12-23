/*
 * usbfs.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway: game controllers as USB devices in Linux's usbfs (/dev/bus/usb),
 * for RISC OS on Linux's own USBDriver (modules/USBLinux) and so for RISC
 * OS's own USB joystick drivers (Richard Walker's USBJoystick), unchanged.
 *
 * On Linux, RISC OS on Linux (riscos-support 1.0.0085 on) takes Linux's HID
 * driver off a USB game controller and gives RISC OS's user its usbfs node,
 * /dev/bus/usb/BBB/DDD; USBDriver opens it, reads its descriptors, and
 * drives it with usbfs's ioctls (include/uapi/linux/usbdevice_fs.h). Here a
 * host's controller (mac/hid.c: USB and Bluetooth HID game pads, and a
 * made-up one for tests) becomes such a device: a HID device with its own
 * report descriptor, one interface, an interrupt IN endpoint carrying its
 * input reports and, when it has output reports, an interrupt OUT one.
 * Control requests are answered here (the descriptors, the strings, HID's
 * class requests: Get and Set Report go to the device itself).
 *
 * The nodes are real files in the guest's root folder (mac/root.c), so
 * open, getdents, lseek and read are the host's own: the file holds the
 * descriptors, as a usbfs node's read gives them. The ioctls come here
 * (mac/syscall.c), for descriptors whose file is one of the nodes.
 *
 * Transfers: as a USB device's, an IN URB is answered at the endpoint's
 * next poll (INTERVAL_MS after it was submitted, at the earliest) with
 * the latest input report: a device has its current state, not a history,
 * so a newer report replaces one not yet sent (one per report number). A
 * report longer than the endpoint's packet arrives as several transfers,
 * as over USB. An OUT URB is done at once, as an output report. Guest memory is only touched in the guest's
 * own calls: a completed URB's data waits here until it's reaped.
 */
#include "runway.h"
#include "usbfs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define NDEV 8
#define NOPEN 32		/* open descriptors of the nodes */
#define NURB 64			/* URBs in flight or done, per open */
#define QLEN 32			/* input reports waiting, per device */
#define MAXREP 4096
#define MAXCFG 64
#define INTERVAL_MS 8		/* the endpoints' bInterval */

/* usbdevice_fs.h's ioctl numbers ('U'), and the URB's 32-bit layout */
enum { U_CONTROL = 0, U_SETINTERFACE = 4, U_SETCONFIGURATION = 5, U_GETDRIVER = 8, U_SUBMITURB = 10,
       U_DISCARDURB = 11, U_REAPURB = 12, U_REAPURBNDELAY = 13, U_CLAIMINTERFACE = 15,
       U_RELEASEINTERFACE = 16, U_CONNECTINFO = 17, U_RESET = 20, U_CLEAR_HALT = 21,
       U_GET_CAPABILITIES = 26, U_GET_SPEED = 31 };
enum { URB_ISO = 0, URB_INTERRUPT = 1, URB_CONTROL = 2, URB_BULK = 3 };
#define URB_STATUS 4
#define URB_BUFFER 12
#define URB_LENGTH 16
#define URB_ACTUAL 20
#define URB_SIGNR 36
#define URB_SIZE 44

/* A URB's status goes into the guest's memory as it is, so in Linux's
   numbers; the host's differ above 34 (an ioctl's own result is translated
   on its way out, by the syscall layer) */
#define LX_EOVERFLOW 75
#define LX_ESHUTDOWN 108
#define LX_EINPROGRESS 115

struct report { uint8_t *p; int len, off; };

struct dev {
	bool used, gone;
	int addr;			/* the node: /dev/bus/usb/001/<addr> */
	char path[1024];
	uint64_t fdev, ino;		/* the node's file (file_id) */
	struct usbfs_info info;
	const struct usbfs_ops *ops;
	void *h;
	uint8_t *rdesc;
	uint8_t desc[18 + MAXCFG];	/* the device's descriptor, then the configuration's */
	int cfglen;
	int speed;			/* 2 full, 3 high */
	int mps_in, mps_out;
	bool numbered;			/* its reports have numbers (Report ID items) */
	struct report q[QLEN];
	int qhead, qn;
	int opens;
	char str[4][64];		/* strings 1-3 */
};

struct urb {
	gaddr g;			/* the guest's URB (0: free) */
	int dev, ep;
	bool done;
	int status, actual;
	uint32_t len;
	gaddr buf;
	uint8_t *data;			/* an IN URB's data, until it's reaped */
	unsigned seq;
	uint64_t due;			/* (ns) answerable from then */
};

struct open {
	int fd;				/* -1: free */
	uint64_t fdev, ino;
	int dev;
	struct urb u[NURB];
	unsigned seq;
	unsigned claimed;
};

static struct dev devs[NDEV];
static struct open opens[NOPEN];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reaped = PTHREAD_COND_INITIALIZER;
static char top[1024];		/* the host folder that is /dev/bus/usb */
static int next_addr = 2;
static bool inited;

static void init(void)
{
	if (inited)
		return;
	inited = true;
	for (int i = 0; i < NOPEN; i++)
		opens[i].fd = -1;
}

void usbfs_dir(const char *host_dir)
{
	pthread_mutex_lock(&lock);
	init();
	snprintf(top, sizeof top, "%s", host_dir);
	pthread_mutex_unlock(&lock);
}

static void le16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* whether a report descriptor numbers its reports: any Report ID item */
static bool has_ids(const uint8_t *d, uint32_t n)
{
	for (uint32_t i = 0; i < n;) {
		uint8_t b = d[i];
		if (b == 0xFE) {	/* a long item: size, tag, data */
			if (i + 1 >= n)
				break;
			i += 3 + d[i + 1];
			continue;
		}
		int sz = b & 3;
		if (sz == 3)
			sz = 4;
		if ((b & 0xFC) == 0x84)
			return true;
		i += 1 + (uint32_t)sz;
	}
	return false;
}

/* the descriptors a node's read gives, and the endpoints' sizes */
static void build(struct dev *d)
{
	const struct usbfs_info *in = &d->info;
	bool high = in->max_in > 64 || in->max_out > 64;
	d->speed = high ? 3 : 2;
	int cap = high ? 1024 : 64;
	d->mps_in = in->max_in < 1 ? 8 : in->max_in > cap ? cap : high ? in->max_in : 64;
	d->mps_out = in->max_out < 1 ? 0 : in->max_out > cap ? cap : high ? in->max_out : 64;
	uint8_t *p = d->desc;
	/* the device */
	p[0] = 18, p[1] = 1;
	le16(p + 2, 0x0200);
	p[4] = p[5] = p[6] = 0;		/* class in the interface */
	p[7] = 64;
	le16(p + 8, in->vendor);
	le16(p + 10, in->product);
	le16(p + 12, in->release);
	p[14] = d->str[1][0] ? 1 : 0;
	p[15] = d->str[2][0] ? 2 : 0;
	p[16] = d->str[3][0] ? 3 : 0;
	p[17] = 1;
	/* the configuration, its interface, the HID descriptor, the endpoints */
	uint8_t *c = p + 18;
	int n = 0;
	c[n++] = 9, c[n++] = 2, n += 2;
	c[n++] = 1, c[n++] = 1, c[n++] = 0, c[n++] = 0x80, c[n++] = 50;
	c[n++] = 9, c[n++] = 4, c[n++] = 0, c[n++] = 0, c[n++] = d->mps_out ? 2 : 1;
	c[n++] = 3, c[n++] = 0, c[n++] = 0, c[n++] = 0;
	c[n++] = 9, c[n++] = 0x21;
	le16(c + n, 0x0111), n += 2;
	c[n++] = 0, c[n++] = 1, c[n++] = 0x22;
	le16(c + n, in->report_len), n += 2;
	c[n++] = 7, c[n++] = 5, c[n++] = 0x81, c[n++] = 3;
	le16(c + n, (unsigned)d->mps_in), n += 2;
	c[n++] = high ? 7 : INTERVAL_MS;	/* (high speed: 2^(7-1) microframes, 8 ms) */
	if (d->mps_out) {
		c[n++] = 7, c[n++] = 5, c[n++] = 0x02, c[n++] = 3;
		le16(c + n, (unsigned)d->mps_out), n += 2;
		c[n++] = high ? 7 : INTERVAL_MS;
	}
	le16(c + 2, (unsigned)n);
	d->cfglen = n;
}

/* The host's side of the node files. A node is known by its file's
   identity (device and inode; on Windows the volume and file index), so a
   guest descriptor is one of them wherever the guest opened it from. */
#ifdef _WIN32
static wchar_t *W(const char *s, wchar_t *w, int n)
{
	if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n))
		w[0] = 0;
	for (wchar_t *c = w; *c; c++)
		if (*c == L'/')
			*c = L'\\';
	return w;
}
static void mkdir1(const char *p) { wchar_t w[1100]; CreateDirectoryW(W(p, w, 1100), NULL); }
static void unlink1(const char *p) { wchar_t w[1100]; DeleteFileW(W(p, w, 1100)); }
/* the file written with the descriptors, and its identity */
static bool write_node(const char *p, const uint8_t *b, int n, uint64_t *fdev, uint64_t *ino)
{
	wchar_t w[1100];
	HANDLE h = CreateFileW(W(p, w, 1100), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD done = 0;
	BY_HANDLE_FILE_INFORMATION bi;
	bool ok = WriteFile(h, b, (DWORD)n, &done, NULL) && done == (DWORD)n && GetFileInformationByHandle(h, &bi);
	CloseHandle(h);
	if (ok) {
		*fdev = bi.dwVolumeSerialNumber;
		*ino = (uint64_t)bi.nFileIndexHigh << 32 | bi.nFileIndexLow;
	}
	return ok;
}
/* win/syscall.c: the file a guest descriptor is open on */
bool win_fd_file_id(int fd, uint64_t *fdev, uint64_t *ino);
static bool file_id(int fd, uint64_t *fdev, uint64_t *ino) { return win_fd_file_id(fd, fdev, ino); }
#else
static void mkdir1(const char *p) { mkdir(p, 0755); }
static void unlink1(const char *p) { unlink(p); }
static bool write_node(const char *p, const uint8_t *b, int n, uint64_t *fdev, uint64_t *ino)
{
	int f = open(p, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0666);
	struct stat st;
	bool ok = f >= 0 && write(f, b, (size_t)n) == n && fstat(f, &st) == 0;
	if (f >= 0)
		close(f);
	if (ok) {
		chmod(p, 0666);
		*fdev = (uint64_t)st.st_dev;
		*ino = (uint64_t)st.st_ino;
	}
	return ok;
}
/* the guest's descriptors are the host's here */
static bool file_id(int fd, uint64_t *fdev, uint64_t *ino)
{
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0)
		return false;
	*fdev = (uint64_t)st.st_dev;
	*ino = (uint64_t)st.st_ino;
	return true;
}
#endif

static void mkdirs(void)
{
	char p[1100];
	snprintf(p, sizeof p, "%s", top);
	for (char *s = p + 1; *s; s++)
		if (*s == '/' || *s == '\\') {
			char c = *s;
			*s = 0;
			mkdir1(p);
			*s = c;
		}
	mkdir1(p);
	snprintf(p, sizeof p, "%s/001", top);
	mkdir1(p);
}

int usbfs_add(const struct usbfs_info *info, const struct usbfs_ops *ops, void *h)
{
	if (!info->report_len || info->report_len > MAXREP)
		return -1;
	pthread_mutex_lock(&lock);
	init();
	int i;
	for (i = 0; i < NDEV && (devs[i].used || devs[i].opens); i++)
		;
	if (!top[0] || i == NDEV) {
		pthread_mutex_unlock(&lock);
		return -1;
	}
	struct dev *d = &devs[i];
	memset(d, 0, sizeof *d);
	d->info = *info;
	d->rdesc = malloc(info->report_len);
	memcpy(d->rdesc, info->report_desc, info->report_len);
	d->info.report_desc = d->rdesc;
	d->ops = ops;
	d->h = h;
	snprintf(d->str[1], sizeof d->str[1], "%s", info->manufacturer);
	snprintf(d->str[2], sizeof d->str[2], "%s", info->product_name);
	snprintf(d->str[3], sizeof d->str[3], "%s", info->serial);
	d->numbered = has_ids(d->rdesc, info->report_len);
	build(d);
	/* addresses go up, as Linux's do (1 is the root hub's) */
	d->addr = next_addr;
	next_addr = next_addr >= 127 ? 2 : next_addr + 1;
	mkdirs();
	snprintf(d->path, sizeof d->path, "%s/001/%03d", top, d->addr);
	if (!write_node(d->path, d->desc, 18 + d->cfglen, &d->fdev, &d->ino)) {
		unlink1(d->path);
		free(d->rdesc);
		pthread_mutex_unlock(&lock);
		return -1;
	}
	d->used = true;
	pthread_mutex_unlock(&lock);
	rw_log("usb: %s (%04x:%04x) is /dev/bus/usb/001/%03d, %s speed, reports %d/%d bytes%s",
	       info->product_name[0] ? info->product_name : "a game controller", info->vendor, info->product,
	       d->addr, d->speed == 3 ? "high" : "full", info->max_in, info->max_out, d->numbered ? ", numbered" : "");
	return i;
}

static void free_dev(struct dev *d)
{
	for (int k = 0; k < QLEN; k++)
		free(d->q[k].p), d->q[k].p = NULL;
	free(d->rdesc);
	d->rdesc = NULL;
}

void usbfs_remove(int i)
{
	if (i < 0 || i >= NDEV)
		return;
	pthread_mutex_lock(&lock);
	struct dev *d = &devs[i];
	if (d->used) {
		unlink1(d->path);
		d->used = false;
		d->gone = true;
		/* what's in flight ends, as when a device goes */
		for (int o = 0; o < NOPEN; o++)
			if (opens[o].fd >= 0 && opens[o].dev == i)
				for (int k = 0; k < NURB; k++)
					if (opens[o].u[k].g && !opens[o].u[k].done) {
						opens[o].u[k].done = true;
						opens[o].u[k].status = -LX_ESHUTDOWN;
						opens[o].u[k].actual = 0;
					}
		rw_log("usb: /dev/bus/usb/001/%03d went", d->addr);
		if (!d->opens)
			free_dev(d);
		pthread_cond_broadcast(&reaped);
	}
	pthread_mutex_unlock(&lock);
}

/* complete u with what's next in d's queue; false if nothing's there */
static bool from_queue(struct dev *d, struct urb *u)
{
	if (!d->qn)
		return false;
	struct report *r = &d->q[d->qhead];
	int chunk = r->len - r->off;
	if (chunk > d->mps_in)
		chunk = d->mps_in;
	int n = chunk > (int)u->len ? (int)u->len : chunk;
	u->data = malloc(n > 0 ? (size_t)n : 1);
	memcpy(u->data, r->p + r->off, (size_t)n);
	u->actual = n;
	u->status = n < chunk ? -LX_EOVERFLOW : 0;
	u->done = true;
	r->off += chunk;
	if (r->off >= r->len) {
		free(r->p);
		r->p = NULL;
		d->qhead = (d->qhead + 1) % QLEN;
		d->qn--;
	}
	return true;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* the oldest IN URB waiting on device i and due, or NULL */
static struct urb *waiting(int i)
{
	struct urb *best = NULL;
	uint64_t t = now_ns();
	for (int o = 0; o < NOPEN; o++)
		if (opens[o].fd >= 0 && opens[o].dev == i)
			for (int k = 0; k < NURB; k++) {
				struct urb *u = &opens[o].u[k];
				if (u->g && !u->done && (u->ep & 0x80) && u->due <= t && (!best || (int)(u->seq - best->seq) < 0))
					best = u;
			}
	return best;
}

/* the due URBs answered from the queue (locked) */
static void deliver(int i)
{
	struct urb *u;
	while (devs[i].used && devs[i].qn && (u = waiting(i)))
		from_queue(&devs[i], u);
}

void usbfs_input(int i, const uint8_t *r, int len)
{
	if (i < 0 || i >= NDEV || len <= 0)
		return;
	if (len > MAXREP)
		len = MAXREP;
	pthread_mutex_lock(&lock);
	struct dev *d = &devs[i];
	if (d->used) {
		/* a newer state: it replaces a report not yet begun with the
		   same number (any, when unnumbered) */
		for (int k = 0; k < d->qn; k++) {
			struct report *q = &d->q[(d->qhead + k) % QLEN];
			if (q->off == 0 && (!d->numbered || q->p[0] == r[0])) {
				free(q->p);
				q->p = malloc((size_t)len);
				memcpy(q->p, r, (size_t)len);
				q->len = len;
				goto queued;
			}
		}
		if (d->qn == QLEN) {	/* full: the oldest goes */
			free(d->q[d->qhead].p);
			d->q[d->qhead].p = NULL;
			d->qhead = (d->qhead + 1) % QLEN;
			d->qn--;
		}
		struct report *q = &d->q[(d->qhead + d->qn) % QLEN];
		q->p = malloc((size_t)len);
		memcpy(q->p, r, (size_t)len);
		q->len = len;
		q->off = 0;
		d->qn++;
	queued:
		deliver(i);
		pthread_cond_broadcast(&reaped);
	}
	pthread_mutex_unlock(&lock);
}

/* an open's state goes (locked) */
static void drop(struct open *p)
{
	for (int k = 0; k < NURB; k++)
		free(p->u[k].data), p->u[k].data = NULL;
	devs[p->dev].opens--;
	if (!devs[p->dev].used && !devs[p->dev].opens)
		free_dev(&devs[p->dev]);
	p->fd = -1;
	pthread_cond_broadcast(&reaped);
}

/* fd's open state (locked); NULL if fd isn't a node */
static struct open *open_of(int fd)
{
	uint64_t fdev, ino;
	if (!file_id(fd, &fdev, &ino))
		return NULL;
	int free_o = -1;
	for (int o = 0; o < NOPEN; o++) {
		if (opens[o].fd == fd) {
			if (opens[o].ino == ino && opens[o].fdev == fdev)
				return &opens[o];
			drop(&opens[o]);	/* a reused number: the old state goes */
		}
		if (opens[o].fd < 0 && free_o < 0)
			free_o = o;
	}
	for (int i = 0; i < NDEV; i++)
		if ((devs[i].used || devs[i].gone) && devs[i].ino == ino && devs[i].fdev == fdev) {
			if (free_o < 0)
				return NULL;
			struct open *p = &opens[free_o];
			memset(p, 0, sizeof *p);
			p->fd = fd;
			p->ino = ino;
			p->fdev = fdev;
			p->dev = i;
			devs[i].opens++;
			return p;
		}
	return NULL;
}

void usbfs_closed(int fd)
{
	if (!inited || fd < 0)
		return;
	pthread_mutex_lock(&lock);
	for (int o = 0; o < NOPEN; o++)
		if (opens[o].fd == fd)
			drop(&opens[o]);
	pthread_mutex_unlock(&lock);
}

/* a string descriptor (UTF-16LE) from UTF-8 text */
static int string_desc(const char *s, uint8_t *out, int max)
{
	int n = 2;
	const unsigned char *u = (const unsigned char *)s;
	while (*u && n + 2 <= max && n + 2 <= 255) {
		unsigned c = *u++;
		if (c >= 0xC0 && (*u & 0xC0) == 0x80) {
			int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
			c &= 0x3F >> more;
			while (more-- && (*u & 0xC0) == 0x80)
				c = c << 6 | (*u++ & 0x3F);
		}
		if (c > 0xFFFF)
			c = '?';
		le16(out + n, c);
		n += 2;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

/* a control request: the bytes moved, or -errno (-EPIPE: a stall) */
static int control(struct dev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t length,
		   uint8_t *data)
{
	int type = (rtype >> 5) & 3, to = rtype & 31;
	if (type == 0) {	/* standard */
		switch (req) {
		case 6: {	/* GET_DESCRIPTOR */
			uint8_t t = value >> 8, k = value & 0xff, tmp[300];
			const uint8_t *src = NULL;
			int n = 0;
			if (to == 0 && t == 1)
				src = d->desc, n = 18;
			else if (to == 0 && t == 2 && k == 0)
				src = d->desc + 18, n = d->cfglen;
			else if (to == 0 && t == 3 && k == 0) {
				tmp[0] = 4, tmp[1] = 3;
				le16(tmp + 2, 0x0409);
				src = tmp, n = 4;
			} else if (to == 0 && t == 3 && k >= 1 && k <= 3 && d->str[k][0])
				n = string_desc(d->str[k], tmp, sizeof tmp), src = tmp;
			else if (t == 0x22 && (index & 0xff) == 0)
				src = d->rdesc, n = (int)d->info.report_len;
			else if (t == 0x21 && (index & 0xff) == 0)
				src = d->desc + 18 + 18, n = 9;
			if (!src)
				return -EPIPE;
			if (n > length)
				n = length;
			memcpy(data, src, (size_t)n);
			return n;
		}
		case 0:		/* GET_STATUS */
			if (length < 2)
				return -EPIPE;
			data[0] = data[1] = 0;
			return 2;
		case 8:		/* GET_CONFIGURATION */
			if (length < 1)
				return -EPIPE;
			data[0] = 1;
			return 1;
		case 10:	/* GET_INTERFACE */
			if (length < 1)
				return -EPIPE;
			data[0] = 0;
			return 1;
		case 1: case 3: case 9: case 11:	/* CLEAR_ and SET_FEATURE, SET_CONFIGURATION, SET_INTERFACE */
			return 0;
		}
		return -EPIPE;
	}
	if (type == 1 && to == 1 && (index & 0xff) == 0) {	/* HID's class requests, to the interface */
		int rt = value >> 8, id = value & 0xff;
		switch (req) {
		case 1:		/* GET_REPORT */
			if (!d->ops || !d->ops->get_report)
				return -EPIPE;
			return d->ops->get_report(d->h, rt, id, data, length);
		case 9:		/* SET_REPORT */
			if (!d->ops || !d->ops->set_report)
				return -EPIPE;
			return d->ops->set_report(d->h, rt, id, data, length);
		case 2:		/* GET_IDLE */
			if (length < 1)
				return -EPIPE;
			data[0] = 0;
			return 1;
		case 3:		/* GET_PROTOCOL: the report protocol */
			if (length < 1)
				return -EPIPE;
			data[0] = 1;
			return 1;
		case 10: case 11:	/* SET_IDLE, SET_PROTOCOL */
			return 0;
		}
	}
	return -EPIPE;
}

/* the oldest done URB of p, or NULL */
static struct urb *done_urb(struct open *p)
{
	struct urb *best = NULL;
	for (int k = 0; k < NURB; k++) {
		struct urb *u = &p->u[k];
		if (u->g && u->done && (!best || (int)(u->seq - best->seq) < 0))
			best = u;
	}
	return best;
}

/* the guest's URB, now done: status, length and data, and its address to
   the guest (at arg) */
static int64_t give(struct urb *u, gaddr arg)
{
	int32_t st = u->status, act = u->actual;
	if ((u->ep & 0x80) && act > 0 && u->data && !(mem_ok(u->buf, (uint32_t)act, true) && (mem_copy_out(u->buf, u->data, (uint32_t)act), true)))
		st = -EFAULT, act = 0;
	free(u->data);
	u->data = NULL;
	gaddr g = u->g;
	u->g = 0;
	if (!mem_ok(g, URB_SIZE, true) || !mem_ok(arg, 4, true))
		return -EFAULT;
	mem_copy_out(g + URB_STATUS, &st, 4);
	mem_copy_out(g + URB_ACTUAL, &act, 4);
	mem_copy_out(arg, &g, 4);
	return 0;
}

bool usbfs_ioctl(int fd, uint32_t cmd, gaddr arg, int64_t *res)
{
	if (!inited || ((cmd >> 8) & 0xff) != 'U')
		return false;
	pthread_mutex_lock(&lock);
	struct open *p = open_of(fd);
	if (!p) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	struct dev *d = &devs[p->dev];
	int64_t r = -ENOTTY;
	uint32_t nr = cmd & 0xff;
	if (!d->used && nr != U_DISCARDURB && nr != U_REAPURB && nr != U_REAPURBNDELAY) {
		pthread_mutex_unlock(&lock);
		*res = -ENODEV;
		return true;
	}
	switch (nr) {
	case U_CONTROL: {
		struct { uint8_t rtype, req; uint16_t value, index, length; uint32_t timeout, data; } c;
		if (!mem_ok(arg, 16, false)) {
			r = -EFAULT;
			break;
		}
		mem_copy_in(&c, arg, 16);
		static uint8_t buf[65536];
		bool in = c.rtype & 0x80;
		if (c.length && !mem_ok(c.data, c.length, in)) {
			r = -EFAULT;
			break;
		}
		if (!in && c.length)
			mem_copy_in(buf, c.data, c.length);
		/* (unlocked: Get and Set Report wait for the device; this open
		   keeps the device's record) */
		struct dev copy = *d;
		pthread_mutex_unlock(&lock);
		int n = control(&copy, c.rtype, c.req, c.value, c.index, c.length, buf);
		pthread_mutex_lock(&lock);
		if (n > 0 && in)
			mem_copy_out(c.data, buf, (uint32_t)n);
		r = n;
		static int logged;
		if (rw_getenv("RUNWAY_HID_LOG") && logged++ < 40)
			rw_log("usb: control %02x %02x %04x %04x %u: %d", c.rtype, c.req, c.value, c.index, c.length, n);
		break;
	}
	case U_SUBMITURB: {
		uint8_t u32[URB_SIZE];
		if (!mem_ok(arg, URB_SIZE, true)) {
			r = -EFAULT;
			break;
		}
		mem_copy_in(u32, arg, URB_SIZE);
		int type = u32[0], ep = u32[1];
		uint32_t buf, len, signr;
		memcpy(&buf, u32 + URB_BUFFER, 4);
		memcpy(&len, u32 + URB_LENGTH, 4);
		memcpy(&signr, u32 + URB_SIGNR, 4);
		if ((type != URB_INTERRUPT && type != URB_BULK) || (ep != 0x81 && !(ep == 0x02 && d->mps_out))) {
			r = -EINVAL;
			break;
		}
		if (len > 65536 || (len && !mem_ok(buf, len, ep & 0x80))) {
			r = -EFAULT;
			break;
		}
		int k;
		for (k = 0; k < NURB && p->u[k].g; k++)
			;
		if (k == NURB) {
			r = -ENOMEM;
			break;
		}
		struct urb *u = &p->u[k];
		memset(u, 0, sizeof *u);
		u->g = arg;
		u->dev = p->dev;
		u->ep = ep;
		u->len = len;
		u->buf = buf;
		u->seq = ++p->seq;
		u->due = now_ns() + INTERVAL_MS * 1000000ull;
		int32_t st = -LX_EINPROGRESS, zero = 0;
		mem_copy_out(arg + URB_STATUS, &st, 4);
		mem_copy_out(arg + URB_ACTUAL, &zero, 4);
		if (!(ep & 0x80)) {
			/* an output report, as it would go over the OUT endpoint */
			uint8_t *out = malloc(len ? len : 1);
			mem_copy_in(out, buf, len);
			const struct usbfs_ops *ops = d->ops;
			void *h = d->h;
			int id = d->numbered && len ? out[0] : 0;
			pthread_mutex_unlock(&lock);
			int n = ops && ops->set_report ? ops->set_report(h, 2, id, out, (int)len) : -EPIPE;
			pthread_mutex_lock(&lock);
			free(out);
			if (u->g == arg && !u->done) {
				u->done = true;
				u->status = n < 0 ? n : 0;
				u->actual = n < 0 ? 0 : (int)len;
			}
		}
		r = 0;
		break;
	}
	case U_DISCARDURB:
		r = -EINVAL;
		for (int k = 0; k < NURB; k++)
			if (p->u[k].g == arg) {
				if (!p->u[k].done) {
					p->u[k].done = true;
					p->u[k].status = -ENOENT;
					p->u[k].actual = 0;
				}
				r = 0;
			}
		break;
	case U_REAPURB:
	case U_REAPURBNDELAY: {
		struct urb *u;
		deliver(p->dev);
		while (!(u = done_urb(p))) {
			bool any = false;
			for (int k = 0; k < NURB; k++)
				any |= p->u[k].g != 0;
			if (!d->used && !any) {
				r = -ENODEV;
				goto out;
			}
			if (nr == U_REAPURBNDELAY) {
				r = -EAGAIN;
				goto out;
			}
			/* (URBs come due without a signal: look again each ms) */
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 1000000;
			if (ts.tv_nsec >= 1000000000)
				ts.tv_sec++, ts.tv_nsec -= 1000000000;
			pthread_cond_timedwait(&reaped, &lock, &ts);
			deliver(p->dev);
			if (p->fd != fd) {
				r = -EBADF;
				goto out;
			}
		}
		r = give(u, arg);
		break;
	}
	case U_CLAIMINTERFACE:
	case U_RELEASEINTERFACE: {
		uint32_t i;
		if (!mem_ok(arg, 4, false)) {
			r = -EFAULT;
			break;
		}
		mem_copy_in(&i, arg, 4);
		if (i != 0) {
			r = -EINVAL;
			break;
		}
		if (nr == U_CLAIMINTERFACE)
			p->claimed |= 1;
		else
			p->claimed &= ~1u;
		r = 0;
		break;
	}
	case U_SETINTERFACE: {
		uint32_t si[2];
		if (!mem_ok(arg, 8, false)) {
			r = -EFAULT;
			break;
		}
		mem_copy_in(si, arg, 8);
		r = si[0] == 0 && si[1] == 0 ? 0 : -EINVAL;
		break;
	}
	case U_SETCONFIGURATION: {
		uint32_t c;
		if (!mem_ok(arg, 4, false)) {
			r = -EFAULT;
			break;
		}
		mem_copy_in(&c, arg, 4);
		r = c == 1 ? 0 : -EINVAL;
		break;
	}
	case U_GETDRIVER:
		r = -ENODATA;
		break;
	case U_CONNECTINFO: {
		uint32_t ci[2] = { (uint32_t)d->addr, 0 };
		r = mem_ok(arg, 8, true) ? (mem_copy_out(arg, ci, 8), 0) : -EFAULT;
		break;
	}
	case U_RESET:
	case U_CLEAR_HALT:
		r = 0;
		break;
	case U_GET_CAPABILITIES: {
		uint32_t caps = 0;
		r = mem_ok(arg, 4, true) ? (mem_copy_out(arg, &caps, 4), 0) : -EFAULT;
		break;
	}
	case U_GET_SPEED:
		r = d->speed;
		break;
	}
out:
	pthread_mutex_unlock(&lock);
	*res = r;
	return true;
}
