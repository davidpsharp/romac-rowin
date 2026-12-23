/*
 * usbfs.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway: game controllers as USB devices in Linux's usbfs (usbfs.c), for
 * RISC OS on Linux's USBDriver. The host's side (mac/hid.c) adds each
 * controller with its report descriptor, and passes on its input reports.
 */
#ifndef USBFS_H
#define USBFS_H

#include <stdbool.h>
#include <stdint.h>

struct usbfs_info {
	uint16_t vendor, product, release;
	char manufacturer[64], product_name[64], serial[64];
	const uint8_t *report_desc;	/* copied */
	uint32_t report_len;
	int max_in, max_out;		/* the largest input and output reports (with the number, if numbered) */
};

/* A report as it goes over USB: when the device numbers its reports, id is
   the number and buf starts with it; otherwise id is 0 and buf is the
   report. type: 1 input, 2 output, 3 feature. The bytes moved, or -errno
   (-EPIPE: the device refused). Called from the guest's thread. */
struct usbfs_ops {
	int (*get_report)(void *h, int type, int id, uint8_t *buf, int len);
	int (*set_report)(void *h, int type, int id, const uint8_t *buf, int len);
};

void usbfs_dir(const char *host_dir);	/* the host folder that is the guest's /dev/bus/usb */
int usbfs_add(const struct usbfs_info *info, const struct usbfs_ops *ops, void *h);	/* its number, or -1 */
void usbfs_input(int dev, const uint8_t *report, int len);	/* an input report (any thread) */
void usbfs_remove(int dev);

/* hid_fake.c: the made-up pad (RUNWAY_HID_FAKE=1) */
void hid_fake_start(void);

/* mac/syscall.c, win/syscall.c: usbfs's ioctls ('U') on a node; false if fd isn't one */
bool usbfs_ioctl(int fd, uint32_t cmd, uint32_t arg, int64_t *res);
void usbfs_closed(int fd);

#endif
