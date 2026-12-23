/*
 * hid_fake.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway: a made-up game pad for tests (RUNWAY_HID_FAKE=1), as a USB
 * device in Linux's usbfs (usbfs.c), on the Mac and on Windows: two sticks,
 * a hat and twelve buttons; its X axis sweeps and its first button goes
 * down and up each second. RUNWAY_HID_FAKE=hat instead steps its hat
 * round (0 up, 1 up-right ... 7 up-left, 8 centred), a step a second,
 * sticks centred, for testing D-pads.
 */
#include "runway.h"
#include "usbfs.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const uint8_t fake_desc[] = {
	0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,		/* Generic Desktop, Game Pad, Application */
	0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x04,	/* 0-255, 4 bytes */
	0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x81, 0x02,	/* X Y Z Rz */
	0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01,	/* Hat 0-7, 0-315 */
	0x65, 0x14, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,	/* degrees, 4 bits, null state */
	0x65, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x0C,	/* Buttons 1-12 */
	0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0C, 0x81, 0x02,
	0xC0,
};

static int fake_get(void *h, int type, int id, uint8_t *buf, int len)
{
	(void)h, (void)id;
	if (type != 1 || len < 6)
		return -EPIPE;
	static const uint8_t idle[6] = { 128, 128, 128, 128, 0x08, 0 };
	memcpy(buf, idle, 6);
	return 6;
}

static int fake_set(void *h, int type, int id, const uint8_t *buf, int len)
{
	(void)h, (void)type, (void)id, (void)buf;
	return len;
}

static const struct usbfs_ops fake_ops = { fake_get, fake_set };

static void *fake_thread(void *arg)
{
	(void)arg;
	struct usbfs_info in;
	memset(&in, 0, sizeof in);
	in.vendor = 0x1209;	/* pid.codes' test range */
	in.product = 0x0001;
	in.release = 0x0100;
	snprintf(in.manufacturer, sizeof in.manufacturer, "Runway");
	snprintf(in.product_name, sizeof in.product_name, "Runway test pad");
	in.report_desc = fake_desc;
	in.report_len = sizeof fake_desc;
	in.max_in = 6;
	int n = -1;
	for (int tries = 0; n < 0 && tries < 600; tries++) {
		n = usbfs_add(&in, &fake_ops, NULL);
		if (n < 0)
			usleep(100000);	/* (until the guest's root folder is there) */
	}
	if (n < 0)
		return NULL;
	const char *mode = rw_getenv("RUNWAY_HID_FAKE");
	bool hat = mode && !strcmp(mode, "hat");
	for (unsigned t = 0;; t++) {
		/* X Y Z Rz, the hat (8: centred) with buttons 1-4 above it, 5-12 */
		uint8_t r[6] = { (uint8_t)(t * 8), 128, 128, 128, 0x08, 0 };
		if (hat) {
			r[0] = 128;
			r[4] = (uint8_t)(t / 10 % 9);
		} else if ((t / 10) & 1)
			r[4] |= 0x10;	/* button 1 */
		usbfs_input(n, r, 6);
		usleep(100000);
	}
	return NULL;
}

void hid_fake_start(void)
{
	pthread_t t;
	pthread_create(&t, NULL, fake_thread, NULL);
	pthread_detach(t);
}
