/*
 * hid.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway: the Mac's game controllers, from macOS's IOHIDManager, as USB
 * devices in Linux's usbfs (usbfs.c), for RISC OS on Linux's USBDriver and
 * RISC OS's own USB joystick drivers.
 *
 * USB game pads and joysticks the Mac sees as HID devices (Generic
 * Desktop joystick 4, game pad 5, multi-axis controller 8) are
 * given with their own report descriptor, vendor, product and strings;
 * their input reports go to RISC OS as the interrupt IN endpoint's, and
 * output and feature reports go back to the device. macOS keeps its own
 * hold on the device (it can't be taken from its HID driver), so this is
 * the device as HID describes it, not its USB descriptors.
 *
 * Bluetooth pads are left out, as RISC OS on Linux leaves them out
 * (RUNWAY_HID_ALL=1 lets them through, for trying).
 *
 * RUNWAY_HID_FAKE=1 adds a made-up game pad for tests (hid_fake.c).
 *
 * Off unless RUNWAY_HID=1 (or RUNWAY_HID_FAKE=1). RoMac's launcher sets it
 * (RUNWAY_HID=0 there turns pads off for one run); RoWin has them on
 * without it (win/hid.c).
 */
#include "runway.h"
#include "usbfs.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NDEV 8

struct hiddev {
	IOHIDDeviceRef dev;	/* NULL: free */
	int usb;		/* usbfs's number */
	uint8_t *inbuf;
	int max_in;
};

static struct hiddev devs[NDEV];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool started, logging;

static int prop_int(IOHIDDeviceRef d, CFStringRef key, int def)
{
	CFTypeRef v = IOHIDDeviceGetProperty(d, key);
	int n = def;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		CFNumberGetValue(v, kCFNumberIntType, &n);
	return n;
}

static void prop_str(IOHIDDeviceRef d, CFStringRef key, char *out, size_t n)
{
	CFTypeRef v = IOHIDDeviceGetProperty(d, key);
	out[0] = 0;
	if (v && CFGetTypeID(v) == CFStringGetTypeID())
		CFStringGetCString(v, out, (CFIndex)n, kCFStringEncodingUTF8);
}

static void input(void *ctx, IOReturn res, void *sender, IOHIDReportType type, uint32_t id, uint8_t *r, CFIndex len)
{
	struct hiddev *h = ctx;
	(void)res, (void)sender, (void)type, (void)id;
	static int seen;
	if (logging && seen++ < 4)
		rw_log("hid: report %u (%ld bytes) from macOS", id, (long)len);
	usbfs_input(h->usb, r, (int)len);
}

/* usbfs's requests for reports: IOKit takes a numbered report with its
   number first, as USB does, and an unnumbered one as it is */
static IOReturn retained(void *ctx, IOHIDDeviceRef *d)
{
	pthread_mutex_lock(&lock);
	*d = ((struct hiddev *)ctx)->dev;
	if (*d)
		CFRetain(*d);
	pthread_mutex_unlock(&lock);
	return *d ? kIOReturnSuccess : kIOReturnNotAttached;
}

static IOHIDReportType kind(int type)
{
	return type == 1 ? kIOHIDReportTypeInput : type == 2 ? kIOHIDReportTypeOutput : kIOHIDReportTypeFeature;
}

static int get_report(void *ctx, int type, int id, uint8_t *buf, int len)
{
	IOHIDDeviceRef d;
	if (retained(ctx, &d) || type < 1 || type > 3)
		return -EPIPE;
	CFIndex n = len;
	IOReturn e = IOHIDDeviceGetReport(d, kind(type), id, buf, &n);
	CFRelease(d);
	if (logging && e)
		rw_log("hid: get report %d/%d failed: %#x", type, id, e);
	return e ? -EPIPE : (int)n;
}

static int set_report(void *ctx, int type, int id, const uint8_t *buf, int len)
{
	IOHIDDeviceRef d;
	if (retained(ctx, &d) || type < 1 || type > 3)
		return -EPIPE;
	IOReturn e = IOHIDDeviceSetReport(d, kind(type), id, buf, len);
	CFRelease(d);
	if (logging && e)
		rw_log("hid: set report %d/%d (%d bytes) failed: %#x", type, id, len, e);
	return e ? -EPIPE : len;
}

static const struct usbfs_ops ops = { get_report, set_report };

static void added(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef d)
{
	(void)ctx, (void)res, (void)sender;
	pthread_mutex_lock(&lock);
	int i;
	for (i = 0; i < NDEV; i++)
		if (devs[i].dev == d) {
			pthread_mutex_unlock(&lock);
			return;
		}
	for (i = 0; i < NDEV && devs[i].dev; i++)
		;
	pthread_mutex_unlock(&lock);
	CFTypeRef desc = IOHIDDeviceGetProperty(d, CFSTR(kIOHIDReportDescriptorKey));
	if (i == NDEV || !desc || CFGetTypeID(desc) != CFDataGetTypeID())
		return;
	struct usbfs_info in;
	memset(&in, 0, sizeof in);
	in.report_desc = CFDataGetBytePtr(desc);
	in.report_len = (uint32_t)CFDataGetLength(desc);
	in.vendor = (uint16_t)prop_int(d, CFSTR(kIOHIDVendorIDKey), 0);
	in.product = (uint16_t)prop_int(d, CFSTR(kIOHIDProductIDKey), 0);
	in.release = (uint16_t)prop_int(d, CFSTR(kIOHIDVersionNumberKey), 0x100);
	prop_str(d, CFSTR(kIOHIDManufacturerKey), in.manufacturer, sizeof in.manufacturer);
	prop_str(d, CFSTR(kIOHIDProductKey), in.product_name, sizeof in.product_name);
	prop_str(d, CFSTR(kIOHIDSerialNumberKey), in.serial, sizeof in.serial);
	in.max_in = prop_int(d, CFSTR(kIOHIDMaxInputReportSizeKey), 64);
	in.max_out = prop_int(d, CFSTR(kIOHIDMaxOutputReportSizeKey), 0);
	if (in.max_in < 1 || in.max_in > 4096)
		in.max_in = 64;
	if (in.max_out < 0 || in.max_out > 4096)
		in.max_out = 0;
	char transport[32];
	prop_str(d, CFSTR(kIOHIDTransportKey), transport, sizeof transport);
	/* USB pads only, as RISC OS on Linux gives RISC OS (its rol-usbd takes
	   USB devices; a Bluetooth pad stays Linux's): RUNWAY_HID_ALL=1 lets
	   others through, for trying them */
	const char *all = rw_getenv("RUNWAY_HID_ALL");
	if (strcmp(transport, "USB") && !(all && *all && strcmp(all, "0"))) {
		rw_log("hid: %s (%s) left out: only USB pads are given to RISC OS",
		       in.product_name[0] ? in.product_name : "a game controller", transport[0] ? transport : "?");
		return;
	}
	pthread_mutex_lock(&lock);
	struct hiddev *h = &devs[i];
	h->dev = d;
	CFRetain(d);
	h->max_in = in.max_in;
	h->inbuf = malloc((size_t)h->max_in);
	h->usb = usbfs_add(&in, &ops, h);
	if (h->usb < 0) {
		CFRelease(d);
		free(h->inbuf);
		h->dev = NULL;
		pthread_mutex_unlock(&lock);
		rw_log("hid: %s can't be given to RISC OS", in.product_name);
		return;
	}
	IOHIDDeviceRegisterInputReportCallback(d, h->inbuf, h->max_in, input, h);
	pthread_mutex_unlock(&lock);
	rw_log("hid: %s (%s) given to RISC OS", in.product_name[0] ? in.product_name : "a game controller",
	       transport[0] ? transport : "?");
}

static void removed(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef d)
{
	(void)ctx, (void)res, (void)sender;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < NDEV; i++)
		if (devs[i].dev == d) {
			IOHIDDeviceRegisterInputReportCallback(d, devs[i].inbuf, devs[i].max_in, NULL, NULL);
			usbfs_remove(devs[i].usb);
			CFRelease(d);
			/* (the buffer stays: IOKit may still be finishing a report) */
			devs[i].dev = NULL;
		}
	pthread_mutex_unlock(&lock);
}

static CFDictionaryRef usage(int page, int use)
{
	CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &use);
	const void *k[] = { CFSTR(kIOHIDDeviceUsagePageKey), CFSTR(kIOHIDDeviceUsageKey) }, *v[] = { p, u };
	CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFRelease(p);
	CFRelease(u);
	return d;
}

static void *hid_thread(void *arg)
{
	(void)arg;
	pthread_setname_np("runway-hid");
	IOHIDManagerRef m = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
	const void *match[] = { usage(1, 4), usage(1, 5), usage(1, 8) };
	CFArrayRef ma = CFArrayCreate(NULL, match, 3, &kCFTypeArrayCallBacks);
	IOHIDManagerSetDeviceMatchingMultiple(m, ma);
	IOHIDManagerRegisterDeviceMatchingCallback(m, added, NULL);
	IOHIDManagerRegisterDeviceRemovalCallback(m, removed, NULL);
	IOHIDManagerScheduleWithRunLoop(m, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
	IOReturn e = IOHIDManagerOpen(m, kIOHIDOptionsTypeNone);
	if (e)
		rw_log("hid: game controllers can't be read (%#x)", e);
	for (;;)
		CFRunLoopRun();
	return NULL;
}

/* at start: watch for game controllers. Off unless RUNWAY_HID is set (RoMac's
   launcher sets it) */
void hid_start(void)
{
	const char *on = rw_getenv("RUNWAY_HID"), *fake = rw_getenv("RUNWAY_HID_FAKE");
	bool real = on && *on && strcmp(on, "0");
	bool made = fake && *fake && strcmp(fake, "0");
	if (started || (!real && !made))
		return;
	started = true;
	logging = rw_getenv("RUNWAY_HID_LOG") != NULL;
	pthread_t t;
	if (real) {
		pthread_create(&t, NULL, hid_thread, NULL);
		pthread_detach(t);
	}
	if (made)
		hid_fake_start();
}
