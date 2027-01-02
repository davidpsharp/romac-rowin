/*
 * kvm.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RoWin's front end: RISC OS's screen, keyboard and mouse over SocketKVM
 * (Timothy Baldwin's protocol, Apache-2.0; message numbers as in
 * SocketKVM_Protocol.h), inside RoWin: in a window, or headless with
 * screenshots, and scripted input for tests. After tools/runway-headless.c
 * (MIT), which runs RISC OS as a child with a socket pair; here the pair is
 * in-process (win/syscall.c's K_SEQ), and the screen's memfd arrives as the
 * object itself.
 *
 *   RUNWAY_WINDOW=1              the window (GDI; RISC OS's pointer is Windows's);
 *                                Alt-Enter full screen; its place, size and
 *                                full screen kept in HKCU\\Software\\RoWin;
 *                                =quiet: shown without taking the keyboard,
 *                                nothing kept (tests)
 *   RUNWAY_HEADLESS=DIR          screenshots to DIR (shot-NNN.ppm, last.ppm);
 *                                headless unless RUNWAY_WINDOW is on too
 *   RUNWAY_HEADLESS_SCRIPT=FILE  input, as runway-headless's -e: "SECS key N",
 *                                "SECS down N", "SECS up N" (held keys),
 *                                "SECS move X Y", "SECS click X Y B",
 *                                "SECS shot NAME", "SECS quit"; and with the
 *                                window "SECS wshot NAME", what it shows
 *   RUNWAY_HEADLESS_INTERVAL=S   seconds between numbered shots (default 10
 *                                headless, 0 with the window)
 *   RUNWAY_HEADLESS_SECS=S       stop after S seconds (default 50 headless;
 *                                with the window, 0: never)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#if defined(__x86_64__) || defined(__i386__)
#include <intrin.h>
#endif
#include <windowsx.h>
#include <shellapi.h>
#include <commctrl.h>
#include <richedit.h>
#include <dwmapi.h>
#include "host.h"
#include "win.h"
#include "../discs.h"
#include "display.h"
#include "appupdate_win.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { R_MOUSE = 0, R_KEYDOWN = 1, R_KEYUP = 2, R_MODE_SYNC = 3, R_RESIZE = 4, R_VERSION = 6, R_MOUSE_REL = 7 };
enum { C_MODE_CHANGE = 0, C_SET_PALETTE = 1, C_POINTER = 2, C_VERSION = 6, C_ACTIVESCREEN = 7, C_STARTSCREEN = 8,
       C_LEDS = 9, C_POINTER_POS = 10 };
/* RISC OS's keyboard LEDs (C_LEDS: bit 0 Caps Lock, 1 Num Lock), -1 until it
   says; and its pointer (protocol 3): whether it's on (off while a game has
   it hidden), its active point, and where it is (sent while it's on). As
   RoMac's: see "the mouse for games" */
static volatile int ro_leds = -1;
static volatile bool leds_pending;
static double leds_sent;
static volatile int ro_ptr_shown = 1, ro_ptr_ax, ro_ptr_ay, ro_ptr_x = -1, ro_ptr_y = -1;
static volatile LONG force_draw = 1;	/* draw the next frame even if RISC OS's screen is the same */
struct report { int32_t reason; uint32_t a, b, c; };

static struct seqend *kvm;
static void *screen_obj;
static int width, height, log2bpp = -1, row_bytes;
static uint32_t modeflags, palette[256], start_addr, active_addr;
static int have_start, have_active;
static char outdir[1024];
static pthread_mutex_t scr_lock = PTHREAD_MUTEX_INITIALIZER;	/* the above, between the threads */
static HWND hwnd;
#define WM_ROWIN_MODE (WM_APP + 1)
#define WM_ROWIN_FULL (WM_APP + 2)
#define WM_ROWIN_INTEG (WM_APP + 3)	/* a test's event for win/integ.c */
#define WM_ROWIN_TEST (WM_APP + 4)	/* a test's "restart" (1) or "hidden N" (2) */
#define WM_ROWIN_UPDATE (WM_APP + 5)	/* win/appupdate.c's answers */
/* the menu bar's commands */
#define IDM_FULL 0x1010
#define IDM_SHELL_PS 0x1020	/* RiSH's shell: PowerShell (win/cmd.c reads RiSHShell) */
#define IDM_SHELL_CMD 0x1030	/* or Command Prompt */
#define IDM_QUIT 0x1040
#define IDM_STATUS 0x1050	/* Show Status Bar */
#define IDM_LOG 0x1060		/* Show RoWin's Log */
#define IDM_ABOUT 0x1070
#define IDM_RESTART 0x1080	/* Restart RISC OS… */
#define IDM_BUTTONS 0x1090	/* RISC OS Mouse Button Order */
#define IDM_CONFIRM 0x10A0	/* Confirm Before Quitting */
#define IDM_HIDDEN 0x10C0	/* Show Hidden Windows Files */
#define IDM_UNTESTED 0x10D0	/* Allow Untested RISC OS Updates */
#define IDM_REPORT 0x10E0	/* Report a Problem… */
#define IDM_EXTLOG 0x10F0	/* Extended Logging */
#define IDM_STRICT 0x1160	/* Settings > Strict Hardware Mode */
#define IDM_EXACT 0x1170	/* Settings > Exact Instruction Counting */
#define IDM_SHARES 0x1100	/* Show Network Shares on the Icon Bar */
#define IDM_LOCAL 0x1120	/* Show Local Drives on the Icon Bar */
#define IDM_HIDENEW 0x1180	/* Settings > Drives on the Icon Bar > Hide New Drives */
#define IDM_DISC0 0x1200	/* ... and each disc (up to 32) */
#define IDM_HIDEMENU 0x1130	/* Auto-Hide the Menu Bar */
#define IDM_UPDCHECK 0x1140	/* Help > Check for a New Version… */
#define IDM_UPDSTART 0x1150	/* Settings > Check for New Versions at Start */
#define IDM_SCALE0 0x1110	/* View > Screen Scale: as Windows's display setting */
#define IDM_SCALE1 0x1111	/* 1x: each RISC OS pixel one of the screen's */
#define IDM_SCALE2 0x1112	/* 2x */
#define IDM_HIRES 0x1190	/* Settings > High Resolution */
#define STATUS_TIMER 1
#define INTEG_TIMER 2	/* win/integ.c's polling */
#define UPDATE_TIMER 9	/* the check for a new version, a little after the start */
static bool full;		/* full screen */
static bool hide_menu;		/* Auto-Hide the Menu Bar (HideMenuBar) */
static void strip_hide(void);
static bool remember;		/* the window's place is kept (not for tests) */
static WINDOWPLACEMENT pre_full;	/* where it was before full screen */
static HMENU menubar;		/* (taken away in full screen) */
static HMENU disc_menu;		/* Settings > Drives on the Icon Bar (filled in as it opens) */
static struct media_disc menu_discs[32];
static int nmenu_discs;
static bool show_status = true;	/* the status bar (StatusBar setting) */
/* the Settings menu's, as RoMac's (HKCU\\Software\\RoWin) */
static bool ro_order = true;	/* RISCOSButtonOrder: middle Menu, right Adjust */
static bool confirm_quit = true;	/* ConfirmQuit */
static bool show_hidden;		/* ShowHiddenFiles */
static bool show_shares = true;		/* ShowNetworkShares */
static bool show_local = true;		/* ShowLocalDrives */
static volatile double hint_until;	/* full screen's "how to leave" shown until then */
const char *win_engine = "native JIT";	/* Tarmac's engine, for the status bar (main.c) */
static volatile LONG paint_frames;	/* frames drawn, for the status bar */

static volatile uint64_t last_input;	/* when RISC OS was last sent a key or a move */

static void send_report(int reason, uint32_t a, uint32_t b, uint32_t c)
{
	struct report r = { reason, a, b, c };
	if (reason != R_MODE_SYNC && reason != R_VERSION)
		last_input = win_clock_ns(1);
	win_seq_send(kvm, &r, sizeof r);
}

/* one message from RISC OS */
static void message(const uint32_t *w, ssize_t n)
{
	if (n < 4)
		return;
	pthread_mutex_lock(&scr_lock);
	switch ((int32_t)w[0]) {
	case C_MODE_CHANGE: {
		int extra = 0;
		log2bpp = (int)w[2];
		width = (int)w[6];
		height = (int)w[12];
		modeflags = 0;
		for (int k = 17; k + 1 < 80 && w[k] != 0xFFFFFFFFu; k += 2)
			switch (w[k]) {
			case 14: extra = (int)w[k + 1]; break;
			case 16: modeflags = w[k + 1]; break;
			}
		row_bytes = ((width << log2bpp) >> 3) + extra;
		rw_log("screen: mode %dx%d, %d bpp, flags &%x", width, height, 1 << log2bpp, modeflags);
		send_report(R_MODE_SYNC, 0, 0, 0);
		force_draw = 1;
		if (hwnd)
			PostMessageW(hwnd, WM_ROWIN_MODE, 0, 0);
		break;
	}
	case C_SET_PALETTE:
		if (w[3] == 0 && w[2] < 256)
			palette[w[2]] = w[1] >> 8;	/* 0x00BBGGRR */
		break;
	case C_VERSION:
		/* 3: we take relative moves (R_MOUSE_REL) and want the LEDs
		   (2), and the pointer's position and when it goes off (3), and
		   draw 2, 4 and 16 colours (4), offered from 5.31-46 */
		send_report(R_VERSION, 4, 0, 0);
		break;
	case C_POINTER:	/* width, height, active x, y; visible */
		if (n >= 9) {
			if ((w[1] >> 8) & 0xFF) {
				ro_ptr_ax = (int)((w[1] >> 16) & 0xFF);
				ro_ptr_ay = (int)(w[1] >> 24);
			}
			ro_ptr_shown = (w[2] & 0xFF) != 0;
			if (rw_getenv("RUNWAY_POINTER_LOG"))
				rw_log("window: RISC OS's pointer %s", ro_ptr_shown ? "on" : "off");
		}
		break;
	case C_POINTER_POS:	/* its top left: the active point added */
		if (n >= 12) {
			ro_ptr_x = (int32_t)w[1] + ro_ptr_ax;
			ro_ptr_y = (int32_t)w[2] + ro_ptr_ay;
			ro_ptr_shown = 1;
		}
		break;
	case C_LEDS:
		ro_leds = (int)(w[1] & 7);
		leds_pending = false;
		if (rw_getenv("RUNWAY_LED_LOG"))
			rw_log("window: RISC OS's LEDs %d (Caps %s, Num %s)", ro_leds, ro_leds & 1 ? "on" : "off",
			       ro_leds & 2 ? "on" : "off");
		break;
	case C_ACTIVESCREEN:
		active_addr = w[1];
		have_active = 1;
		break;
	case C_STARTSCREEN:
		start_addr = w[1];
		have_start = 1;
		break;
	}
	pthread_mutex_unlock(&scr_lock);
}

/* Changed-area drawing, as RoMac's: screen_changed() compares RISC OS's
   screen with its copy (raw) row by row, narrowing each changed row to its
   changed bytes, copies only those, and adds the changed rectangle to pend;
   the frame thread's draw converts only pend from raw into the picture, and
   blits only it when the picture is a whole-number scale of the screen.
   WM_PAINT and shots draw it all. RUNWAY_FULL_FRAMES=1: the whole screen
   each time something changes (for comparing). */
struct drect { int x0, y0, x1, y1; };	/* pixels, x1 and y1 past the end; empty if x0 >= x1 */
static pthread_mutex_t raw_lock = PTHREAD_MUTEX_INITIALIZER;	/* (taken after scr_lock) */
static uint8_t *raw;
static size_t raw_len;
static int raw_w, raw_h, raw_l2 = -1, raw_rb;
static uint32_t raw_mf, raw_pal[256];
static struct drect pend;

/* The way before changed-area drawing (0.1 releases), to fall back on: the
   whole screen converted and drawn whenever anything changed. On with
   RUNWAY_CLASSIC_SCREEN=1, or the DWORD HKCU\Software\RoWin
   ClassicScreenUpdates = 1 (read when RoWin starts). */
static bool classic_screen(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = rw_getenv("RUNWAY_CLASSIC_SCREEN");
		DWORD v = 0, sz = sizeof v;
		if (e)
			on = *e && *e != '0';
		else
			on = !RegGetValueW(HKEY_CURRENT_USER, L"Software\\RoWin", L"ClassicScreenUpdates", RRF_RT_REG_DWORD,
					   NULL, &v, &sz) && v;
		if (on)
			rw_log("screen: classic screen updates (the whole screen each time)");
	}
	return on;
}

static void drect_add(struct drect *d, struct drect r)
{
	if (r.x0 >= r.x1 || r.y0 >= r.y1)
		return;
	if (d->x0 >= d->x1 || d->y0 >= d->y1) {
		*d = r;
		return;
	}
	d->x0 = r.x0 < d->x0 ? r.x0 : d->x0;
	d->y0 = r.y0 < d->y0 ? r.y0 : d->y0;
	d->x1 = r.x1 > d->x1 ? r.x1 : d->x1;
	d->y1 = r.y1 > d->y1 ? r.y1 : d->y1;
}

static inline bool eq64(const uint8_t *a, const uint8_t *b)
{
	uint64_t x, y;
	memcpy(&x, a, 8);
	memcpy(&y, b, 8);
	return x == y;
}

/* Has RISC OS's screen changed since the last frame drawn? (Its bytes and
   palette compared with raw, so an unchanged screen isn't converted and
   drawn again at every refresh of the display.) */
static bool screen_changed(void)
{
	pthread_mutex_lock(&scr_lock);
	uint8_t *pixels;
	uint64_t size;
	bool ok = win_obj_view(screen_obj, &pixels, &size) && log2bpp >= 0 && width > 0 && height > 0;
	const uint8_t *base = pixels;
	if (ok && have_start && have_active && active_addr >= start_addr)
		base += active_addr - start_addr;
	size_t len = ok ? (size_t)row_bytes * (size_t)height : 0;
	if (ok && size < (uint64_t)(base - pixels) + len)
		ok = false;
	if (!ok) {
		pthread_mutex_unlock(&scr_lock);
		return true;	/* (drawn black) */
	}
	pthread_mutex_lock(&raw_lock);
	int w = width, h = height, l2 = log2bpp, rb = row_bytes;
	uint32_t mf = modeflags;
	bool full = InterlockedExchange(&force_draw, 0) || !raw || raw_len != len || w != raw_w || h != raw_h ||
		    l2 != raw_l2 || rb != raw_rb || mf != raw_mf || (l2 < 4 && memcmp(palette, raw_pal, sizeof raw_pal));
	bool changed = true;
	if (full) {
		if (raw_len != len) {
			free(raw);
			raw = malloc(len);
			raw_len = raw ? len : 0;
		}
		if (raw)
			memcpy(raw, base, len);
		memcpy(raw_pal, palette, sizeof raw_pal);
		raw_w = w, raw_h = h, raw_l2 = l2, raw_rb = rb, raw_mf = mf;
		drect_add(&pend, (struct drect){0, 0, w, h});
	} else {
		int y0 = -1, y1 = -1;
		size_t bx0 = (size_t)rb, bx1 = 0;
		for (int y = 0; y < h; y++) {
			const uint8_t *a = base + (size_t)y * (size_t)rb, *b = raw + (size_t)y * (size_t)rb;
			if (!memcmp(a, b, (size_t)rb))
				continue;
			if (y0 < 0)
				y0 = y;
			y1 = y;
			size_t l = 0, r = (size_t)rb;
			while (l + 8 <= r && eq64(a + l, b + l))
				l += 8;
			while (r >= l + 8 && eq64(a + r - 8, b + r - 8))
				r -= 8;
			if (l < bx0)
				bx0 = l;
			if (r > bx1)
				bx1 = r;
		}
		if (y0 < 0)
			changed = false;
		else {
			for (int y = y0; y <= y1; y++)
				memcpy(raw + (size_t)y * (size_t)rb + bx0, base + (size_t)y * (size_t)rb + bx0, bx1 - bx0);
			int bpp = 1 << l2;
			int x0 = (int)(bx0 * 8 / (size_t)bpp), x1 = (int)((bx1 * 8 + (size_t)bpp - 1) / (size_t)bpp);
			static int full_frames = -1;
			if (full_frames < 0)
				full_frames = rw_getenv("RUNWAY_FULL_FRAMES") != NULL;
			drect_add(&pend, full_frames || classic_screen() ? (struct drect){0, 0, w, h}
						     : (struct drect){x0, y0, x1 < w ? x1 : w, y1 + 1});
		}
	}
	pthread_mutex_unlock(&raw_lock);
	pthread_mutex_unlock(&scr_lock);
	return changed;
}

/* raw's changes (pend) into the picture *pic (B, G, R, X bytes, top row
   first, grown as needed): *done is what was converted; false if there's
   no screen yet */
static bool frame_update(uint8_t **pic, size_t *cap, int *pw, int *ph, struct drect *done)
{
	pthread_mutex_lock(&raw_lock);
	if (!raw || raw_w <= 0 || raw_h <= 0) {
		pthread_mutex_unlock(&raw_lock);
		return false;
	}
	int w = raw_w, h = raw_h;
	size_t need = (size_t)w * (size_t)h * 4;
	if (*cap < need) {
		free(*pic);
		*pic = malloc(need);
		*cap = *pic ? need : 0;
		pend = (struct drect){0, 0, w, h};
		if (!*pic) {
			pthread_mutex_unlock(&raw_lock);
			return false;
		}
	}
	struct drect d = pend;
	bool rgb = raw_mf & (1u << 14);	/* RGB, not BGR, order */
	for (int y = d.y0; d.x0 < d.x1 && y < d.y1; y++) {
		const uint8_t *row = raw + (size_t)y * (size_t)raw_rb;
		uint8_t *o = *pic + (size_t)y * (size_t)w * 4;
		if (raw_l2 == 5 && rgb) {
			memcpy(o + 4 * d.x0, row + 4 * d.x0, (size_t)(d.x1 - d.x0) * 4);
			continue;
		}
		for (int x = d.x0; x < d.x1; x++) {
			uint32_t r, g, b, p;
			switch (raw_l2) {
			case 5:
				memcpy(&p, row + 4 * x, 4);
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
				break;
			case 4:
				p = (uint32_t)(row[2 * x] | row[2 * x + 1] << 8);
				if (raw_mf & (1u << 12)) {	/* 5-6-5 */
					r = (p & 31) << 3; g = ((p >> 5) & 63) << 2; b = ((p >> 11) & 31) << 3;
				} else {
					r = (p & 31) << 3; g = ((p >> 5) & 31) << 3; b = ((p >> 10) & 31) << 3;
				}
				break;
			default: {
				int bpp = 1 << raw_l2;
				p = (uint32_t)(row[(x * bpp) >> 3] >> ((x * bpp) & 7)) & ((1u << bpp) - 1);
				p = raw_pal[p];
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
			}
			}
			if (rgb) {
				uint32_t t = r; r = b; b = t;
			}
			o[4 * x] = (uint8_t)b;
			o[4 * x + 1] = (uint8_t)g;
			o[4 * x + 2] = (uint8_t)r;
			o[4 * x + 3] = 0;
		}
	}
	pend = (struct drect){0, 0, 0, 0};
	*done = d;
	*pw = w;
	*ph = h;
	pthread_mutex_unlock(&raw_lock);
	return true;
}

/* the screen as B, G, R, X bytes (a Windows DIB's order), top row first,
   in *buf (grown as needed); false if there's none yet */
static bool convert(uint8_t **buf, size_t *cap, int *pw, int *ph)
{
	pthread_mutex_lock(&scr_lock);
	uint8_t *pixels;
	uint64_t size;
	bool ok = win_obj_view(screen_obj, &pixels, &size) && log2bpp >= 0 && width > 0 && height > 0;
	const uint8_t *base = pixels;
	if (ok && have_start && have_active && active_addr >= start_addr)
		base += active_addr - start_addr;
	if (ok && size < (uint64_t)(base - pixels) + (uint64_t)row_bytes * (uint64_t)height)
		ok = false;
	if (!ok) {
		pthread_mutex_unlock(&scr_lock);
		return false;
	}
	size_t need = (size_t)width * (size_t)height * 4;
	if (*cap < need) {
		free(*buf);
		*buf = malloc(need);
		*cap = need;
	}
	bool rgb = modeflags & (1u << 14);	/* RGB, not BGR, order */
	for (int y = 0; y < height; y++) {
		const uint8_t *row = base + (size_t)y * (size_t)row_bytes;
		uint8_t *o = *buf + (size_t)y * (size_t)width * 4;
		if (log2bpp == 5 && rgb) {
			memcpy(o, row, (size_t)width * 4);
			continue;
		}
		for (int x = 0; x < width; x++) {
			uint32_t r, g, b, p;
			switch (log2bpp) {
			case 5:
				memcpy(&p, row + 4 * x, 4);
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
				break;
			case 4:
				p = (uint32_t)(row[2 * x] | row[2 * x + 1] << 8);
				if (modeflags & (1u << 12)) {	/* 5-6-5 */
					r = (p & 31) << 3; g = ((p >> 5) & 63) << 2; b = ((p >> 11) & 31) << 3;
				} else {
					r = (p & 31) << 3; g = ((p >> 5) & 31) << 3; b = ((p >> 10) & 31) << 3;
				}
				break;
			default: {
				int bpp = 1 << log2bpp;
				p = (uint32_t)(row[(x * bpp) >> 3] >> ((x * bpp) & 7)) & ((1u << bpp) - 1);
				p = palette[p];
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
			}
			}
			if (rgb) {
				uint32_t t = r; r = b; b = t;
			}
			o[4 * x] = (uint8_t)b;
			o[4 * x + 1] = (uint8_t)g;
			o[4 * x + 2] = (uint8_t)r;
			o[4 * x + 3] = 0;
		}
	}
	*pw = width;
	*ph = height;
	pthread_mutex_unlock(&scr_lock);
	return true;
}

/* B, G, R, X pixels as a PPM file */
static bool write_ppm(const char *name, const uint8_t *px, int w, int h)
{
	char path[1200], tmp[1210];
	snprintf(path, sizeof path, "%s/%s.ppm", outdir, name);
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return false;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	uint8_t *line = malloc((size_t)w * 3);
	for (int y = 0; y < h; y++) {
		const uint8_t *row = px + (size_t)y * (size_t)w * 4;
		for (int x = 0; x < w; x++) {
			line[3 * x] = row[4 * x + 2];
			line[3 * x + 1] = row[4 * x + 1];
			line[3 * x + 2] = row[4 * x];
		}
		fwrite(line, 3, (size_t)w, f);
	}
	free(line);
	fclose(f);
	remove(path);
	return rename(tmp, path) == 0;
}

static void shot(const char *name)
{
	static uint8_t *buf;
	static size_t cap;
	int w, h;
	if (outdir[0] && convert(&buf, &cap, &w, &h))
		write_ppm(name, buf, w, h);
}

static void draw(HWND h, HDC dc);
static void pshot(const char *name);
static void screen_rect(HWND h, RECT *rc);
static void pic_rect(HWND h, int w, int ht, RECT *r);

/* what the window draws (its client area, drawn again into a bitmap: a
   desktop with no compositor can't give back what's on the screen) */
static void draw_status(HWND h, HDC dc);

/* whole: the client area with the status bar ("wbar"), else the screen */
static void wshot(const char *name, bool whole)
{
	RECT rc;
	if (!hwnd || !outdir[0])
		return;
	if (whole)
		GetClientRect(hwnd, &rc);
	else
		screen_rect(hwnd, &rc);	/* (the screen, without the status bar) */
	if (rc.right <= 0 || rc.bottom <= 0)
		return;
	int w = rc.right, h = rc.bottom;
	BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof bi.bmiHeader, .biWidth = w, .biHeight = -h,
					 .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
	void *px;
	HDC mdc = CreateCompatibleDC(NULL);
	HBITMAP bm = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &px, NULL, 0);
	if (bm) {
		HGDIOBJ old = SelectObject(mdc, bm);
		draw(hwnd, mdc);
		if (whole)
			draw_status(hwnd, mdc);
		GdiFlush();
		write_ppm(name, px, w, h);
		SelectObject(mdc, old);
		DeleteObject(bm);
	}
	DeleteDC(mdc);
}

static void about_shot(const char *name);
static void strip_shot(const char *name);
static void strip_show(void);

struct ev { double t; char what[16]; int a, b, c; char name[64]; };
static struct ev evs[256];
static int nev;
static double interval = 10, total = 50;

static double now(void) { return (double)win_clock_ns(1) / 1e9; }
static int ptr_x, ptr_y;	/* the pointer as last sent, in RISC OS's pixels */

static void *kvm_thread(void *arg)
{
	(void)arg;
	double t0 = now(), last = t0;
	int next = 0, n = 0;
	for (;;) {
		uint32_t w[80];
		void *obj;
		bool gone;
		ssize_t got = win_seq_recv(kvm, w, sizeof w, &obj, 100, &gone);
		if (obj) {
			if (screen_obj)
				win_obj_put(screen_obj);
			screen_obj = obj;
		}
		if (got > 0)
			message(w, got);
		while ((got = win_seq_recv(kvm, w, sizeof w, &obj, 0, &gone)) > 0 || obj) {
			if (obj) {
				if (screen_obj)
					win_obj_put(screen_obj);
				screen_obj = obj;
			}
			if (got > 0)
				message(w, got);
		}
		double t = now();
		while (next < nev && t - t0 >= evs[next].t) {
			struct ev *e = &evs[next++];
			if (!strcmp(e->what, "key")) {
				send_report(R_KEYDOWN, (uint32_t)e->a, 0, 0);
				send_report(R_KEYUP, (uint32_t)e->a, 0, 0);
			} else if (!strcmp(e->what, "down") || !strcmp(e->what, "up")) {
				send_report(e->what[0] == 'd' ? R_KEYDOWN : R_KEYUP, (uint32_t)e->a, 0, 0);
				if (e->what[0] == 'd' && hwnd)
					PostMessageW(hwnd, WM_ROWIN_INTEG, 1, 0);
			} else if (!strcmp(e->what, "dragout") && hwnd)	/* "dragout KEY": as leaving the window */
				PostMessageW(hwnd, WM_ROWIN_INTEG, 2, e->a);
			else if (!strcmp(e->what, "paste") && hwnd)	/* as Ctrl-V */
				PostMessageW(hwnd, WM_ROWIN_INTEG, 3, 0);
			else if (!strcmp(e->what, "move"))
				win_kvm_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b);
			else if (!strcmp(e->what, "click")) {
				win_kvm_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b);
				send_report(R_KEYDOWN, (uint32_t)e->c, 0, 0);
				send_report(R_KEYUP, (uint32_t)e->c, 0, 0);
			} else if (!strcmp(e->what, "shot"))
				shot(e->name);
			else if (!strcmp(e->what, "pshot"))	/* RUNWAY_SHADOW_CHECK's bitmap */
				pshot(e->name);
			else if (!strcmp(e->what, "wshot") || !strcmp(e->what, "wbar"))
				wshot(e->name, e->what[1] == 'b');
			else if (!strcmp(e->what, "full") && hwnd)
				PostMessageW(hwnd, WM_ROWIN_FULL, 0, 0);
			else if (!strcmp(e->what, "quit"))
				total = 1e-9;
			else if (!strcmp(e->what, "restart") && hwnd)	/* as Restart RISC OS, unasked */
				PostMessageW(hwnd, WM_ROWIN_TEST, 1, 0);
			else if (!strcmp(e->what, "hidden") && hwnd)	/* "hidden 0|1": Show Hidden Windows Files, unsaved */
				PostMessageW(hwnd, WM_ROWIN_TEST, 2, e->a);
			else if (!strcmp(e->what, "about") && hwnd)	/* as About RoWin */
				PostMessageW(hwnd, WM_ROWIN_TEST, 3, 0);
			else if (!strcmp(e->what, "ashot"))	/* "ashot NAME": the About window */
				about_shot(e->name);
			else if (!strcmp(e->what, "strip") && hwnd)	/* as the pointer at the top edge */
				PostMessageW(hwnd, WM_ROWIN_TEST, 4, 0);
			else if (!strcmp(e->what, "mshot"))	/* "mshot NAME": the menu strip */
				strip_shot(e->name);
			else if (!strcmp(e->what, "hidemenu") && hwnd)	/* "hidemenu 0|1": the setting, saved */
				PostMessageW(hwnd, WM_ROWIN_TEST, 5, e->a);
			else if (!strcmp(e->what, "scale") && hwnd)	/* "scale 0|1|2": Screen Scale, unsaved */
				PostMessageW(hwnd, WM_ROWIN_TEST, 6, e->a);
			else if (!strcmp(e->what, "hires") && hwnd)	/* "hires 0|1": High Resolution, unsaved */
				PostMessageW(hwnd, WM_ROWIN_TEST, 7, e->a);
			rw_log("screen: %.1fs %s", t - t0, e->what);
		}
		if (interval > 0 && t - last >= interval) {
			char name[32];
			snprintf(name, sizeof name, "shot-%03d", n++);
			shot(name);
			shot("last");
			last = t;
		}
		if (gone || (total > 0 && t - t0 >= total))
			break;
	}
	shot("last");
	rw_log("screen: done after %.1fs", now() - t0);
	if (getenv("TARMAC_EXIT_PROFILE") || getenv("TARMAC_COMPILE_PROFILE") || getenv("TARMAC_FLAT_FAULTS"))
		threads_destroy_for_profile(3);
	fflush(NULL);
	_exit(0);
	return NULL;
}

/* ---- the window ---- */

/* a key (WM_KEYDOWN's lParam: its set 1 scan code, and whether it's an
   extended one) as a RISC OS low-level key number, or -1 */
static int riscos_key(WPARAM vk, LPARAM lp)
{
	static const signed char base[0x59] = {
		[0x01] = 0x00,							/* Escape */
		[0x02] = 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A,	/* 1-0 */
		[0x0C] = 0x1B, 0x1C, 0x1E, 0x26,				/* - = Backspace Tab */
		[0x10] = 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30,	/* Q-P */
		[0x1A] = 0x31, 0x32, 0x47, 0x3B,				/* [ ] Return Ctrl */
		[0x1E] = 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44,	/* A-L */
		[0x27] = 0x45, 0x46, 0x10, 0x4C, 0x33,				/* ; ' ` Shift #(\) */
		[0x2C] = 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54,		/* Z-M */
		[0x33] = 0x55, 0x56, 0x57, 0x58, 0x24, 0x5E, 0x5F, 0x5D,	/* , . / right Shift KP* Alt Space Caps */
		[0x3B] = 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,	/* F1-F10 */
		[0x45] = 0x22, 0x0E,						/* NumLock ScrollLock */
		[0x47] = 0x37, 0x38, 0x39, 0x3A, 0x48, 0x49, 0x4A, 0x4B,	/* KP 7 8 9 - 4 5 6 + */
		[0x4F] = 0x5A, 0x5B, 0x5C, 0x65, 0x66,				/* KP 1 2 3 0 . */
		[0x56] = 0x4D, 0x0B, 0x0C,					/* \ (left of Z) F11 F12 */
	};
	unsigned sc = (unsigned)(lp >> 16) & 0xFF;
	if (vk == VK_PAUSE)
		return 0x0F;	/* Break */
	if (lp & (1 << 24))	/* extended */
		switch (sc) {
		case 0x1C: return 0x67;	/* Enter */
		case 0x1D: return 0x61;	/* right Ctrl */
		case 0x35: return 0x23;	/* KP / */
		case 0x37: return 0x0D;	/* Print */
		case 0x38: return 0x60;	/* right Alt */
		case 0x45: return 0x22;	/* NumLock */
		case 0x47: return 0x20;	/* Home */
		case 0x48: return 0x59;	/* Up */
		case 0x49: return 0x21;	/* Page Up */
		case 0x4B: return 0x62;	/* Left */
		case 0x4D: return 0x64;	/* Right */
		case 0x4F: return 0x35;	/* End (Copy) */
		case 0x50: return 0x63;	/* Down */
		case 0x51: return 0x36;	/* Page Down */
		case 0x52: return 0x1F;	/* Insert */
		case 0x53: return 0x34;	/* Delete */
		case 0x5D: return 0x71;	/* Menu: RISC OS's Menu button, at the pointer */
		default: return -1;
		}
	if (sc == 0x01)
		return 0x00;
	return sc < sizeof base && base[sc] ? base[sc] : -1;
}

/* the window's scale: Windows's display setting (96 dpi is 1), as RoMac's
   desktop is in points: RISC OS's pixels look as big as Windows's own */
static double scale_of(HWND h)
{
	static UINT (WINAPI *dpi_for)(HWND);
	static bool looked;
	if (!looked) {
		dpi_for = (UINT (WINAPI *)(HWND))(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
		looked = true;
	}
	UINT d = dpi_for && h ? dpi_for(h) : 96;
	return d ? d / 96.0 : 1.0;
}

/* View > Screen Scale (ScreenScale): 0, RISC OS's screen as Windows's
   display setting scales apps (150%: each RISC OS pixel 1.5 of the
   screen's, drawn by sharp_scale); 1 or 2, a whole number of the screen's
   pixels each, sharp, with the desktop sized to the window (David, 24
   November: text a little fuzzy at 150%) */
static int scale_mode;
static double screen_scale(HWND h)
{
	return scale_mode ? scale_mode : scale_of(h);
}

/* Settings > High Resolution (HighResolution), as RoMac's: RISC OS's desktop
   with eigen factors 0, twice as many pixels each way for the same size.
   For a scale of 175% and up (Windows's, or Screen Scale 2x): a pixel of the
   screen each up to 250%, which is a little bigger than Windows's scale at
   175% and always sharp. The size of its pixels, or 0 where it can't be. */
static bool hires_on = true;
static bool in_move;		/* the window is being dragged or sized */
static double hires_scale(HWND h)
{
	double sc = screen_scale(h);
	return sc < 1.74 ? 0 : sc < 2.5 ? 1 : sc / 2;
}

/* the eigen factors a desktop filling cw x ch of the screen's pixels should
   have: 0 in High Resolution, if it fits in the screen memory */
static int wanted_eigen(HWND h, int cw, int ch)
{
	double p = hires_scale(h);
	return hires_on && p > 0 && (double)cw / p * (ch / p) * 4 <= 64.0 * 1024 * 1024 ? 0 : 1;
}

static bool held[0x200];
static int button_held = -1;	/* the RISC OS key of the last button pressed */
static bool was_max;
static int wheel_y, wheel_x;

static void key(int k, bool down)
{
	if (k < 0 || k >= 0x200 || held[k] == down)
		return;
	held[k] = down;
	send_report(down ? R_KEYDOWN : R_KEYUP, (uint32_t)k, 0, 0);
}

static void release_all(void)
{
	for (int k = 0; k < 0x200; k++)
		key(k, false);
}

/* Shift, Ctrl and Alt as held now: one pressed while another window had the
   keyboard never came here as a key message, and Alt+Menu on a Filer window
   (the !RoWin task's menu) gave the Filer's */
static void mods_sync(void)
{
	static const struct { int vk, k; } m[] = {
		{ VK_LSHIFT, 0x4C }, { VK_RSHIFT, 0x58 }, { VK_LCONTROL, 0x3B },
		{ VK_RCONTROL, 0x61 }, { VK_LMENU, 0x5E }, { VK_RMENU, 0x60 },
	};
	for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
		key(m[i].k, (GetAsyncKeyState(m[i].vk) & 0x8000) != 0);
}

/* the status bar's height under the screen: none in full screen */
static int status_h(HWND h)
{
	return show_status && !full ? (int)(26 * scale_of(h) + 0.5) : 0;
}

/* the part of the client area RISC OS's screen fills: all but the status bar */
static void screen_rect(HWND h, RECT *rc)
{
	GetClientRect(h, rc);
	rc->bottom -= status_h(h);
	if (rc->bottom < 0)
		rc->bottom = 0;
}

/* the client area's point in RISC OS's pixels */
static void pointer(HWND h, LPARAM lp)
{
	RECT rc;
	screen_rect(h, &rc);
	pthread_mutex_lock(&scr_lock);
	int w = width, ht = height;
	pthread_mutex_unlock(&scr_lock);
	if (w <= 0 || ht <= 0 || rc.right <= 0 || rc.bottom <= 0)
		return;
	pic_rect(h, w, ht, &rc);	/* (the picture's part of it) */
	int pw = rc.right - rc.left, ph = rc.bottom - rc.top;
	if (pw <= 0 || ph <= 0)
		return;
	int x = (GET_X_LPARAM(lp) - rc.left) * w / pw, y = (GET_Y_LPARAM(lp) - rc.top) * ht / ph;
	x = x < 0 ? 0 : x >= w ? w - 1 : x;
	y = y < 0 ? 0 : y >= ht ? ht - 1 : y;
	ptr_x = x, ptr_y = y;
	send_report(R_MOUSE, (uint32_t)x, (uint32_t)y, 0);
}

/* ---- for win/integ.c ---- */

void win_kvm_report(int reason, uint32_t a, uint32_t b)
{
	if (reason == R_MOUSE)
		ptr_x = (int)a, ptr_y = (int)b;
	send_report(reason, a, b, 0);
}

/* always sent (a test's press, or one made before the window had the
   keyboard, isn't in held[]) */
void win_kvm_key(int k, bool down)
{
	if (k < 0 || k >= 0x200)
		return;
	held[k] = down;
	send_report(down ? R_KEYDOWN : R_KEYUP, (uint32_t)k, 0, 0);
}

void win_kvm_pointer(int cx, int cy, int *rx, int *ry)
{
	pointer(hwnd, MAKELPARAM(cx, cy));
	*rx = ptr_x, *ry = ptr_y;
}

void win_kvm_last_pointer(int *x, int *y) { *x = ptr_x, *y = ptr_y; }

bool win_kvm_screen(uint8_t **buf, size_t *cap, int *w, int *h) { return convert(buf, cap, w, h); }

/* RISC OS's paste, Ctrl-V: V tapped, with Ctrl if it isn't held */
void win_kvm_tap_v(void)
{
	bool ctrl = held[0x3B] || held[0x61];
	if (!ctrl)
		send_report(R_KEYDOWN, 0x3B, 0, 0);
	send_report(R_KEYDOWN, 0x51, 0, 0);
	send_report(R_KEYUP, 0x51, 0, 0);
	if (!ctrl)
		send_report(R_KEYUP, 0x3B, 0, 0);
}

/* the device of the last right press has no middle button (a touchpad, a
   two-button mouse): its right click stays Menu whatever the order, as RoMac
   keeps a trackpad's secondary click Menu (David, 16 November) */
static bool right_no_middle;

static int button_key(UINT m)
{
	if (m == WM_LBUTTONDOWN || m == WM_LBUTTONUP)
		return 0x70;
	/* RUNWAY_BUTTONS=windows (tests) or the setting off: right Menu */
	const char *v = rw_getenv("RUNWAY_BUTTONS");
	bool win_order = (v && !strcmp(v, "windows")) || !ro_order ||
			 (right_no_middle && (m == WM_RBUTTONDOWN || m == WM_RBUTTONUP));
	bool right = m == WM_RBUTTONDOWN || m == WM_RBUTTONUP;
	return right == !win_order ? 0x72 : 0x71;
}

static void wheel(int *acc, int delta, uint32_t more, uint32_t less)
{
	*acc += delta;
	for (int n = 0; *acc >= 120 && n < 8; *acc -= 120, n++) {
		send_report(R_KEYDOWN, more, 0, 0);
		send_report(R_KEYUP, more, 0, 0);
	}
	for (int n = 0; *acc <= -120 && n < 8; *acc += 120, n++) {
		send_report(R_KEYDOWN, less, 0, 0);
		send_report(R_KEYUP, less, 0, 0);
	}
}

/* the last desktop size request_mode asked RISC OS for (the window's) */
static int asked_w, asked_h, asked_e = 1;	/* (and its eigen factors) */

/* the window's client area for a mode: its pixels, in the shape a monitor
   gave them, as RoMac's (display_pixel_shape): the old low-resolution modes
   such as 640x256 twice as tall, 320x480 twice as wide; every other mode,
   and always the one asked for to fit the window (a wide, short window is
   not a TV mode), square */
static void client_size(int w, int h, int *cw, int *ch)
{
	int pw, ph;
	display_pixel_shape(w, h, asked_w, asked_h, &pw, &ph);
	*cw = w * pw;
	*ch = h * ph;
}

/* Ask RISC OS for a desktop of w x h (the window's client area), as RoMac
   does when its window changes size: SocketKVM's resize report. RISC OS on
   Linux's start-up monitor file takes any size; halved until it fits the
   screen memory in 16M colours (64 MB). */
static void request_mode(int w, int h, int e)
{
	int ew, eh, now = integ_eigen(&ew, &eh);
	w &= ~1;
	while ((long long)w * h * 4 > 64LL << 20)
		w /= 2, h /= 2;
	pthread_mutex_lock(&scr_lock);
	bool same = w == width && h == height;
	pthread_mutex_unlock(&scr_lock);
	if (w < 320 || h < 200 || (same && (now < 0 || now == e)))
		return;
	rw_log("screen: asking RISC OS for %dx%d%s", w, h, e ? "" : " (High Resolution)");
	asked_w = w, asked_h = h, asked_e = e;
	if (now >= 0 && now != e) {
		/* SocketKVM's report has no eigen factors (its task keeps those
		   in force): RoWin's own task sets them */
		char m[64];
		int n = snprintf(m, sizeof m, "%d %d %d %d\n", w, h, e, e);
		integ_write_mode(m, (size_t)n);
	} else
		send_report(R_RESIZE, (uint32_t)w, (uint32_t)h, 0);
}

static int hires_last = 1;	/* the eigen factors last wanted (hires_check) */
static void resized(HWND h)
{
	RECT rc;
	int ew, eh;
	if (!IsIconic(h)) {
		screen_rect(h, &rc);
		/* (ordinary until RISC OS's desktop and its task have started) */
		int e = integ_eigen(&ew, &eh) < 0 ? 1 : wanted_eigen(h, rc.right, rc.bottom);
		hires_last = e;
		double sc = e ? screen_scale(h) : hires_scale(h);
		request_mode((int)(rc.right / sc + 0.5), (int)(rc.bottom / sc + 0.5), e);
	}
}

/* High Resolution: a mode to match when it's turned on or off, when the
   window has gone to a screen of another scale, and when RISC OS's desktop
   has started (its first mode is an ordinary one). Not in the middle of a
   drag, whose end does it. */
static void hires_check(HWND h)
{
	static bool seen;
	int ew, eh, e = integ_eigen(&ew, &eh);
	if (e < 0) {
		seen = false;
		return;
	}
	if (in_move || IsIconic(h))
		return;
	RECT rc;
	screen_rect(h, &rc);
	int want = wanted_eigen(h, rc.right, rc.bottom);
	if (seen && want == hires_last)
		return;
	seen = true;
	hires_last = want;
	if (e == want)
		return;
	rw_log("screen: High Resolution %s (scale %.0f%%)", want ? "off" : "on", screen_scale(h) * 100);
	resized(h);
}

static void fit_window(HWND h)
{
	pthread_mutex_lock(&scr_lock);
	int w = width, ht = height;
	pthread_mutex_unlock(&scr_lock);
	if (w <= 0 || ht <= 0 || IsZoomed(h) || full)
		return;
	int cw, ch;
	client_size(w, ht, &cw, &ch);
	double sc = screen_scale(h);
	int ew, eh, e = integ_eigen(&ew, &eh);
	/* the mode asked for has the eigen factors asked for (the task's word may
	   still be the last mode's, of the same size); others as the task says */
	if (w == asked_w && ht == asked_h)
		e = asked_e;
	else if (e < 0 || ew != w || eh != ht)
		e = 1;
	if (e == 0)
		sc = hires_scale(h) > 0 ? hires_scale(h) : sc / 2;
	/* the mode's size, shrunk only as far as the screen's work area needs
	   (a mode RISC OS chose can be bigger than the monitor), and kept on the
	   screen, as RoMac's (the picture then keeps its shape: pic_rect) */
	DWORD style = (DWORD)GetWindowLongW(h, GWL_STYLE);
	RECT fr = { 0, 0, 0, 0 };
	AdjustWindowRectEx(&fr, style, GetMenu(h) != NULL, 0);
	int fw = fr.right - fr.left, fh = fr.bottom - fr.top + status_h(h);
	MONITORINFO mi = { .cbSize = sizeof mi };
	GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
	RECT wa = mi.rcWork;
	double pw = cw * sc, ph = ch * sc;
	double f = fmin(1.0, fmin((wa.right - wa.left - fw) / pw, (wa.bottom - wa.top - fh) / ph));
	int ww = (int)(pw * f + 0.5) + fw, wh = (int)(ph * f + 0.5) + fh;
	RECT now;
	GetWindowRect(h, &now);
	int x = now.left, y = now.top;
	if (x + ww > wa.right)
		x = wa.right - ww;
	if (x < wa.left)
		x = wa.left;
	if (y + wh > wa.bottom)
		y = wa.bottom - wh;
	if (y < wa.top)
		y = wa.top;
	if (f < 1)
		rw_log("window: mode %dx%d is bigger than the screen: shown at %.0f%%", w, ht, f * 100);
	SetWindowPos(h, NULL, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
}

/* where the picture goes in the screen's part of the window: as large as
   fits at the mode's shape, centred, as RoMac's screenRect (a mode whose
   shape isn't the window's, such as a game's in full screen, isn't
   stretched); a whole scale when within 2% of one, so nothing is resampled */
static void pic_rect(HWND h, int w, int ht, RECT *r)
{
	screen_rect(h, r);
	int cw, ch;
	client_size(w, ht, &cw, &ch);
	if (cw <= 0 || ch <= 0 || r->right <= 0 || r->bottom <= 0)
		return;
	double s = fmin((double)r->right / cw, (double)r->bottom / ch);
	if (s >= 1 && (scale_mode || s - floor(s) < 0.02))
		s = floor(s);	/* (1x and 2x: always a whole number when it fits) */
	int pw = (int)(cw * s + 0.5), ph = (int)(ch * s + 0.5);
	if (pw > r->right)
		pw = r->right;
	if (ph > r->bottom)
		ph = r->bottom;
	int x = (r->right - pw) / 2, y = (r->bottom - ph) / 2;
	*r = (RECT){ x, y, x + pw, y + ph };
}

/* src (w x h, 32 bpp) made dw x dh (at least as big) into *dst: each
   output pixel the area-weighted mix of the (one or two, in each direction)
   source pixels it covers, so one wholly inside a source pixel keeps its
   colour exactly and only those across an edge are blended ("sharp
   bilinear"). Weights per column and row are worked out once per size. */
static bool sharp_scale(const uint8_t *src, int w, int h, uint8_t **dst, size_t *cap, int dw, int dh)
{
	size_t need = (size_t)dw * (size_t)dh * 4;
	if (need > *cap) {
		uint8_t *d = realloc(*dst, need);
		if (!d)
			return false;
		*dst = d;
		*cap = need;
	}
	static int *xi, *yi, lw, lh, ldw, ldh;
	static uint16_t *xf, *yf;	/* the first pixel's share, 0..256 */
	if (w != lw || h != lh || dw != ldw || dh != ldh) {
		free(xi), free(yi), free(xf), free(yf);
		xi = malloc((size_t)dw * sizeof *xi);
		yi = malloc((size_t)dh * sizeof *yi);
		xf = malloc((size_t)dw * sizeof *xf);
		yf = malloc((size_t)dh * sizeof *yf);
		if (!xi || !yi || !xf || !yf) {
			lw = 0;
			return false;
		}
		for (int pass = 0; pass < 2; pass++) {
			int n = pass ? dh : dw, sn = pass ? h : w;
			int *ix = pass ? yi : xi;
			uint16_t *fx = pass ? yf : xf;
			double s = (double)n / sn;
			for (int o = 0; o < n; o++) {
				double a = o / s, b = (o + 1) / s;	/* the source span it covers */
				int i = (int)a;
				if (i >= sn - 1) {
					ix[o] = sn - 1;
					fx[o] = 256;
					continue;
				}
				double edge = i + 1;
				ix[o] = i;
				fx[o] = b <= edge ? 256 : (uint16_t)((edge - a) / (b - a) * 256 + 0.5);
			}
		}
		lw = w, lh = h, ldw = dw, ldh = dh;
	}
	uint8_t *out = *dst;
	for (int y = 0; y < dh; y++) {
		const uint8_t *r0 = src + (size_t)yi[y] * (size_t)w * 4;
		const uint8_t *r1 = yf[y] < 256 ? r0 + (size_t)w * 4 : r0;
		unsigned fy = yf[y];
		uint8_t *o = out + (size_t)y * (size_t)dw * 4;
		for (int x = 0; x < dw; x++, o += 4) {
			int i = xi[x];
			unsigned fx0 = xf[x];
			const uint8_t *a = r0 + i * 4, *c = r1 + i * 4;
			if (fx0 == 256 && fy == 256) {
				memcpy(o, a, 4);
				continue;
			}
			const uint8_t *b = fx0 < 256 ? a + 4 : a, *d = fx0 < 256 ? c + 4 : c;
			for (int k = 0; k < 3; k++) {
				unsigned top = a[k] * fx0 + b[k] * (256 - fx0), bot = c[k] * fx0 + d[k] * (256 - fx0);
				o[k] = (uint8_t)((top * fy + bot * (256 - fy) + 32768) >> 16);
			}
			o[3] = 0;
		}
	}
	return true;
}

static void draw_locked(HWND h, HDC dc, bool partial);
static bool drew_part;	/* the last draw_locked drew only what changed */

/* drawn by the frame thread and by WM_PAINT (and WM_PRINTCLIENT, shots) on
   the window's: one at a time, as the buffers below are shared and a mode
   change frees them (a draw reading one freed by the other crashed RoWin) */
/* RUNWAY_SHADOW_CHECK=1 (tests): every frame-thread drawing repeated into
   a bitmap of the window's size, the same calls with the same arguments,
   so a test can save it ("pshot NAME") and compare it with the whole
   picture drawn again ("wshot NAME"): a desktop with no compositor can't
   give back what the window shows */
static HDC shadow_dc;
static HBITMAP shadow_bm;
static void *shadow_px;
static int shadow_w, shadow_h;
static pthread_mutex_t draw_lock = PTHREAD_MUTEX_INITIALIZER;

static void draw_part(HWND h, HDC dc, bool partial)
{
	pthread_mutex_lock(&draw_lock);
	static int check = -1;
	if (check < 0)
		check = rw_getenv("RUNWAY_SHADOW_CHECK") != NULL;
	if (check && partial) {
		RECT rc;
		GetClientRect(h, &rc);
		if (!shadow_dc || rc.right != shadow_w || rc.bottom != shadow_h) {
			if (shadow_bm)
				DeleteObject(shadow_bm);
			if (!shadow_dc)
				shadow_dc = CreateCompatibleDC(NULL);
			BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof bi.bmiHeader, .biWidth = rc.right,
							 .biHeight = -rc.bottom, .biPlanes = 1, .biBitCount = 32,
							 .biCompression = BI_RGB } };
			shadow_bm = CreateDIBSection(shadow_dc, &bi, DIB_RGB_COLORS, &shadow_px, NULL, 0);
			SelectObject(shadow_dc, shadow_bm);
			shadow_w = rc.right, shadow_h = rc.bottom;
			force_draw = 1;	/* (the next frame whole, into both) */
		}
	}
	drew_part = false;
	draw_locked(h, dc, partial);
	if (check && shadow_dc && dc != shadow_dc && !drew_part)
		draw_locked(h, shadow_dc, false);
	pthread_mutex_unlock(&draw_lock);
}

/* "pshot NAME": the shadow bitmap's screen area */
static void pshot(const char *name)
{
	pthread_mutex_lock(&draw_lock);
	RECT rc;
	if (shadow_px && hwnd && outdir[0]) {
		screen_rect(hwnd, &rc);
		int w = rc.right < shadow_w ? rc.right : shadow_w, h = rc.bottom < shadow_h ? rc.bottom : shadow_h;
		uint8_t *t = malloc((size_t)w * (size_t)h * 4);
		if (t) {
			GdiFlush();
			for (int y = 0; y < h; y++)
				memcpy(t + (size_t)y * (size_t)w * 4, (uint8_t *)shadow_px + (size_t)y * (size_t)shadow_w * 4,
				       (size_t)w * 4);
			write_ppm(name, t, w, h);
			free(t);
		}
	}
	pthread_mutex_unlock(&draw_lock);
}

/* all of it (WM_PAINT, shots) */
static void draw(HWND h, HDC dc) { draw_part(h, dc, false); }

static void draw_locked(HWND h, HDC dc, bool partial)
{
	static uint8_t *buf;
	static size_t cap;
	RECT rc;
	screen_rect(h, &rc);
	if (rc.right <= 0 || rc.bottom <= 0)
		return;
	int w, ht;
	struct drect d;
	if (frame_update(&buf, &cap, &w, &ht, &d)) {
		BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof bi.bmiHeader, .biWidth = w, .biHeight = -ht,
						 .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
		RECT pr;
		pic_rect(h, w, ht, &pr);
		int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
		/* the frame thread, at a whole-number scale: only what changed, a
		   band of whole rows (so the DIB's rows are the band's) */
		if (partial && pw > 0 && ph > 0 && !(pw % w) && !(ph % ht)) {
			if (d.x0 < d.x1 && d.y0 < d.y1) {
				int kx = pw / w, ky = ph / ht, bh = d.y1 - d.y0;
				BITMAPINFO bb = bi;
				bb.bmiHeader.biHeight = -bh;
				SetStretchBltMode(dc, COLORONCOLOR);
				for (HDC t = dc; t; t = t == dc && shadow_dc && t != shadow_dc ? shadow_dc : NULL) {
					SetStretchBltMode(t, COLORONCOLOR);
					StretchDIBits(t, pr.left + d.x0 * kx, pr.top + d.y0 * ky, (d.x1 - d.x0) * kx, bh * ky,
						      d.x0, 0, d.x1 - d.x0, bh, buf + (size_t)d.y0 * (size_t)w * 4, &bb,
						      DIB_RGB_COLORS, SRCCOPY);
				}
			}
			drew_part = true;
			goto hint;
		}
		/* black round a picture that doesn't fill the area */
		HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
		if (pr.top > 0) {
			RECT b = { 0, 0, rc.right, pr.top };
			FillRect(dc, &b, black);
		}
		if (pr.bottom < rc.bottom) {
			RECT b = { 0, pr.bottom, rc.right, rc.bottom };
			FillRect(dc, &b, black);
		}
		if (pr.left > 0) {
			RECT b = { 0, pr.top, pr.left, pr.bottom };
			FillRect(dc, &b, black);
		}
		if (pr.right < rc.right) {
			RECT b = { pr.right, pr.top, rc.right, pr.bottom };
			FillRect(dc, &b, black);
		}
		/* a whole-number scale: each pixel copied. Larger by a fraction
		   (150%): sharp_scale, each screen pixel inside one of RISC OS's
		   that pixel's colour, only those across an edge blended (GDI's
		   HALFTONE blurred every edge: fuzzy text). Smaller: HALFTONE */
		int cw, ch;
		client_size(w, ht, &cw, &ch);
		static uint8_t *big;
		static size_t bigcap;
		if (!(pw % cw) && !(ph % ch)) {
			SetStretchBltMode(dc, COLORONCOLOR);
			StretchDIBits(dc, pr.left, pr.top, pw, ph, 0, 0, w, ht, buf, &bi, DIB_RGB_COLORS, SRCCOPY);
		} else if (pw >= w && ph >= ht && sharp_scale(buf, w, ht, &big, &bigcap, pw, ph)) {
			BITMAPINFO bb = bi;
			bb.bmiHeader.biWidth = pw;
			bb.bmiHeader.biHeight = -ph;
			SetDIBitsToDevice(dc, pr.left, pr.top, (DWORD)pw, (DWORD)ph, 0, 0, 0, (UINT)ph, big, &bb, DIB_RGB_COLORS);
		} else {
			SetStretchBltMode(dc, HALFTONE);
			SetBrushOrgEx(dc, 0, 0, NULL);
			StretchDIBits(dc, pr.left, pr.top, pw, ph, 0, 0, w, ht, buf, &bi, DIB_RGB_COLORS, SRCCOPY);
		}
	} else
		FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
hint:
	/* full screen: how to leave it, for 4 seconds in the middle of the
	   screen (easy to miss at the top of a big monitor), as RoMac's */
	if (hint_until > 0) {
		if ((double)win_clock_ns(1) / 1e9 >= hint_until) {
			hint_until = 0;
			force_draw = 1;	/* (drawn once more, without it) */
			return;
		}
		double sc = scale_of(h);
		HFONT f = CreateFontW(-(int)(16 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
				      L"Segoe UI"), of = SelectObject(dc, f);
		const wchar_t *t = L"Press Alt+Enter to leave full screen";
		SIZE ts;
		GetTextExtentPoint32W(dc, t, (int)wcslen(t), &ts);
		int pad = (int)(12 * sc), bw = ts.cx + 2 * pad, bh = ts.cy + pad;
		RECT b = { (rc.right - bw) / 2, (rc.bottom - bh) / 2, (rc.right + bw) / 2, (rc.bottom + bh) / 2 };
		HBRUSH br = CreateSolidBrush(RGB(40, 40, 40));
		HPEN pen = CreatePen(PS_SOLID, 1, RGB(90, 90, 90));
		HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
		RoundRect(dc, b.left, b.top, b.right, b.bottom, (int)(10 * sc), (int)(10 * sc));
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(240, 240, 240));
		DrawTextW(dc, t, -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, ob);
		SelectObject(dc, op);
		SelectObject(dc, of);
		DeleteObject(br);
		DeleteObject(pen);
		DeleteObject(f);
	}
}

/* ---- what's kept between runs: HKEY_CURRENT_USER\\Software\\RoWin ---- */

static HKEY reg_open(void)
{
	HKEY k;
	return RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\RoWin", 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &k, NULL)
		       ? NULL : k;
}

static bool reg_get(const wchar_t *name, void *buf, DWORD size)
{
	HKEY k = reg_open();
	if (!k)
		return false;
	DWORD sz = size;
	LONG r = RegQueryValueExW(k, name, NULL, NULL, buf, &sz);
	RegCloseKey(k);
	return r == ERROR_SUCCESS && sz == size;
}

static void reg_put(const wchar_t *name, DWORD type, const void *buf, DWORD size)
{
	HKEY k = reg_open();
	if (k) {
		RegSetValueExW(k, name, 0, type, buf, size);
		RegCloseKey(k);
	}
}

/* a string value, or "" */
static void reg_str(const wchar_t *name, wchar_t *buf, DWORD n)
{
	buf[0] = 0;
	HKEY k = reg_open();
	if (!k)
		return;
	DWORD sz = (n - 1) * sizeof *buf, type = 0;
	if (RegQueryValueExW(k, name, NULL, &type, (BYTE *)buf, &sz) || type != REG_SZ)
		sz = 0;
	buf[sz / sizeof *buf] = 0;
	RegCloseKey(k);
}

/* the window as it was before the last mode change, and when that was:
   RISC OS resetting itself (Shutdown's Restart) changes to a small mode
   (640x480) just before, and the window follows it, so a restart saves this
   instead and comes back at the size it had */
static struct {
	WINDOWPLACEMENT wp;
	DWORD wh[2];
	ULONGLONG at;
	bool valid;
} pre_mode;

/* the window's place now, and the desktop's size in it (0 if none to keep) */
static void window_state(HWND h, WINDOWPLACEMENT *wp, DWORD wh[2])
{
	wp->length = sizeof *wp;
	if (full)
		*wp = pre_full;
	else
		GetWindowPlacement(h, wp);
	wh[0] = wh[1] = 0;
	/* the size the window asks RISC OS for (its mode may not have
	   followed yet, just after leaving full screen) */
	RECT rc;
	if (!full && !IsZoomed(h) && !IsIconic(h)) {
		screen_rect(h, &rc);
		double sc = screen_scale(h);
		wh[0] = (DWORD)(rc.right / sc + 0.5) & ~1u;
		wh[1] = (DWORD)(rc.bottom / sc + 0.5);
	}
}

static void put_window_state(const WINDOWPLACEMENT *wp, const DWORD wh[2])
{
	reg_put(L"Placement", REG_BINARY, wp, sizeof *wp);
	DWORD f = full;
	reg_put(L"FullScreen", REG_DWORD, &f, sizeof f);
	if (wh[0] >= 320 && wh[1] >= 200)
		reg_put(L"Desktop", REG_BINARY, wh, 2 * sizeof wh[0]);
}

/* the window's place, full screen or not, and the desktop's size in it */
static void save_window(HWND h)
{
	if (!remember)
		return;
	WINDOWPLACEMENT wp;
	DWORD wh[2];
	window_state(h, &wp, wh);
	put_window_state(&wp, wh);
}

/* full screen (Alt-Enter): the window without its frame over the whole
   monitor, with RISC OS's desktop that size, as RoMac's in macOS's */
static void set_full(HWND h, bool on)
{
	if (on == full)
		return;
	if (on) {
		pre_full.length = sizeof pre_full;
		GetWindowPlacement(h, &pre_full);
		MONITORINFO mi = { .cbSize = sizeof mi };
		GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
		full = true;
		strip_hide();
		hint_until = (double)win_clock_ns(1) / 1e9 + 4;
		SetMenu(h, NULL);
		SetWindowLongW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
		SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
			     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	} else {
		full = false;
		SetMenu(h, hide_menu ? NULL : menubar);
		SetWindowLongW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
		SetWindowPlacement(h, &pre_full);
		SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
	}
	rw_log("screen: %s", full ? "full screen" : "in a window");
	if (!full)
		hint_until = 0;
	force_draw = 1;
	resized(h);
	save_window(h);
}

/* ---- the status bar, as RoMac's: how fast the processor is going ---- */

static wchar_t st_speed[32] = L"idle", st_detail[256], st_size[48];
static double st_frac;			/* the meter: speed, full at 3 GIPS */
static COLORREF st_colour;
static bool st_busy;

/* the processor's name, from Windows's registry */
static const wchar_t *cpu_name(void)
{
	static wchar_t name[96];
	if (!name[0]) {
		DWORD sz = sizeof name;
		if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
				 L"ProcessorNameString", RRF_RT_REG_SZ, NULL, name, &sz))
			wcscpy(name, L"x86-64");
		wchar_t *e = name + wcslen(name);	/* (some have spaces after) */
		while (e > name && e[-1] == L' ')
			*--e = 0;
	}
	return name;
}

static int display_hz(HWND h)
{
	MONITORINFOEXW mi = { .cbSize = sizeof mi };
	DEVMODEW dm = { .dmSize = sizeof dm };
	if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi) &&
	    EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
		return (int)dm.dmDisplayFrequency;
	return 0;
}

static double cpu_seconds(void)
{
	FILETIME c, e, k, u;
	if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
		return 0;
	return ((double)((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) +
		(double)((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 1e7;
}

/* the process's CPU use since the last call, as a fraction of one core.
   GetProcessTimes moves in timer ticks (15.6 ms: 3% of a half second, so
   the figure jumped about); the cycles Windows counts for the process,
   against the time stamp counter's over the same time (both tick at its
   rate), are exact. -1 where there's no such counter. */
static double cpu_share(void)
{
#if defined(__x86_64__) || defined(__i386__)
	static uint64_t tsc_last;
	static ULONG64 cyc_last;
	ULONG64 cyc;
	uint64_t tsc = __rdtsc();
	if (!QueryProcessCycleTime(GetCurrentProcess(), &cyc))
		return -1;
	double r = tsc_last && tsc > tsc_last ? (double)(cyc - cyc_last) / (double)(tsc - tsc_last) : -1;
	tsc_last = tsc, cyc_last = cyc;
	return r;
#else
	/* no time stamp counter to read (Arm64): the process's user and kernel
	   time against the performance counter's, steadier over the half
	   second than it sounds */
	static ULONGLONG busy_last;
	static LONGLONG qpc_last;
	FILETIME c, x, k, u;
	LARGE_INTEGER q, f;
	if (!GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u))
		return -1;
	QueryPerformanceCounter(&q);
	QueryPerformanceFrequency(&f);
	ULONGLONG busy = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) +
			 ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);	/* 100 ns units */
	double r = qpc_last && q.QuadPart > qpc_last ?
		(double)(busy - busy_last) * 1e-7 / ((double)(q.QuadPart - qpc_last) / (double)f.QuadPart) : -1;
	busy_last = busy, qpc_last = q.QuadPart;
	return r;
#endif
}


/* every half second: the numbers, then the bar drawn again */
static void status_tick(HWND h)
{
	static double t_last, cpu_last, mips, peak;
	static uint64_t insns_last, run_last, swis_last;
	static LONG frames_last;
	double t = (double)win_clock_ns(1) / 1e9, cpu = cpu_seconds(), share = cpu_share();
	uint64_t insns = __atomic_load_n(&guest_insns, __ATOMIC_RELAXED);
	uint64_t run_ns = __atomic_load_n(&guest_run_ns, __ATOMIC_RELAXED);
	uint64_t fast = 0, slow = 0;
	swi_stats(&fast, &slow);
	LONG frames = paint_frames;
	if (t_last > 0) {
		double dt = t - t_last, ran = (double)(run_ns - run_last) / 1e9;
		/* instructions per second of running them (RISC OS idles
		   between events; that's the load, shown apart) */
		if (ran > 0.002)
			mips = (double)(insns - insns_last) / ran / 1e6;
		double load = fmin(100, ran / dt * 100);
		double swips = (double)(fast + slow - swis_last) / dt;
		double fps = (frames - frames_last) / dt, cpupc = share >= 0 ? share * 100 : (cpu - cpu_last) / dt * 100;
		if (mips > peak && ran > 0.05)
			peak = mips;
		st_busy = load >= 10;
		st_colour = mips >= 1000 ? RGB(40, 170, 60) : mips >= 300 ? RGB(200, 160, 0) : RGB(230, 120, 0);
		if (st_busy)
			_snwprintf(st_speed, 32, mips >= 1000 ? L"%.2f GIPS" : L"%.0f MIPS", mips >= 1000 ? mips / 1000 : mips);
		else
			wcscpy(st_speed, L"idle");
		st_frac = st_busy ? fmin(1.0, mips / 3000.0) : 0;
		_snwprintf(st_detail, 256,
			   L"load %.0f%%  ·  peak %.2f GIPS  ·  screen %.0f fps  ·  SWIs %.0fk/s  ·  "
			   L"host CPU %.0f%%  ·  %d Hz display  ·  Tarmac %hs · 32-bit ARM on %ls, no VM",
			   load, peak / 1000, fps, swips / 1000, cpupc, display_hz(h), win_engine, cpu_name());
		pthread_mutex_lock(&scr_lock);
		int w = width, ht = height;
		pthread_mutex_unlock(&scr_lock);
		RECT rc;
		screen_rect(h, &rc);
		int cw, ch;
		client_size(w > 0 ? w : 1, ht > 0 ? ht : 1, &cw, &ch);
		if (w > 0)
			_snwprintf(st_size, 48, L"%d×%d  %.0f%%", w, ht, rc.right * 100.0 / cw);
		/* RUNWAY_STATUS_LOG=1: the bar's numbers in the log each 10 s */
		static double logged;
		if (rw_getenv("RUNWAY_STATUS_LOG") && t - logged >= 10) {
			logged = t;
			rw_log("status: %ls; %ls", st_speed, st_detail);
		}
	}
	t_last = t, cpu_last = cpu, insns_last = insns, run_last = run_ns, swis_last = fast + slow;
	frames_last = frames;
	if (status_h(h)) {
		RECT rc, bar;
		GetClientRect(h, &rc);
		bar = rc;
		bar.top = rc.bottom - status_h(h);
		InvalidateRect(h, &bar, FALSE);
	}
}

static void draw_status(HWND h, HDC dc)
{
	int sh = status_h(h);
	if (!sh)
		return;
	RECT rc, bar;
	GetClientRect(h, &rc);
	bar = rc;
	bar.top = rc.bottom - sh;
	double sc = scale_of(h);
	/* drawn off screen, then copied: no flicker */
	HDC mdc = CreateCompatibleDC(dc);
	HBITMAP bm = CreateCompatibleBitmap(dc, bar.right, sh);
	HGDIOBJ oldbm = SelectObject(mdc, bm);
	RECT r = { 0, 0, bar.right, sh };
	FillRect(mdc, &r, GetSysColorBrush(COLOR_BTNFACE));
	HPEN pen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DSHADOW));
	HGDIOBJ oldpen = SelectObject(mdc, pen);
	MoveToEx(mdc, 0, 0, NULL);
	LineTo(mdc, bar.right, 0);
	int mx = (int)(10 * sc), mw = (int)(120 * sc), mh = (int)(10 * sc), my = (sh - mh) / 2;
	RECT meter = { mx, my, mx + mw, my + mh };
	HBRUSH back = CreateSolidBrush(RGB(205, 205, 205));
	FillRect(mdc, &meter, back);
	DeleteObject(back);
	if (st_frac > 0) {
		RECT fill = meter;
		fill.right = mx + (int)(mw * st_frac);
		HBRUSH fb = CreateSolidBrush(st_colour);
		FillRect(mdc, &fill, fb);
		DeleteObject(fb);
	}
	static HFONT font, bold;
	static double font_sc;
	if (!font || font_sc != sc) {
		if (font)
			DeleteObject(font), DeleteObject(bold);
		font = CreateFontW(-(int)(12 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
				   L"Segoe UI");
		bold = CreateFontW(-(int)(12 * sc), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
				   L"Segoe UI");
		font_sc = sc;
	}
	SetBkMode(mdc, TRANSPARENT);
	HGDIOBJ oldfont = SelectObject(mdc, bold);
	SetTextColor(mdc, st_busy ? st_colour : GetSysColor(COLOR_GRAYTEXT));
	RECT tr = { mx + mw + (int)(10 * sc), 0, mx + mw + (int)(90 * sc), sh };
	DrawTextW(mdc, st_speed, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
	SelectObject(mdc, font);
	SetTextColor(mdc, GetSysColor(COLOR_GRAYTEXT));
	RECT sr = { 0, 0, bar.right - (int)(10 * sc), sh };
	DrawTextW(mdc, st_size, -1, &sr, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);
	RECT dr = { tr.right, 0, bar.right - (int)(110 * sc), sh };
	DrawTextW(mdc, st_detail, -1, &dr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS);
	SelectObject(mdc, oldfont);
	SelectObject(mdc, oldpen);
	DeleteObject(pen);
	BitBlt(dc, 0, bar.top, bar.right, sh, mdc, 0, 0, SRCCOPY);
	SelectObject(mdc, oldbm);
	DeleteObject(bm);
	DeleteDC(mdc);
}

/* ---- the menu bar ---- */

/* RoMac's settings, read at the start */
static void read_settings(void)
{
	DWORD v;
	if (reg_get(L"RISCOSButtonOrder", &v, sizeof v))
		ro_order = v != 0;
	if (reg_get(L"ConfirmQuit", &v, sizeof v))
		confirm_quit = v != 0;
	if (reg_get(L"ShowHiddenFiles", &v, sizeof v))
		show_hidden = v != 0;
	win_show_hidden = show_hidden;
	if (reg_get(L"ScreenScale", &v, sizeof v) && v <= 2)
		scale_mode = (int)v;
	if (reg_get(L"HighResolution", &v, sizeof v))
		hires_on = v != 0;
	const char *hr = rw_getenv("RUNWAY_HIRES");	/* 0|1 overrides it (tests) */
	if (hr)
		hires_on = atoi(hr) != 0;
	if (reg_get(L"HideMenuBar", &v, sizeof v))
		hide_menu = v != 0;
	if (reg_get(L"ShowNetworkShares", &v, sizeof v))
		show_shares = v != 0;
	const char *nsh = rw_getenv("RUNWAY_NETWORK_SHARES");	/* 0|1 overrides it (tests) */
	if (nsh)
		show_shares = atoi(nsh) != 0;
	media_show_network(show_shares);
	if (reg_get(L"ShowLocalDrives", &v, sizeof v))
		show_local = v != 0;
	const char *loc = rw_getenv("RUNWAY_LOCAL_DRIVES");	/* 0|1 overrides it (tests) */
	if (loc)
		show_local = atoi(loc) != 0;
	media_show_local(show_local);
}

static void put_bool(const wchar_t *name, bool on)
{
	DWORD v = on;
	reg_put(name, REG_DWORD, &v, sizeof v);
}

/* Check for New Versions at Start (on unless turned off) */
static bool update_check_on(void)
{
	DWORD v = 1;
	return !reg_get(L"CheckForNewVersions", &v, sizeof v) || v;
}

static bool untested_on(void)
{
	DWORD v = 0;
	return reg_get(L"AllowUntestedUpdates", &v, sizeof v) && v;
}

static bool extlog_now(void) { return getenv("ROWIN_EXTENDED_NOW") != NULL; }
/* Strict Hardware Mode: the setting, for the next start (win/app.c reads it
   at the start; stricthw_on() says whether it's on now) */
static bool strict_next(void)
{
	DWORD v = 0;
	return reg_get(L"StrictHardwareMode", &v, sizeof v) && v;
}
/* Exact Instruction Counting: the setting, for the next start (win/app.c reads
   it at the start; exactcount_on() says whether it's on now) */
static bool exact_next(void)
{
	DWORD v = 0;
	return reg_get(L"ExactInstructionCounting", &v, sizeof v) && v;
}
static bool extlog_next(void)
{
	DWORD v = 0;
	return reg_get(L"ExtendedLoggingNextStart", &v, sizeof v) && v;
}

static void make_menus(HWND h)
{
	HMENU file = CreatePopupMenu(), view = CreatePopupMenu(), set = CreatePopupMenu(), help = CreatePopupMenu();
	AppendMenuW(file, MF_STRING, IDM_RESTART, L"&Restart RISC OS…");
	AppendMenuW(file, MF_SEPARATOR, 0, NULL);
	AppendMenuW(file, MF_STRING, IDM_QUIT, L"&Quit RoWin\tAlt+F4");
	AppendMenuW(view, MF_STRING, IDM_FULL, L"&Full Screen\tAlt+Enter");
	AppendMenuW(view, MF_STRING | (show_status ? MF_CHECKED : 0), IDM_STATUS, L"Show &Status Bar");
	HMENU sc = CreatePopupMenu();
	wchar_t asw[64];
	_snwprintf(asw, 64, L"As &Windows (%d%%)", (int)(scale_of(h) * 100 + 0.5));
	AppendMenuW(sc, MF_STRING, IDM_SCALE0, asw);
	AppendMenuW(sc, MF_STRING, IDM_SCALE1, L"&1× (sharp, smaller)");
	AppendMenuW(sc, MF_STRING, IDM_SCALE2, L"&2× (sharp, larger)");
	CheckMenuRadioItem(sc, IDM_SCALE0, IDM_SCALE2, IDM_SCALE0 + scale_mode, MF_BYCOMMAND);
	AppendMenuW(view, MF_POPUP, (UINT_PTR)sc, L"Screen S&cale");
	AppendMenuW(set, MF_STRING | (hide_menu ? MF_CHECKED : 0), IDM_HIDEMENU, L"&Auto-Hide the Menu Bar");
	AppendMenuW(set, MF_STRING | (hires_on ? MF_CHECKED : 0), IDM_HIRES, L"Hi&gh Resolution");
	AppendMenuW(set, MF_SEPARATOR, 0, NULL);
	AppendMenuW(set, MF_STRING | (ro_order ? MF_CHECKED : 0), IDM_BUTTONS, L"RISC OS &Mouse Button Order");
	AppendMenuW(set, MF_STRING | (confirm_quit ? MF_CHECKED : 0), IDM_CONFIRM, L"&Confirm Before Quitting");
	AppendMenuW(set, MF_STRING | (show_hidden ? MF_CHECKED : 0), IDM_HIDDEN, L"Show &Hidden Windows Files");
	disc_menu = CreatePopupMenu();
	AppendMenuW(set, MF_POPUP, (UINT_PTR)disc_menu, L"&Drives on the Icon Bar");
	AppendMenuW(set, MF_STRING | (untested_on() ? MF_CHECKED : 0), IDM_UNTESTED, L"Allow &Untested RISC OS Updates");
	AppendMenuW(set, MF_STRING | (update_check_on() ? MF_CHECKED : 0), IDM_UPDSTART, L"Check for New &Versions at Start");
	AppendMenuW(set, MF_STRING | (strict_next() ? MF_CHECKED : 0), IDM_STRICT, L"S&trict Hardware Mode");
	AppendMenuW(set, MF_STRING | (exact_next() ? MF_CHECKED : 0), IDM_EXACT, L"&Exact Instruction Counting");
	AppendMenuW(set, MF_SEPARATOR, 0, NULL);
	/* the shell in RiSH's new windows (and *Linux's terminals) */
	AppendMenuW(set, MF_STRING, IDM_SHELL_PS, L"RiSH Shell: &PowerShell");
	AppendMenuW(set, MF_STRING, IDM_SHELL_CMD, L"RiSH Shell: Command &Prompt");
	DWORD shell = 0;
	reg_get(L"RiSHShell", &shell, sizeof shell);
	CheckMenuRadioItem(set, IDM_SHELL_PS, IDM_SHELL_CMD, shell == 1 ? IDM_SHELL_CMD : IDM_SHELL_PS, MF_BYCOMMAND);
	AppendMenuW(help, MF_STRING, IDM_REPORT, L"&Report a Problem…");
	AppendMenuW(help, MF_STRING, IDM_LOG, L"Show RoWin's &Log");
	AppendMenuW(help, MF_STRING | (extlog_now() || extlog_next() ? MF_CHECKED : 0), IDM_EXTLOG, L"&Extended Logging");
	AppendMenuW(help, MF_SEPARATOR, 0, NULL);
	AppendMenuW(help, MF_STRING, IDM_UPDCHECK, L"Check for a &New Version…");
	AppendMenuW(help, MF_STRING, IDM_ABOUT, L"&About RoWin");
	menubar = CreateMenu();
	AppendMenuW(menubar, MF_POPUP, (UINT_PTR)file, L"&File");
	AppendMenuW(menubar, MF_POPUP, (UINT_PTR)view, L"&View");
	AppendMenuW(menubar, MF_POPUP, (UINT_PTR)set, L"&Settings");
	AppendMenuW(menubar, MF_POPUP, (UINT_PTR)help, L"&Help");
	SetMenu(h, menubar);
}

/* Settings > Drives on the Icon Bar, as it opens: a tick for each disc
   RoWin knows (unticked: hidden, at later starts too; engine/discs.h), then
   the settings for them all */
static void fill_disc_menu(void)
{
	while (GetMenuItemCount(disc_menu) > 0)
		DeleteMenu(disc_menu, 0, MF_BYPOSITION);
	nmenu_discs = media_discs(menu_discs, 32);
	if (!nmenu_discs)
		AppendMenuW(disc_menu, MF_STRING | MF_GRAYED, 0, L"No Drives");
	for (int i = 0; i < nmenu_discs; i++) {
		const struct media_disc *d = &menu_discs[i];
		wchar_t t[160];
		int w = MultiByteToWideChar(CP_UTF8, 0, d->label, -1, t, 100);
		if (w <= 0)
			_snwprintf(t, 100, L"%hs", d->name);
		if (d->off)
			wcscat(t, !strcmp(d->kind, "network") ? L"  (Show Network Shares is off)" : L"  (Show Local Drives is off)");
		/* (& would underline the next letter) */
		for (wchar_t *a = t; (a = wcschr(a, L'&')); a += 2) {
			memmove(a + 1, a, (wcslen(a) + 1) * sizeof *a);
			if (wcslen(t) >= 158)
				break;
		}
		AppendMenuW(disc_menu, MF_STRING | (d->hidden ? 0 : MF_CHECKED) | (d->off ? MF_GRAYED : 0), IDM_DISC0 + i, t);
	}
	AppendMenuW(disc_menu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(disc_menu, MF_STRING | (show_shares ? MF_CHECKED : 0), IDM_SHARES, L"Show &Network Shares");
	AppendMenuW(disc_menu, MF_STRING | (show_local ? MF_CHECKED : 0), IDM_LOCAL, L"Show &Local Drives");
	AppendMenuW(disc_menu, MF_STRING | (media_hide_new(-1) ? MF_CHECKED : 0), IDM_HIDENEW, L"&Hide New Drives");
}

static void tick_item(UINT id, bool on)
{
	CheckMenuItem(menubar, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
}

/* A question or message, as RoMac's sheets: Windows's task dialog (a
   heading, text, buttons of our own and an optional check box), else a
   plain message box. The button chosen (its id), and *checked. */
/* a link in a task dialog's text (About's homepage) opens in the browser */
static HRESULT CALLBACK ask_link(HWND h, UINT n, WPARAM wp, LPARAM lp, LONG_PTR data)
{
	(void)h, (void)wp, (void)data;
	if (n == TDN_HYPERLINK_CLICKED)
		ShellExecuteW(NULL, L"open", (LPCWSTR)lp, NULL, NULL, SW_SHOWNORMAL);
	return S_OK;
}

static int ask(HWND h, const wchar_t *heading, const wchar_t *text, const TASKDIALOG_BUTTON *b, int nb, int def,
	       const wchar_t *check, BOOL *checked, PCWSTR icon)
{
	bool links = text && wcsstr(text, L"<a href=");
	TASKDIALOGCONFIG c = { .cbSize = sizeof c, .hwndParent = h, .dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW |
								     (links ? TDF_ENABLE_HYPERLINKS : 0),
			       .pszWindowTitle = L"RoWin", .pszMainIcon = icon, .pszMainInstruction = heading,
			       .pszContent = text, .cButtons = (UINT)nb, .pButtons = b, .nDefaultButton = def,
			       .pszVerificationText = check, .pfCallback = ask_link };
	if (check && checked && *checked)
		c.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
	/* RUNWAY_UPDATE_AUTO (tests): the first button, logged */
	if (rw_getenv("RUNWAY_UPDATE_AUTO") && nb) {
		char h8[300];
		WideCharToMultiByte(CP_UTF8, 0, heading, -1, h8, sizeof h8, NULL, NULL);
		rw_log("update: asked \"%s\": the first button", h8);
		return b[0].nButtonID;
	}
	if (!nb)
		c.dwCommonButtons = TDCBF_OK_BUTTON;
	int r = 0;
	BOOL ck = FALSE;
	HMODULE cc = LoadLibraryW(L"comctl32.dll");
	HRESULT (WINAPI *td)(const TASKDIALOGCONFIG *, int *, int *, BOOL *) =
		cc ? (HRESULT (WINAPI *)(const TASKDIALOGCONFIG *, int *, int *, BOOL *))(void *)GetProcAddress(cc, "TaskDialogIndirect") : NULL;
	if (td && SUCCEEDED(td(&c, &r, NULL, &ck))) {
		if (checked)
			*checked = ck;
		return r;
	}
	/* (no task dialog: RoWin without its manifest) */
	wchar_t all[4096];
	_snwprintf(all, 4096, L"%ls\n\n%ls", heading, text ? text : L"");
	if (checked)
		*checked = FALSE;
	if (nb <= 1) {
		MessageBoxW(h, all, L"RoWin", MB_OK | MB_ICONINFORMATION);
		return nb ? b[0].nButtonID : IDOK;
	}
	return MessageBoxW(h, all, L"RoWin", MB_OKCANCEL | MB_ICONWARNING | (def == b[1].nButtonID ? MB_DEFBUTTON2 : 0)) == IDOK
		       ? b[0].nButtonID
		       : b[1].nButtonID;
}

/* ---- Restart RISC OS ---- */

/* RoWin again from the start, as at a quit and reopen: the window's place
   kept, then a new RoWin with the same command line, which waits for this
   one to go (win/app.c) before it takes the data folder. RISC OS resetting
   itself (status 100, the Task Manager's Restart) comes here too. */
static void restart_now(void)
{
	appupdate_win_install();	/* a new version of RoWin downloaded: in place first */
	rw_log("restarting RISC OS");
	if (hwnd && remember && pre_mode.valid && GetTickCount64() - pre_mode.at < 2000) {
		rw_log("restart: the window kept as it was before RISC OS's last mode change");
		put_window_state(&pre_mode.wp, pre_mode.wh);
	} else if (hwnd)
		save_window(hwnd);
	wchar_t exe[MAX_PATH], pid[16];
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	_snwprintf(pid, 16, L"%lu", GetCurrentProcessId());
	SetEnvironmentVariableW(L"ROWIN_RESTART", L"1");
	SetEnvironmentVariableW(L"ROWIN_RESTART_PARENT", pid);
	fflush(NULL);
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi;
	if (!CreateProcessW(exe, GetCommandLineW(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		rw_log("restart: CreateProcess failed (%lu)", GetLastError());
		return;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	_exit(0);
}

static void restart_ask(HWND h)
{
	TASKDIALOG_BUTTON b[] = { { 100, L"Restart" }, { IDCANCEL, L"Cancel" } };
	if (ask(h, L"Restart RISC OS?", L"RISC OS starts again from the beginning, as after a reset. Anything not saved in RISC OS is lost.",
		b, 2, 100, NULL, NULL, TD_WARNING_ICON) == 100)
		restart_now();
}

/* ---- New versions of RoWin (win/appupdate.c; docs/developer/app-updates.md) ---- */

static void set_update_check(bool on)
{
	put_bool(L"CheckForNewVersions", on);
	tick_item(IDM_UPDSTART, on);
	rw_log("update: checking for new versions at the start %s", on ? "on" : "off");
}

static wchar_t *wide(const char *s)
{
	static wchar_t w[4][2400];
	static int k;
	k = (k + 1) & 3;
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w[k], 2400);
	return w[k];
}

static void update_title(HWND h, const char *ver, int percent);
static void title(HWND h);

/* what win/appupdate.c's threads found */
static void update_answer(HWND h, struct au_result *r)
{
	wchar_t text[3200];
	const char *have = display_version();
	switch (r->kind) {
	case AU_ERROR:
		if (r->percent)	/* (the user asked) */
			ask(h, L"RoWin couldn't check for a new version", wide(r->why), NULL, 0, 0, NULL, NULL, TD_WARNING_ICON);
		break;
	case AU_FOUND: {
		bool user = r->percent != 0;
		struct appupdate *u = &r->u;
		if (appupdate_vcmp(u->version, have) <= 0) {
			rw_log("update: %s is the newest (the manifest has %s)", have, u->version);
			if (user) {
				_snwprintf(text, 3200, L"Version %hs is the newest.", have);
				ask(h, L"RoWin is up to date", text, NULL, 0, 0, NULL, NULL, TD_INFORMATION_ICON);
			}
			break;
		}
		wchar_t skipped[40], placed[40];
		reg_str(L"SkippedVersion", skipped, 40);
		reg_str(L"PutInPlace", placed, 40);
		if (!user && !wcscmp(skipped, wide(u->version))) {
			rw_log("update: %s is available, skipped", u->version);
			break;
		}
		/* this version was put in place before, but this copy isn't it (the
		   manifest's zip holds another version): not offered again at each
		   start, which would update and restart for ever; the menu's check
		   still offers it */
		if (!user && !wcscmp(placed, wide(u->version))) {
			rw_log("update: %s was put in place before, but this is still %s: not offered again", u->version, have);
			break;
		}
		rw_log("update: %s is available (this is %s)", u->version, have);
		const char *cant = appupdate_win_cant_replace();
		_snwprintf(text, 3200, L"You have version %hs%ls%ls.%ls%ls\n\n%ls", have, u->date[0] ? L". This one is from " : L"",
			   u->date[0] ? wide(u->date) : L"", u->notes[0] ? L"\n\n" : L"", u->notes[0] ? wide(u->notes) : L"",
			   cant ? wide(cant)
				: L"RoWin downloads it, puts it in place of this copy and starts again. RISC OS starts again too: "
				  L"anything not saved in RISC OS is lost.");
		text[3199] = 0;
		wchar_t head[80];
		_snwprintf(head, 80, L"RoWin %hs is available", u->version);
		TASKDIALOG_BUTTON b[] = { { 100, cant ? L"Open Download Page" : L"Download and Restart" }, { 101, L"Not Now" },
					  { 102, L"Skip This Version" } };
		BOOL on = update_check_on();
		int a = ask(h, head, text, b, 3, 100, L"Check for new versions when RoWin starts", &on, TD_INFORMATION_ICON);
		if (!rw_getenv("RUNWAY_UPDATE_AUTO") && (on != 0) != update_check_on())
			set_update_check(on != 0);
		if (a == 100) {
			if (cant)
				ShellExecuteW(NULL, L"open", u->page[0] ? wide(u->page) : L"https://davidsharp.com/romac-rowin", NULL, NULL,
					      SW_SHOWNORMAL);
			else if (appupdate_win_download(h, WM_ROWIN_UPDATE, u))
				update_title(h, u->version, 0);
		} else if (a == 102) {
			const wchar_t *v = wide(u->version);
			reg_put(L"SkippedVersion", REG_SZ, v, (DWORD)((wcslen(v) + 1) * sizeof *v));
			rw_log("update: %s skipped", u->version);
		}
		break;
	}
	case AU_PROGRESS:
		update_title(h, NULL, r->percent);
		break;
	case AU_FAILED:
		title(h);
		ask(h, L"RoWin couldn't update itself", wide(r->why), NULL, 0, 0, NULL, NULL, TD_WARNING_ICON);
		break;
	case AU_READY: {
		title(h);
		/* (it goes in place at the restart or the quit: remembered, see AU_FOUND) */
		const wchar_t *pv = wide(r->u.version);
		reg_put(L"PutInPlace", REG_SZ, pv, (DWORD)((wcslen(pv) + 1) * sizeof *pv));
		wchar_t head[80];
		_snwprintf(head, 80, L"RoWin %hs is ready", r->u.version);
		TASKDIALOG_BUTTON b[] = { { 100, L"Restart Now" }, { 101, L"When I Quit RoWin" } };
		if (ask(h, head, L"RoWin starts again to use it, and so does RISC OS: anything not saved in RISC OS is lost. Or it "
				 L"goes in place when you quit RoWin.",
			b, 2, 100, NULL, NULL, TD_INFORMATION_ICON) == 100) {
			rw_log("update: restarting into %s", r->u.version);
			restart_now();	/* (puts it in place first) */
		}
		break;
	}
	}
	free(r);
}

/* the title while a new version downloads */
static void update_title(HWND h, const char *ver, int percent)
{
	static char v[32];
	if (ver)
		snprintf(v, sizeof v, "%s", ver);
	wchar_t t[160];
	_snwprintf(t, 160, L"RoWin %hs — downloading %hs: %d%%", display_version(), v, percent > 100 ? 100 : percent);
	SetWindowTextW(h, t);
}

/* ---- Settings ---- */

/* Show Hidden Windows Files: from now on, and the Filer's windows read again
   (the !RoWin task's "refresh") */
static void set_hidden(bool on)
{
	show_hidden = on;
	win_show_hidden = on;
	put_bool(L"ShowHiddenFiles", on);
	tick_item(IDM_HIDDEN, on);
	integ_write_flag("refresh");
	rw_log("settings: hidden Windows files %s", on ? "shown" : "left out");
}

/* Allow Untested RISC OS Updates: at once, for Configure's Updates
   (win/update.c reads updates\allow-untested) */
static void set_untested(bool on)
{
	put_bool(L"AllowUntestedUpdates", on);
	tick_item(IDM_UNTESTED, on);
	const char *root = win_root();
	if (root) {
		char u8[MAX_PATH * 3];
		wchar_t p[MAX_PATH];
		snprintf(u8, sizeof u8, "%s/updates/allow-untested", root);
		MultiByteToWideChar(CP_UTF8, 0, u8, -1, p, MAX_PATH);
		if (on) {
			HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
			if (f != INVALID_HANDLE_VALUE)
				CloseHandle(f);
		} else
			DeleteFileW(p);
	}
}

/* ---- Help ---- */

/* Help > Report a Problem: this build's details on the clipboard, then the
   website's contact form to paste them into (a GitHub issue needs an
   account) */
static void copy_text(HWND h, const char *text);
static void report_problem(HWND h)
{
	copy_text(h, display_report_text("RoWin", win_host_text()));
	TASKDIALOG_BUTTON b[] = { { 100, L"Open the Contact Form" }, { 101, L"Cancel" } };
	if (ask(h, L"Report a Problem",
		L"This RoWin's details are now on the clipboard. The contact form opens in your browser: paste them "
		L"into your message (Ctrl+V), and say what you did and what happened.",
		b, 2, 100, NULL, NULL, TD_INFORMATION_ICON) != 100)
		return;
	const char *url = display_report_url();
	int n = MultiByteToWideChar(CP_UTF8, 0, url, -1, NULL, 0);
	wchar_t *w = malloc((size_t)n * sizeof *w);
	MultiByteToWideChar(CP_UTF8, 0, url, -1, w, n);
	ShellExecuteW(h, L"open", w, NULL, NULL, SW_SHOWNORMAL);
	free(w);
}

/* Settings > Strict Hardware Mode: for every start from the next (read once,
   stricthw.c); a change offers to restart RISC OS now */
static void strict_toggle(HWND h)
{
	bool on = !strict_next();
	put_bool(L"StrictHardwareMode", on);
	tick_item(IDM_STRICT, on);
	rw_log("strict hardware mode %s from the next start", on ? "on" : "off");
	if (on == stricthw_on())
		return;
	TASKDIALOG_BUTTON b[] = { { 100, L"Restart Now" }, { 101, L"Later" } };
	if (on ? ask(h, L"Strict Hardware Mode is on from the next start",
		     L"For testing your own programs: RISC OS then stops a program where a Raspberry Pi or other ARM board "
		     L"would, at an unaligned load or store, at code run from memory that isn't executable, and runs code a "
		     L"program changed as it was until the program says it changed it. Older programs that work in RoWin "
		     L"may stop. Restart RISC OS now? Anything not saved in RISC OS is lost.",
		     b, 2, 101, NULL, NULL, TD_INFORMATION_ICON) == 100
		 : ask(h, L"Strict Hardware Mode is on until RISC OS restarts",
		       L"Restart RISC OS now without it? Anything not saved in RISC OS is lost.", b, 2, 101, NULL, NULL,
		       TD_INFORMATION_ICON) == 100)
		restart_now();
}

/* Settings > Exact Instruction Counting: for every start from the next (read
   once, thread.c); a change offers to restart RISC OS now */
static void exact_toggle(HWND h)
{
	bool on = !exact_next();
	put_bool(L"ExactInstructionCounting", on);
	tick_item(IDM_EXACT, on);
	rw_log("exact instruction counting %s from the next start", on ? "on" : "off");
	if (on == exactcount_on())
		return;
	TASKDIALOG_BUTTON b[] = { { 100, L"Restart Now" }, { 101, L"Later" } };
	if (on ? ask(h, L"Exact Instruction Counting is on from the next start",
		     L"Programs' loops then run slower, with every pass counted: try it if a program behaves differently "
		     L"in RoWin than elsewhere. Restart RISC OS now? Anything not saved in RISC OS is lost.",
		     b, 2, 101, NULL, NULL, TD_INFORMATION_ICON) == 100
		 : ask(h, L"Exact Instruction Counting is on until RISC OS restarts",
		       L"Restart RISC OS now without it? Anything not saved in RISC OS is lost.", b, 2, 101, NULL, NULL,
		       TD_INFORMATION_ICON) == 100)
		restart_now();
}

/* Extended Logging: for the next start only (win/app.c uses it up); on now,
   it stays until RISC OS restarts. Each change offers a restart now. */
static void extlog_toggle(HWND h)
{
	bool now = extlog_now(), next = extlog_next();
	TASKDIALOG_BUTTON b[] = { { 100, L"Restart Now" }, { 101, L"Later" } };
	if (!next && !now) {
		put_bool(L"ExtendedLoggingNextStart", true);
		tick_item(IDM_EXTLOG, true);
		if (ask(h, L"Extended Logging from the next start",
			L"RoWin's log then gets every Linux call RISC OS makes, with times, until RISC OS restarts again and "
			L"logging goes back to normal. The log gets large and RISC OS runs a little slower meanwhile. "
			L"Restart RISC OS now? Anything not saved in RISC OS is lost.",
			b, 2, 101, NULL, NULL, TD_INFORMATION_ICON) == 100)
			restart_now();
		return;
	}
	HKEY k;
	if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\RoWin", 0, KEY_SET_VALUE, &k)) {
		RegDeleteValueW(k, L"ExtendedLoggingNextStart");
		RegCloseKey(k);
	}
	tick_item(IDM_EXTLOG, false);
	if (now && ask(h, L"Extended Logging is on until RISC OS restarts",
		       L"Restart RISC OS now without it? Anything not saved in RISC OS is lost.", b, 2, 101, NULL, NULL,
		       TD_INFORMATION_ICON) == 100)
		restart_now();
}

static void copy_text(HWND h, const char *text)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * 2 * sizeof(wchar_t));
	if (!g)
		return;
	wchar_t *w = GlobalLock(g), *o = w;
	MultiByteToWideChar(CP_UTF8, 0, text, -1, w + n, n);
	for (const wchar_t *i = w + n; *i; i++) {	/* (CR LF line ends) */
		if (*i == L'\n')
			*o++ = L'\r';
		*o++ = *i;
	}
	*o = 0;
	GlobalUnlock(g);
	if (OpenClipboard(h)) {
		EmptyClipboard();
		SetClipboardData(CF_UNICODETEXT, g);
		CloseClipboard();
	} else
		GlobalFree(g);
}

/* About RoWin: a window of its own, laid out as RoMac's: RoWin's icon at
   the top left, the name, the author and homepage, the version; then the
   credits (display_credits) above this build's details as a problem report
   gives them (display_details, in a fixed-width font, selectable); Copy
   Build Details and OK. Modal to RoWin's window, as the task dialog was. */
#define ABOUT_COPY 100
#define ABOUT_UPDATES 101	/* Check for new versions when RoWin starts */
static struct {
	HWND w, edit;
	HICON icon;
	HFONT name, body;
	RECT link;	/* the homepage, for the hand pointer and clicks */
	const char *details;
	double sc;
	bool done;
} ab;

static LRESULT CALLBACK about_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_PAINT:
	case WM_PRINTCLIENT: {	/* (that for a test's "ashot") */
		PAINTSTRUCT ps;
		HDC dc = m == WM_PAINT ? BeginPaint(w, &ps) : (HDC)wp;
		double sc = ab.sc;
		if (m == WM_PRINTCLIENT) {
			RECT rc;
			GetClientRect(w, &rc);
			FillRect(dc, &rc, GetSysColorBrush(COLOR_WINDOW));
		}
		SetBkMode(dc, TRANSPARENT);
		if (ab.icon)
			DrawIconEx(dc, (int)(28 * sc), (int)(24 * sc), ab.icon, (int)(64 * sc), (int)(64 * sc), 0, NULL, DI_NORMAL);
		int x = (int)(112 * sc);
		HGDIOBJ old = SelectObject(dc, ab.name);
		SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
		TextOutW(dc, x, (int)(20 * sc), L"RoWin", 5);
		/* what it is, under the name (RoMac's "RISC OS on macOS") */
		SelectObject(dc, ab.body);
		TextOutW(dc, x, (int)(54 * sc), L"RISC OS on Windows", 18);
		SelectObject(dc, ab.body);
		static const wchar_t by[] = L"By David Sharp · ", site[] = L"davidsharp.com/romac-rowin";
		SIZE s;
		TextOutW(dc, x, (int)(78 * sc), by, (int)wcslen(by));
		GetTextExtentPoint32W(dc, by, (int)wcslen(by), &s);
		SetTextColor(dc, GetSysColor(COLOR_HOTLIGHT));
		TextOutW(dc, x + s.cx, (int)(78 * sc), site, (int)wcslen(site));
		SIZE ls;
		GetTextExtentPoint32W(dc, site, (int)wcslen(site), &ls);
		SetRect(&ab.link, x + s.cx, (int)(78 * sc), x + s.cx + ls.cx, (int)(78 * sc) + ls.cy);
		wchar_t ver[160];
		_snwprintf(ver, 160, L"Version %hs (%hs)", display_version(), display_build_date());
		SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
		TextOutW(dc, x, (int)(100 * sc), ver, (int)wcslen(ver));
		SelectObject(dc, old);
		if (m == WM_PAINT)
			EndPaint(w, &ps);
		return 0;
	}
	case WM_SETCURSOR: {
		POINT p;
		GetCursorPos(&p);
		ScreenToClient(w, &p);
		if ((HWND)wp == w && PtInRect(&ab.link, p)) {
			SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_HAND));
			return TRUE;
		}
		break;
	}
	case WM_LBUTTONUP: {
		POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
		if (PtInRect(&ab.link, p))
			ShellExecuteW(NULL, L"open", L"https://davidsharp.com/romac-rowin", NULL, NULL, SW_SHOWNORMAL);
		return 0;
	}
	case WM_NOTIFY: {
		ENLINK *el = (ENLINK *)lp;
		if (el->nmhdr.code == EN_LINK && el->msg == WM_LBUTTONUP) {
			ShellExecuteW(NULL, L"open", L"" DISPLAY_TARMAC_URL, NULL, NULL, SW_SHOWNORMAL);
			return 1;
		}
		break;
	}
	case WM_COMMAND:
		if (LOWORD(wp) == ABOUT_COPY)
			copy_text(w, ab.details);
		else if (LOWORD(wp) == ABOUT_UPDATES)
			set_update_check(SendMessageW((HWND)lp, BM_GETCHECK, 0, 0) == BST_CHECKED);
		else if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)
			ab.done = true;
		return 0;
	case WM_CLOSE:
		ab.done = true;
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

/* text added at the end of the rich edit box, in its own font (size in
   twentieths of a point) */
static void about_add(const char *u8, const wchar_t *face, int twips, bool bold, COLORREF colour)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
	wchar_t *t = malloc(n * sizeof *t);
	if (!t)
		return;
	MultiByteToWideChar(CP_UTF8, 0, u8, -1, t, n);
	CHARFORMAT2W cf = { .cbSize = sizeof cf, .dwMask = CFM_FACE | CFM_SIZE | CFM_BOLD | CFM_COLOR,
			    .dwEffects = bold ? CFE_BOLD : 0, .yHeight = twips, .crTextColor = colour };
	wcsncpy(cf.szFaceName, face, LF_FACESIZE - 1);
	SendMessageW(ab.edit, EM_SETSEL, -1, -1);
	SendMessageW(ab.edit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
	SendMessageW(ab.edit, EM_REPLACESEL, FALSE, (LPARAM)t);
	free(t);
}

static void about(HWND h)
{
	HINSTANCE hi = GetModuleHandleW(NULL);
	static bool registered;
	if (!registered) {
		WNDCLASSEXW wc = { .cbSize = sizeof wc, .lpfnWndProc = about_proc, .hInstance = hi,
				   .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW),
				   .hbrBackground = (HBRUSH)(COLOR_WINDOW + 1), .lpszClassName = L"RoWinAbout" };
		RegisterClassExW(&wc);
		registered = true;
	}
	double sc = ab.sc = scale_of(h);
	ab.details = display_details("RoWin", win_host_text());
	ab.done = false;
	DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
	RECT r = { 0, 0, (int)(620 * sc), (int)(640 * sc) };
	AdjustWindowRectEx(&r, style, FALSE, WS_EX_DLGMODALFRAME);
	/* in the middle of RoWin's window */
	RECT pr;
	GetWindowRect(h, &pr);
	int ww = r.right - r.left, wh = r.bottom - r.top;
	ab.w = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RoWinAbout", L"About RoWin", style,
			       (pr.left + pr.right - ww) / 2, (pr.top + pr.bottom - wh) / 2, ww, wh, h, NULL, hi, NULL);
	if (!ab.w)
		return;
	/* (resource 1: RoWin's icon; runway.exe has none) */
	ab.icon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, (int)(64 * sc), (int)(64 * sc), 0);
	ab.name = CreateFontW(-(int)(26 * sc), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
			      L"Segoe UI");
	ab.body = CreateFontW(-(int)(15 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
			      L"Segoe UI");
	HFONT ui = CreateFontW(-(int)(12 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
			       L"Segoe UI");

	/* the credits and the details: a read-only rich edit box (two fonts),
	   else a plain one, all in the fixed-width font */
	int ex = (int)(24 * sc), ey = (int)(130 * sc), ew = (int)(572 * sc), eh = (int)(450 * sc);
	const char *credits = display_credits("RoWin");
	if (LoadLibraryW(L"Msftedit.dll"))
		ab.edit = CreateWindowExW(0, L"RICHEDIT50W", L"",
					  WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
					  ex, ey, ew, eh, ab.w, NULL, hi, NULL);
	if (ab.edit) {
		SendMessageW(ab.edit, EM_SETBKGNDCOLOR, 0, GetSysColor(COLOR_WINDOW));
		SendMessageW(ab.edit, EM_SETTARGETDEVICE, 0, 0);	/* (wrapped to the box) */
		COLORREF text = GetSysColor(COLOR_WINDOWTEXT), grey = GetSysColor(COLOR_GRAYTEXT);
		about_add("Credits\n", L"Segoe UI", 180, true, text);
		about_add(credits, L"Segoe UI", 180, false, grey);
		about_add("\n\n", L"Segoe UI", 180, false, grey);
		/* "Tarmac" in "Powered by Tarmac": a link to its page (EN_LINK) */
		FINDTEXTEXW ft = { .chrg = { 0, -1 }, .lpstrText = L"Powered by Tarmac" };
		if (SendMessageW(ab.edit, EM_FINDTEXTEXW, 1 /* FR_DOWN */, (LPARAM)&ft) >= 0) {
			CHARFORMAT2W lf = { .cbSize = sizeof lf, .dwMask = CFM_LINK, .dwEffects = CFE_LINK };
			SendMessageW(ab.edit, EM_SETSEL, ft.chrgText.cpMin + 11, ft.chrgText.cpMin + 17);
			SendMessageW(ab.edit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&lf);
		}
		SendMessageW(ab.edit, EM_SETEVENTMASK, 0, ENM_LINK);
		about_add("This build\n", L"Segoe UI", 180, true, text);
		/* (8 point: a line of the details fits the box) */
		about_add(ab.details, L"Consolas", 160, false, text);
		SendMessageW(ab.edit, EM_SETSEL, 0, 0);
	} else {
		size_t n = strlen(credits) + strlen(ab.details) + 64;
		char *all = malloc(n * 2);
		if (all) {
			/* (a plain edit box wants CR LF) */
			char *o = all;
			const char *parts[] = { "Credits\n", credits, "\n\nThis build\n", ab.details };
			for (int i = 0; i < 4; i++)
				for (const char *c = parts[i]; *c; c++) {
					if (*c == '\n')
						*o++ = '\r';
					*o++ = *c;
				}
			*o = 0;
			int wn = MultiByteToWideChar(CP_UTF8, 0, all, -1, NULL, 0);
			wchar_t *wt = malloc(wn * sizeof *wt);
			if (wt) {
				MultiByteToWideChar(CP_UTF8, 0, all, -1, wt, wn);
				ab.edit = CreateWindowExW(0, L"EDIT", wt,
							  WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
							  ex, ey, ew, eh, ab.w, NULL, hi, NULL);
				free(wt);
			}
			free(all);
		}
		HFONT mono = CreateFontW(-(int)(11 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
					 CLEARTYPE_QUALITY, 0, L"Consolas");
		if (ab.edit)
			SendMessageW(ab.edit, WM_SETFONT, (WPARAM)mono, TRUE);
	}

	HWND copy = CreateWindowExW(0, L"BUTTON", L"Copy Build Details", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
				    (int)(24 * sc), (int)(594 * sc), (int)(180 * sc), (int)(30 * sc), ab.w,
				    (HMENU)(INT_PTR)ABOUT_COPY, hi, NULL);
	HWND ok = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
				  (int)(516 * sc), (int)(594 * sc), (int)(80 * sc), (int)(30 * sc), ab.w, (HMENU)IDOK, hi, NULL);
	HWND upd = CreateWindowExW(0, L"BUTTON", L"Check for new versions when RoWin starts",
				   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, (int)(216 * sc), (int)(598 * sc),
				   (int)(290 * sc), (int)(22 * sc), ab.w, (HMENU)(INT_PTR)ABOUT_UPDATES, hi, NULL);
	SendMessageW(upd, WM_SETFONT, (WPARAM)ui, FALSE);
	SendMessageW(upd, BM_SETCHECK, update_check_on() ? BST_CHECKED : BST_UNCHECKED, 0);
	SendMessageW(copy, WM_SETFONT, (WPARAM)ui, FALSE);
	SendMessageW(ok, WM_SETFONT, (WPARAM)ui, FALSE);

	/* modal: RoWin's window is off until it closes (Enter or OK, Esc, the
	   close box) */
	EnableWindow(h, FALSE);
	ShowWindow(ab.w, SW_SHOW);
	SetFocus(ok);
	MSG msg;
	while (!ab.done && GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (msg.message == WM_KEYDOWN && (msg.wParam == VK_RETURN || msg.wParam == VK_ESCAPE) &&
		    (msg.hwnd == ab.w || IsChild(ab.w, msg.hwnd)) && msg.hwnd != copy) {
			ab.done = true;
			continue;
		}
		if (IsDialogMessageW(ab.w, &msg))
			continue;
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	if (msg.message == WM_QUIT)
		PostQuitMessage((int)msg.wParam);
	EnableWindow(h, TRUE);
	SetForegroundWindow(h);
	DestroyWindow(ab.w);
	ab.w = ab.edit = NULL;
	if (ab.icon)
		DestroyIcon(ab.icon);
	DeleteObject(ab.name), DeleteObject(ab.body), DeleteObject(ui);
	ab.icon = NULL;
}

/* a window of RoWin's (About, the menu strip) as it draws itself, for a
   test */
static void win_shot(HWND w, const char *name)
{
	RECT rc;
	if (!w || !outdir[0] || !GetWindowRect(w, &rc))
		return;
	int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
	BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof bi.bmiHeader, .biWidth = ww, .biHeight = -wh,
					 .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
	void *px;
	HDC mdc = CreateCompatibleDC(NULL);
	HBITMAP bm = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &px, NULL, 0);
	if (bm) {
		HGDIOBJ old = SelectObject(mdc, bm);
		/* (the window and its controls drawing into the bitmap: a desktop
		   with no compositor can't give back what's on the screen) */
		SendMessageW(w, WM_PRINT, (WPARAM)mdc, PRF_NONCLIENT | PRF_CLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
		GdiFlush();
		write_ppm(name, px, ww, wh);
		SelectObject(mdc, old);
		DeleteObject(bm);
	}
	DeleteDC(mdc);
}

/* a test's "ashot NAME": the About window */
static void about_shot(const char *name)
{
	win_shot(ab.w, name);
}

/* the menu's Quit, the close box, Alt-F4: asked first (ConfirmQuit), as
   RISC OS stops at once, unsaved work and all; "Don't ask again" turns that off */
static const char *quit_reason;	/* how the next WM_CLOSE came, for the log */
static bool quit_ok(HWND h)
{
	if (!confirm_quit)
		return true;
	TASKDIALOG_BUTTON b[] = { { 100, L"Quit" }, { IDCANCEL, L"Cancel" } };
	BOOL never = FALSE;
	int r = ask(h, L"Quit RoWin?",
		    L"Anything not saved will be lost. Choose Shutdown from the Task Manager menu to close applications "
		    L"before quitting.",
		    b, 2, IDCANCEL, L"Don't ask again", &never, TD_WARNING_ICON);
	if (r == 100 && never) {
		confirm_quit = false;
		put_bool(L"ConfirmQuit", false);
		tick_item(IDM_CONFIRM, false);
	}
	return r == 100;
}

/* Show Status Bar: the window keeps its size; RISC OS's screen gets the
   bar's room, or gives it back, with a mode to match (as RoMac) */
static void set_status(HWND h, bool on)
{
	show_status = on;
	DWORD v = on;
	reg_put(L"StatusBar", REG_DWORD, &v, sizeof v);
	CheckMenuItem(menubar, IDM_STATUS, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
	InvalidateRect(h, NULL, FALSE);
	resized(h);
}

/* the log: rowin.log in RoWin's data folder (win/app.c's), else this run's */
static void show_log(HWND h)
{
	wchar_t p[MAX_PATH];
	const char *root = win_root();
	char u8[MAX_PATH];
	snprintf(u8, sizeof u8, "%s/rowin.log", root ? root : "");
	MultiByteToWideChar(CP_UTF8, 0, u8, -1, p, MAX_PATH);
	for (wchar_t *c = p; *c; c++)
		if (*c == L'/')
			*c = L'\\';
	/* shown in the Explorer, selected, as RoMac shows its log in the Finder:
	   ready to attach to a problem report */
	wchar_t args[MAX_PATH + 16];
	_snwprintf(args, MAX_PATH + 16, L"/select,\"%ls\"", p);
	if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES ||
	    (INT_PTR)ShellExecuteW(h, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL) <= 32)
		MessageBoxW(h, L"RoWin's log is written when RoWin is started as an app (RoWin.exe), in its data folder.",
			    L"RoWin", MB_OK | MB_ICONINFORMATION);
}

/* ---- the mouse for games, as RoMac's ----
   A game (SDL's relative mouse, Quake, Doom) turns RISC OS's pointer off
   and puts it back in the middle of its window each frame, counting how far
   it went. RoWin normally sends where Windows's pointer is (R_MOUSE), which
   undoes that, and turning stops at the window's edge. So while RISC OS's
   pointer is off, RoWin's window has the keyboard and Windows's pointer is
   over RISC OS's screen, the pointer is captured: hidden, held still, and
   the mouse's own movement (raw input) goes to RISC OS as relative moves
   (R_MOUSE_REL), which RISC OS scales by its mouse speed. Let go when RISC
   OS's pointer comes back (the game's menu), when the window loses the
   keyboard (Alt-Tab, the Windows key), or on Ctrl+Alt; Windows's pointer
   then appears where RISC OS's is. After Ctrl+Alt, a click on the window
   captures it again. */
static bool captured, released_by_user;
static bool abs_have;		/* a position-giving mouse's last, while captured */
static LONG abs_x, abs_y;
static int swallow_button = -1;	/* that click: its up isn't sent either */
static double rel_fx, rel_fy;	/* parts of a RISC OS pixel not sent yet */

static bool over_screen(HWND h)
{
	POINT p;
	RECT rc;
	GetCursorPos(&p);
	ScreenToClient(h, &p);
	screen_rect(h, &rc);
	return PtInRect(&rc, p);
}

/* "RoWin 0.2.0" (the version), as RoMac's title, with Strict Hardware and Extended
   Logging when they're on (so it's plain), or how to let the mouse go while
   it's held */
static void title(HWND h)
{
	wchar_t t[160];
	_snwprintf(t, 160, L"RoWin %hs%ls%ls", display_version(),
		   !captured && stricthw_on() ? L" — Strict Hardware" : L"",
		   captured ? L" — Press Ctrl+Alt to release the mouse" : extlog_now() ? L" — Extended Logging" : L"");
	t[159] = 0;
	SetWindowTextW(h, t);
}

/* raw mouse input for the window, from the start: for telling devices
   apart (no_middle) and for the mouse in games */
static bool raw_on;
static bool raw_input_on(HWND h)
{
	RAWINPUTDEVICE d = { .usUsagePage = 1, .usUsage = 2, .hwndTarget = h };
	if (!raw_on && !RegisterRawInputDevices(&d, 1, sizeof d)) {
		rw_log("window: no raw mouse input (%lu)", GetLastError());
		return false;
	}
	raw_on = true;
	return true;
}

static void capture_mouse(HWND h)
{
	if (!raw_input_on(h))
		return;
	captured = true;
	rel_fx = rel_fy = 0;
	abs_have = false;
	RECT rc;
	screen_rect(h, &rc);
	POINT c = { (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
	ClientToScreen(h, &c);
	SetCursorPos(c.x, c.y);
	RECT clip = { c.x, c.y, c.x + 1, c.y + 1 };
	ClipCursor(&clip);
	while (ShowCursor(FALSE) >= 0)
		;
	title(h);
	rw_log("window: the mouse is captured (RISC OS's pointer is off); Ctrl+Alt lets it go");
}

static void release_mouse(HWND h)
{
	if (!captured)
		return;
	captured = false;
	ClipCursor(NULL);
	/* Windows's pointer where RISC OS has its own */
	pthread_mutex_lock(&scr_lock);
	int w = width, ht = height;
	pthread_mutex_unlock(&scr_lock);
	if (ro_ptr_x >= 0 && w > 0 && ht > 0) {
		RECT rc;
		screen_rect(h, &rc);
		double x = fmin(fmax(ro_ptr_x + 0.5, 0), w - 0.5), y = fmin(fmax(ro_ptr_y + 0.5, 0), ht - 0.5);
		POINT p = { (int)(x * rc.right / w), (int)(y * rc.bottom / ht) };
		ClientToScreen(h, &p);
		SetCursorPos(p.x, p.y);
	}
	while (ShowCursor(TRUE) < 0)
		;
	title(h);
	rw_log("window: the mouse is let go");
}

/* about every frame: capture or let go */
static void capture_check(HWND h)
{
	if (rw_getenv("RUNWAY_HEADLESS_SCRIPT") && !rw_getenv("RUNWAY_TEST_CAPTURE"))
		return;
	if (ro_ptr_shown)
		released_by_user = false;
	/* (RUNWAY_TEST_CAPTURE: as if the window had the keyboard, for tests) */
	bool test = rw_getenv("RUNWAY_TEST_CAPTURE") != NULL;
	bool want = !ro_ptr_shown && (test || GetForegroundWindow() == h) && !IsIconic(h);
	if (captured && !want)
		release_mouse(h);
	else if (!captured && want && !released_by_user && (test || over_screen(h)))
		capture_mouse(h);
}

/* whether a mouse device has fewer than three buttons (a touchpad, a
   two-button mouse), asked of Windows once per device */
static bool no_middle(HANDLE d)
{
	static struct { HANDLE d; bool no; } seen[16];
	static int n;
	if (!d)
		return false;	/* (input made by software, such as a mouse's own) */
	for (int i = 0; i < n; i++)
		if (seen[i].d == d)
			return seen[i].no;
	RID_DEVICE_INFO info = { .cbSize = sizeof info };
	UINT sz = sizeof info;
	bool no = GetRawInputDeviceInfoW(d, RIDI_DEVICEINFO, &info, &sz) != (UINT)-1 && info.dwType == RIM_TYPEMOUSE &&
		  info.mouse.dwNumberOfButtons > 0 && info.mouse.dwNumberOfButtons < 3;
	/* (0: Windows doesn't know, as for an Evoluent VerticalMouse through its
	   Mouse Manager: a full mouse, its right button Adjust) */
	rw_log("mouse: a device with %lu buttons%s", (unsigned long)info.mouse.dwNumberOfButtons,
	       no ? ": its right click is Menu (no middle button)" : "");
	if (n < 16) {
		seen[n].d = d;
		seen[n++].no = no;
	}
	return no;
}

/* raw input (always on): which device a right press came from (before
   Windows's WM_RBUTTONDOWN for it); while captured, movement too */
static void raw_move(HWND h, LPARAM lp)
{
	RAWINPUT ri;
	UINT sz = sizeof ri;
	if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof ri.header) == (UINT)-1 ||
	    ri.header.dwType != RIM_TYPEMOUSE)
		return;
	if (ri.data.mouse.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)
		right_no_middle = no_middle(ri.header.hDevice);
	if (!captured)
		return;
	LONG mx = ri.data.mouse.lLastX, my = ri.data.mouse.lLastY;
	/* a device giving where it is, not how far it went (a VM's tablet, as
	   UTM's; Remote Desktop): its moves are the differences, in desktop
	   pixels (it stops at the edges of the host's screen) */
	if (ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
		static bool logged;
		bool virt = (ri.data.mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
		int cx = GetSystemMetrics(virt ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
		int cy = GetSystemMetrics(virt ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
		LONG px = MulDiv(mx, cx, 65535), py = MulDiv(my, cy, 65535);
		if (!logged) {
			logged = true;
			rw_log("mouse: a device giving positions (a tablet, a VM's or Remote Desktop's): moves from their differences");
		}
		if (ri.data.mouse.usButtonFlags && !mx && !my)
			return;	/* (a button alone) */
		if (!abs_have) {
			abs_have = true;
			abs_x = px, abs_y = py;
			return;
		}
		mx = px - abs_x, my = py - abs_y;
		abs_x = px, abs_y = py;
	}
	RECT rc;
	screen_rect(h, &rc);
	pthread_mutex_lock(&scr_lock);
	int w = width, ht = height;
	pthread_mutex_unlock(&scr_lock);
	rel_fx += rc.right > 0 && w > 0 ? (double)mx * w / rc.right : mx;
	rel_fy += rc.bottom > 0 && ht > 0 ? (double)my * ht / rc.bottom : my;
	int dx = (int)rel_fx, dy = (int)rel_fy;
	rel_fx -= dx;
	rel_fy -= dy;
	if (dx || dy)
		send_report(R_MOUSE_REL, (uint32_t)dx, (uint32_t)-dy, 0);
}

/* Caps Lock as Windows has it, and Num Lock on, while the window has the
   keyboard: RISC OS's LEDs (C_LEDS) say what it has; a tap of its key puts
   it right (RUNWAY_NO_LEDSYNC=1: left alone), as RoMac does */
static void sync_leds(HWND h)
{
	if (ro_leds < 0 || GetForegroundWindow() != h || rw_getenv("RUNWAY_NO_LEDSYNC"))
		return;
	double t = (double)win_clock_ns(1) / 1e9;
	if (leds_pending && t - leds_sent < 1.0)
		return;
	bool win_caps = (GetKeyState(VK_CAPITAL) & 1) != 0, sent = false;
	if (win_caps != ((ro_leds & 1) != 0) && !held[0x5D]) {
		send_report(R_KEYDOWN, 0x5D, 0, 0);
		send_report(R_KEYUP, 0x5D, 0, 0);
		sent = true;
	}
	if (!(ro_leds & 2)) {
		send_report(R_KEYDOWN, 0x22, 0, 0);
		send_report(R_KEYUP, 0x22, 0, 0);
		sent = true;
	}
	if (sent) {
		leds_pending = true;
		leds_sent = t;
	}
}

/* ---- Auto-Hide the Menu Bar (HideMenuBar) ----
   The menu bar off, its room RISC OS's (as Show Status Bar's), until the
   pointer goes to the top edge of the window: then a strip of the menus'
   titles drops down over the top of RISC OS's screen (so RISC OS's screen
   doesn't change size), each title opening its menu, and goes when the
   pointer leaves it. Full screen, where there's never a menu bar, has the
   same strip. */
#define MENU_TIMER 3
static HWND strip;
static int strip_hot = -1;
static bool strip_tracking;

/* Windows's own menu bar's height and font, at the window's DPI */
static UINT strip_dpi(void)
{
	return (UINT)(96 * scale_of(hwnd) + 0.5);
}

static int strip_height(void)
{
	static int (WINAPI *metric)(int, UINT);
	static bool looked;
	if (!looked) {
		metric = (int (WINAPI *)(int, UINT))(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"),
									  "GetSystemMetricsForDpi");
		looked = true;
	}
	int ht = metric ? metric(SM_CYMENU, strip_dpi()) : 0;
	return ht > 0 ? ht : (int)(20 * scale_of(hwnd) + 0.5);
}

static HFONT strip_font(void)
{
	static HFONT f;
	static UINT fd;
	UINT dpi = strip_dpi();
	if (!f || fd != dpi) {
		if (f)
			DeleteObject(f);
		static BOOL (WINAPI *spi)(UINT, UINT, PVOID, UINT, UINT);
		if (!spi)
			spi = (BOOL (WINAPI *)(UINT, UINT, PVOID, UINT, UINT))(void *)GetProcAddress(
				GetModuleHandleW(L"user32.dll"), "SystemParametersInfoForDpi");
		NONCLIENTMETRICSW nm = { .cbSize = sizeof nm };
		if (spi && spi(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0, dpi))
			f = CreateFontIndirectW(&nm.lfMenuFont);
		else
			f = CreateFontW(-(int)(12 * dpi / 96.0 + 0.5), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
					CLEARTYPE_QUALITY, 0, L"Segoe UI");
		fd = dpi;
	}
	return f;
}

/* the title i's place in the strip; false past the last */
static bool strip_item(HDC dc, int i, RECT *r, wchar_t *t, int tn)
{
	if (i >= GetMenuItemCount(menubar) || !GetMenuStringW(menubar, (UINT)i, t, tn, MF_BYPOSITION))
		return false;
	double sc = scale_of(hwnd);
	int x = 0;
	for (int j = 0; j <= i; j++) {
		wchar_t s[64];
		GetMenuStringW(menubar, (UINT)j, s, 64, MF_BYPOSITION);
		RECT m = { 0 };
		DrawTextW(dc, s, -1, &m, DT_CALCRECT | DT_SINGLELINE);
		int w = m.right + (int)(14 * sc + 0.5);
		if (j == i)
			SetRect(r, x, 0, x + w, strip_height());
		x += w;
	}
	return true;
}

static int strip_hit(int x)
{
	HDC dc = GetDC(strip);
	HGDIOBJ old = SelectObject(dc, strip_font());
	RECT r;
	wchar_t t[64];
	int hit = -1;
	for (int i = 0; strip_item(dc, i, &r, t, 64); i++)
		if (x >= r.left && x < r.right)
			hit = i;
	SelectObject(dc, old);
	ReleaseDC(strip, dc);
	return hit;
}

static void strip_paint(HDC dc)
{
	RECT rc;
	GetClientRect(strip, &rc);
	FillRect(dc, &rc, GetSysColorBrush(COLOR_MENUBAR));
	RECT line = { 0, rc.bottom - 1, rc.right, rc.bottom };
	FillRect(dc, &line, GetSysColorBrush(COLOR_3DSHADOW));
	HGDIOBJ old = SelectObject(dc, strip_font());
	SetBkMode(dc, TRANSPARENT);
	COLORREF bar = GetSysColor(COLOR_MENUBAR), hi = GetSysColor(COLOR_HIGHLIGHT);
	COLORREF hot = RGB((GetRValue(bar) * 4 + GetRValue(hi)) / 5, (GetGValue(bar) * 4 + GetGValue(hi)) / 5,
			   (GetBValue(bar) * 4 + GetBValue(hi)) / 5);
	RECT r;
	wchar_t t[64];
	for (int i = 0; strip_item(dc, i, &r, t, 64); i++) {
		if (i == strip_hot) {
			RECT f = r;
			f.bottom -= 1;
			HBRUSH b = CreateSolidBrush(hot);
			FillRect(dc, &f, b);
			DeleteObject(b);
		}
		SetTextColor(dc, GetSysColor(COLOR_MENUTEXT));
		DrawTextW(dc, t, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_HIDEPREFIX);
	}
	SelectObject(dc, old);
}

static void strip_hide(void)
{
	if (strip && IsWindowVisible(strip))
		ShowWindow(strip, SW_HIDE);
	strip_hot = -1;
	if (hwnd)
		KillTimer(hwnd, MENU_TIMER);
}

/* while a title's menu is open: the pointer over another title opens
   that one instead, as on a menu bar (the menu's loop shows the hook its
   messages) */
static int strip_next = -1;
static HHOOK strip_hook;
static void strip_open1(int i);

static LRESULT CALLBACK strip_filter(int code, WPARAM wp, LPARAM lp)
{
	MSG *msg = (MSG *)lp;
	if (code == MSGF_MENU && msg->message == WM_MOUSEMOVE && strip_next < 0) {
		POINT p;
		RECT r;
		GetCursorPos(&p);
		GetWindowRect(strip, &r);
		if (PtInRect(&r, p)) {
			int i = strip_hit(p.x - r.left);
			if (i >= 0 && i != strip_hot) {
				strip_next = i;
				EndMenu();
			}
		}
	}
	return CallNextHookEx(strip_hook, code, wp, lp);
}

/* title i's menu, below it; its commands go to RoWin's window as the menu
   bar's do */
static void strip_open(int i)
{
	for (; i >= 0; i = strip_next) {
		strip_next = -1;
		strip_open1(i);
	}
}

static void strip_open1(int i)
{
	RECT r, sr;
	wchar_t t[64];
	HDC dc = GetDC(strip);
	HGDIOBJ old = SelectObject(dc, strip_font());
	bool ok = strip_item(dc, i, &r, t, 64);
	SelectObject(dc, old);
	ReleaseDC(strip, dc);
	if (!ok)
		return;
	GetWindowRect(strip, &sr);
	strip_hot = i;
	strip_tracking = true;
	InvalidateRect(strip, NULL, FALSE);
	UpdateWindow(strip);
	SetForegroundWindow(hwnd);
	TPMPARAMS tp = { .cbSize = sizeof tp };
	SetRect(&tp.rcExclude, sr.left + r.left, sr.top, sr.left + r.right, sr.bottom);
	strip_hook = SetWindowsHookExW(WH_MSGFILTER, strip_filter, NULL, GetCurrentThreadId());
	TrackPopupMenuEx(GetSubMenu(menubar, i), TPM_LEFTALIGN | TPM_TOPALIGN | TPM_LEFTBUTTON | TPM_VERTICAL,
			 sr.left + r.left, sr.bottom, hwnd, &tp);
	if (strip_hook)
		UnhookWindowsHookEx(strip_hook);
	strip_hook = NULL;
	strip_tracking = false;
	strip_hot = -1;
	InvalidateRect(strip, NULL, FALSE);
}

static LRESULT CALLBACK strip_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_PAINT:
	case WM_PRINTCLIENT: {	/* (that for a test's "mshot") */
		PAINTSTRUCT ps;
		HDC dc = m == WM_PAINT ? BeginPaint(w, &ps) : (HDC)wp;
		strip_paint(dc);
		if (m == WM_PAINT)
			EndPaint(w, &ps);
		return 0;
	}
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_MOUSEMOVE: {
		int i = strip_hit(GET_X_LPARAM(lp));
		if (i != strip_hot) {
			strip_hot = i;
			InvalidateRect(w, NULL, FALSE);
		}
		return 0;
	}
	case WM_LBUTTONDOWN: {
		int i = strip_hit(GET_X_LPARAM(lp));
		if (i >= 0)
			strip_open(i);
		return 0;
	}
	}
	return DefWindowProcW(w, m, wp, lp);
}

/* the strip over the top of RISC OS's screen */
static void strip_show(void)
{
	if (!strip) {
		HINSTANCE hi = GetModuleHandleW(NULL);
		WNDCLASSEXW wc = { .cbSize = sizeof wc, .lpfnWndProc = strip_proc, .hInstance = hi,
				   .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), .lpszClassName = L"RoWinMenuStrip" };
		RegisterClassExW(&wc);
		strip = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"RoWinMenuStrip", L"", WS_POPUP, 0, 0, 1, 1,
					hwnd, NULL, hi, NULL);
		if (!strip)
			return;
	}
	RECT rc;
	POINT o = { 0, 0 };
	GetClientRect(hwnd, &rc);
	ClientToScreen(hwnd, &o);
	strip_hot = -1;
	SetWindowPos(strip, HWND_TOP, o.x, o.y, rc.right, strip_height(), SWP_NOACTIVATE | SWP_SHOWWINDOW);
	InvalidateRect(strip, NULL, FALSE);
	SetTimer(hwnd, MENU_TIMER, 100, NULL);
}

/* RoWin's window: the pointer at y (client) */
static void strip_pointer(int y)
{
	if (!(hide_menu || full) || captured || (strip && IsWindowVisible(strip)))
		return;
	if (y <= (int)(2 * scale_of(hwnd)))	/* (the very top: David's choice) */
		strip_show();
}

/* every 100 ms while it's shown: gone once the pointer has left it (not
   while one of its menus is open) */
static void strip_timer(void)
{
	if (strip_tracking || !strip || !IsWindowVisible(strip))
		return;
	POINT p;
	RECT r;
	GetCursorPos(&p);
	GetWindowRect(strip, &r);
	if (!PtInRect(&r, p) || captured || !(hide_menu || full))
		strip_hide();
	else if (strip_hot >= 0) {
		/* (the pointer may have left a title for the strip's own space) */
		ScreenToClient(strip, &p);
		if (strip_hit(p.x) != strip_hot) {
			strip_hot = strip_hit(p.x);
			InvalidateRect(strip, NULL, FALSE);
		}
	}
}

/* the setting: the menu bar off or back (RISC OS's screen gets its room,
   or gives it back, with a mode to match) */
static void set_hide_menu(HWND h, bool on)
{
	hide_menu = on;
	put_bool(L"HideMenuBar", on);
	tick_item(IDM_HIDEMENU, on);
	if (!full)
		SetMenu(h, on ? NULL : menubar);
	if (!on)
		strip_hide();
	rw_log("settings: menu bar %s", on ? "hidden until the pointer is at the top" : "shown");
	force_draw = 1;
	InvalidateRect(h, NULL, FALSE);
	resized(h);
}

/* a test's "mshot NAME": the strip as it draws itself */
static void strip_shot(const char *name)
{
	if (strip)
		win_shot(strip, name);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(h, &ps);
		draw(h, dc);
		draw_status(h, dc);
		EndPaint(h, &ps);
		return 0;
	}
	case WM_TIMER:
		if (wp == STATUS_TIMER)
			status_tick(h);
		else if (wp == INTEG_TIMER) {
			integ_tick();
			hires_check(h);
			capture_check(h);
			sync_leds(h);
		}
		else if (wp == MENU_TIMER)
			strip_timer();
		else if (wp == UPDATE_TIMER) {
			KillTimer(h, UPDATE_TIMER);
			appupdate_win_check(h, WM_ROWIN_UPDATE, false);
		}
		else
			integ_timer(wp);
		return 0;
	case WM_ROWIN_INTEG:
		integ_event((int)wp, (int)lp);
		return 0;
	case WM_ROWIN_UPDATE:
		update_answer(h, (struct au_result *)lp);
		return 0;
	case WM_ROWIN_TEST:
		if (wp == 1)
			restart_now();
		else if (wp == 2) {
			show_hidden = win_show_hidden = lp != 0;
			integ_write_flag("refresh");
			rw_log("settings: hidden Windows files %s (a test)", lp ? "shown" : "left out");
		} else if (wp == 3)
			about(h);
		else if (wp == 4)
			strip_show();
		else if (wp == 5)
			set_hide_menu(h, lp != 0);
		else if (wp == 6) {
			scale_mode = lp >= 0 && lp <= 2 ? (int)lp : 0;
			force_draw = 1;
			resized(h);
		} else if (wp == 7) {
			hires_on = lp != 0;
			hires_check(h);
		}
		return 0;
	case WM_INITMENUPOPUP:
		if ((HMENU)wp == disc_menu)
			fill_disc_menu();
		if (GetMenuState((HMENU)wp, IDM_HIRES, MF_BYCOMMAND) != (UINT)-1) {
			/* says what it needs where it can't do anything */
			bool can = hires_scale(h) > 0;
			ModifyMenuW((HMENU)wp, IDM_HIRES, MF_BYCOMMAND | MF_STRING | (hires_on ? MF_CHECKED : 0), IDM_HIRES,
				    can ? L"Hi&gh Resolution" : L"Hi&gh Resolution (needs Screen Scale 2×)");
		}
		break;
	case WM_COMMAND:
		if (LOWORD(wp) >= IDM_DISC0 && LOWORD(wp) < IDM_DISC0 + nmenu_discs) {
			const struct media_disc *d = &menu_discs[LOWORD(wp) - IDM_DISC0];
			media_hide(d->name, !d->hidden);
			return 0;
		}
		switch (LOWORD(wp)) {
		case IDM_HIDENEW:
			media_hide_new(!media_hide_new(-1));
			rw_log("settings: new discs %s", media_hide_new(-1) ? "hidden" : "shown");
			return 0;
		case IDM_QUIT: quit_reason = "Quit RoWin in the File menu"; PostMessageW(h, WM_CLOSE, 0, 0); return 0;
		case IDM_RESTART: restart_ask(h); return 0;
		case IDM_BUTTONS:
			ro_order = !ro_order;
			put_bool(L"RISCOSButtonOrder", ro_order);
			tick_item(IDM_BUTTONS, ro_order);
			return 0;
		case IDM_CONFIRM:
			confirm_quit = !confirm_quit;
			put_bool(L"ConfirmQuit", confirm_quit);
			tick_item(IDM_CONFIRM, confirm_quit);
			return 0;
		case IDM_HIDDEN: set_hidden(!show_hidden); return 0;
		case IDM_SCALE0: case IDM_SCALE1: case IDM_SCALE2: {
			/* the window stays; RISC OS's desktop gets the size that
			   fills it at the new scale */
			scale_mode = (int)(LOWORD(wp) - IDM_SCALE0);
			DWORD v = (DWORD)scale_mode;
			reg_put(L"ScreenScale", REG_DWORD, &v, sizeof v);
			CheckMenuRadioItem(menubar, IDM_SCALE0, IDM_SCALE2, LOWORD(wp), MF_BYCOMMAND);
			rw_log("settings: screen scale %s", scale_mode ? (scale_mode == 1 ? "1x" : "2x") : "as Windows's");
			force_draw = 1;
			InvalidateRect(h, NULL, FALSE);
			resized(h);
			return 0;
		}
		case IDM_SHARES:
			show_shares = !show_shares;
			put_bool(L"ShowNetworkShares", show_shares);
			tick_item(IDM_SHARES, show_shares);
			media_show_network(show_shares);
			rw_log("settings: network shares %s the icon bar", show_shares ? "on" : "off");
			return 0;
		case IDM_LOCAL:
			show_local = !show_local;
			put_bool(L"ShowLocalDrives", show_local);
			tick_item(IDM_LOCAL, show_local);
			media_show_local(show_local);
			rw_log("settings: local drives %s the icon bar", show_local ? "on" : "off");
			return 0;
		case IDM_UNTESTED: set_untested(!untested_on()); return 0;
		case IDM_UPDSTART: set_update_check(!update_check_on()); return 0;
		case IDM_UPDCHECK:
			if (!appupdate_win_check(h, WM_ROWIN_UPDATE, true))
				ask(h, L"RoWin is already looking", L"A check or a download for a new version is on its way.", NULL, 0, 0,
				    NULL, NULL, TD_INFORMATION_ICON);
			return 0;
		case IDM_HIRES:
			hires_on = !hires_on;
			put_bool(L"HighResolution", hires_on);
			tick_item(IDM_HIRES, hires_on);
			rw_log("settings: High Resolution %s", hires_on ? "on" : "off");
			hires_check(h);
			return 0;
		case IDM_HIDEMENU: set_hide_menu(h, !hide_menu); return 0;
		case IDM_REPORT: report_problem(h); return 0;
		case IDM_EXTLOG: extlog_toggle(h); return 0;
		case IDM_STRICT: strict_toggle(h); return 0;
		case IDM_EXACT: exact_toggle(h); return 0;
		case IDM_FULL: set_full(h, !full); return 0;
		case IDM_STATUS: set_status(h, !show_status); return 0;
		case IDM_LOG: show_log(h); return 0;
		case IDM_ABOUT: about(h); return 0;
		case IDM_SHELL_PS:
		case IDM_SHELL_CMD: {
			DWORD v = LOWORD(wp) == IDM_SHELL_CMD;
			reg_put(L"RiSHShell", REG_DWORD, &v, sizeof v);
			CheckMenuRadioItem(menubar, IDM_SHELL_PS, IDM_SHELL_CMD, v ? IDM_SHELL_CMD : IDM_SHELL_PS,
					   MF_BYCOMMAND);
			return 0;
		}
		}
		break;
	case WM_PRINTCLIENT:
		draw(h, (HDC)wp);
		return 0;
	case WM_GETMINMAXINFO:	/* a mode as big as the display, or bigger, isn't cut down */
		((MINMAXINFO *)lp)->ptMaxTrackSize.x = 16384;
		((MINMAXINFO *)lp)->ptMaxTrackSize.y = 16384;
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_ROWIN_MODE:
		window_state(h, &pre_mode.wp, pre_mode.wh);
		pre_mode.at = GetTickCount64();
		pre_mode.valid = true;
		fit_window(h);
		return 0;
	case WM_DPICHANGED: {	/* moved to a screen with another scale: Windows's suggested size */
		RECT *r = (RECT *)lp;
		SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
		return 0;
	}
	/* the desktop follows the window: when a drag ends, or on maximise and restore */
	case WM_ENTERSIZEMOVE:
		in_move = true;
		break;
	case WM_EXITSIZEMOVE:
		in_move = false;
		resized(h);
		save_window(h);
		return 0;
	case WM_ROWIN_FULL:
		set_full(h, !full);
		return 0;
	case WM_SYSCOMMAND:
		/* the menu bar by the mouse only: Alt and F10 are RISC OS's */
		if ((wp & 0xFFF0) == SC_KEYMENU)
			return 0;
		break;
	case WM_SIZE:
		if (wp == SIZE_MAXIMIZED || (wp == SIZE_RESTORED && was_max))
			resized(h);
		was_max = wp == SIZE_MAXIMIZED;
		break;
	/* closing (the close box, Alt-F4) asks first, as RoMac does: RISC OS
	   stops at once, unsaved work and all */
	case WM_CLOSE:
		if (quit_ok(h)) {
			/* each way of quitting says which in the log (David, 18 November:
			   a clean quit told from a crash) */
			rw_log("quitting cleanly: %s", quit_reason ? quit_reason : "the window's close button (or the taskbar)");
			save_window(h);
			DestroyWindow(h);
		}
		quit_reason = NULL;
		return 0;
	/* Windows signing out, restarting or shutting down: no question (as
	   RoMac at a logout), logged, and RoWin's place kept */
	case WM_QUERYENDSESSION:
		return TRUE;
	case WM_ENDSESSION:
		if (wp) {
			rw_log("quitting cleanly: Windows is %s", (lp & ENDSESSION_LOGOFF) ? "signing out" : "shutting down or restarting");
			save_window(h);
			fflush(NULL);
			ExitProcess(0);
		}
		return 0;
	case WM_MOUSEMOVE:
		if (captured)
			return 0;
		strip_pointer(GET_Y_LPARAM(lp));
		if (wp & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON | MK_XBUTTON1 | MK_XBUTTON2)) {
			/* a little way out of the window with a button held: a
			   drag out of RISC OS, perhaps (win/integ.c) */
			RECT rc;
			GetClientRect(h, &rc);
			InflateRect(&rc, (int)(6 * scale_of(h)), (int)(6 * scale_of(h)));
			POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
			if (button_held >= 0 && integ_moved(button_held, !PtInRect(&rc, pt)))
				return 0;
		}
		pointer(h, lp);
		return 0;
	/* RISC OS's order, as RoMac's default: left Select, middle (a wheel's
	   click) Menu, right Adjust. RUNWAY_BUTTONS=windows: right Menu, middle
	   Adjust, for a mouse with no middle button. */
	/* back and forward (buttons 4 and 5) are Menu too, as RoMac's other
	   buttons: an Evoluent mouse's Mouse Manager sends its wheel click as
	   forward */
	case WM_LBUTTONDOWN: case WM_MBUTTONDOWN: case WM_RBUTTONDOWN: case WM_XBUTTONDOWN: {
		/* the first press of each: which button Windows says it is (a
		   mouse's own software can change what its buttons send) */
		static bool seen[5];
		int b = m == WM_LBUTTONDOWN ? 0 : m == WM_MBUTTONDOWN ? 1 : m == WM_RBUTTONDOWN ? 2 :
			GET_XBUTTON_WPARAM(wp) & XBUTTON2 ? 4 : 3;
		if (!seen[b]) {
			seen[b] = true;
			static const char *const wn[] = { "left", "middle", "right", "back (4)", "forward (5)" };
			int k = button_key(m);
			rw_log("mouse: Windows's %s button is RISC OS's %s", wn[b],
			       k == 0x70 ? "Select" : k == 0x71 ? "Menu" : "Adjust");
		}
	}
		/* after Ctrl+Alt let the mouse go, a click on RISC OS's screen
		   takes it again (the click itself isn't sent) */
		if (!captured && released_by_user && !ro_ptr_shown && over_screen(h)) {
			released_by_user = false;
			swallow_button = (int)m;
			capture_mouse(h);
			return m == WM_XBUTTONDOWN ? TRUE : 0;
		}
		SetCapture(h);
		if (!captured)
			pointer(h, lp);
		mods_sync();
		key(button_key(m), true);
		button_held = button_key(m);
		integ_pressed();
		return m == WM_XBUTTONDOWN ? TRUE : 0;
	case WM_LBUTTONUP: case WM_MBUTTONUP: case WM_RBUTTONUP: case WM_XBUTTONUP:
		if (swallow_button >= 0 && (UINT)swallow_button == m - 1) {
			swallow_button = -1;
			return m == WM_XBUTTONUP ? TRUE : 0;
		}
		if (integ_released()) {
			held[button_key(m)] = false;	/* (sent up already, or by the drag out) */
			if (!(wp & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
				ReleaseCapture();
			return m == WM_XBUTTONUP ? TRUE : 0;
		}
		if (!captured)
			pointer(h, lp);
		key(button_key(m), false);
		if (!(wp & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
			ReleaseCapture();
		return m == WM_XBUTTONUP ? TRUE : 0;
	/* KVMWheel's keys: &1F0 up, &1F1 down, &1F2 left, &1F3 right */
	case WM_INPUT:
		raw_move(h, lp);
		break;
	case WM_MOUSEWHEEL:
		wheel(&wheel_y, GET_WHEEL_DELTA_WPARAM(wp), 0x1F0, 0x1F1);
		return 0;
	case WM_MOUSEHWHEEL:
		wheel(&wheel_x, GET_WHEEL_DELTA_WPARAM(wp), 0x1F3, 0x1F2);
		return 0;
	case WM_KEYDOWN: case WM_SYSKEYDOWN:
		if (m == WM_SYSKEYDOWN && wp == VK_F4) {
			quit_reason = "Alt+F4";
			break;	/* Alt-F4 closes the window */
		}
		if (m == WM_SYSKEYDOWN && wp == VK_RETURN) {	/* Alt-Enter: full screen, or not */
			if (!(lp & (1 << 30)))
				set_full(h, !full);
			return 0;
		}
		/* captured: Ctrl+Alt lets the mouse go */
		if (captured && (wp == VK_CONTROL || wp == VK_MENU) && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) < 0) {
			released_by_user = true;
			release_mouse(h);
			release_all();
			return 0;
		}
		/* Ctrl-V: Windows's clipboard given to RISC OS first if it's
		   new; copied files or an image go to the window with the caret */
		if (m == WM_KEYDOWN && wp == 'V' && GetKeyState(VK_CONTROL) < 0 && !(lp & (1 << 30)) && integ_paste())
			return 0;
		if (!(lp & (1 << 30)))	/* RISC OS repeats keys itself */
			key(riscos_key(wp, lp), true);
		return 0;
	case WM_KEYUP: case WM_SYSKEYUP:
		key(riscos_key(wp, lp), false);
		return 0;
	case WM_CHAR: case WM_SYSCHAR:
		return 0;
	case WM_KILLFOCUS:
		release_all();
		release_mouse(h);
		return 0;
	case WM_DESTROY:
		appupdate_win_install();	/* a new version of RoWin downloaded */
		rw_log("screen: the window closed");
		if (getenv("TARMAC_EXIT_PROFILE") || getenv("TARMAC_COMPILE_PROFILE") || getenv("TARMAC_FLAT_FAULTS"))	/* each thread's profile, as RoMac's */
			threads_destroy_for_profile(3);
		fflush(NULL);
		_exit(0);
	}
	return DefWindowProcW(h, m, wp, lp);
}

/* Can any of the window be seen? Not when it's minimised, on another
   virtual desktop (cloaked), or wholly under other windows (nothing left to
   draw in). RISC OS runs on. */
static bool window_seen(HWND h)
{
	if (IsIconic(h))
		return false;
	DWORD cloaked = 0;
	if (SUCCEEDED(DwmGetWindowAttribute(h, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof cloaked)) && cloaked)
		return false;
	HDC dc = GetDC(h);
	RECT r;
	int k = GetClipBox(dc, &r);
	ReleaseDC(h, dc);
	return k != NULLREGION;
}

/* Drawing, in step with the display: each frame after Windows's compositor
   has shown the last (DwmFlush), not on a timer, so motion is even.
   RUNWAY_PAINT_LOG=1 reports frames and drawing time each second. */
static void *paint_thread(void *arg)
{
	HWND h = arg;
	bool log = rw_getenv("RUNWAY_PAINT_LOG") != NULL;
	uint64_t next = win_clock_ns(1) + 1000000000ull, busy = 0;
	unsigned frames = 0;
	for (;;) {
		if (FAILED(DwmFlush()))
			Sleep(16);	/* no compositor (a hidden desktop) */
		/* none of it seen: nothing drawn, and the latest at once when
		   it can be */
		static bool shown = true;
		bool s = window_seen(h);
		if (s != shown) {
			shown = s;
			if (s)
				force_draw = 1;
			static int said;	/* (the first few: a busy desktop would fill the log) */
			if (log || said++ < 6)
				rw_log("screen: %s", s ? "seen again: drawing" : "none of it can be seen: not drawing");
		}
		if (!s) {
			Sleep(50);
			continue;
		}
		/* A screen at rest (no change, and no key or move, for half a
		   second) is looked at 30 times a second: looking means
		   reading all of it. The first change brings back every frame. */
		static uint64_t last_change, last_look;
		uint64_t now = win_clock_ns(1);
		bool hint = hint_until > 0;
		if (!hint && !force_draw && now - last_change > 500000000ull && now - last_input > 500000000ull &&
		    now - last_look < 30000000ull)
			continue;
		last_look = now;
		/* only when RISC OS's screen changed (or the hint is showing) */
		if (!screen_changed() && !hint)
			continue;
		last_change = now;
		uint64_t t0 = win_clock_ns(1);
		HDC dc = GetDC(h);
		draw_part(h, dc, !hint && !classic_screen());
		ReleaseDC(h, dc);
		InterlockedIncrement(&paint_frames);
		uint64_t t1 = win_clock_ns(1);
		busy += t1 - t0;
		frames++;
		if (log && t1 >= next) {
			rw_log("screen: %u frames, %.1f ms drawing each", frames, frames ? busy / 1e6 / frames : 0.0);
			frames = 0;
			busy = 0;
			next += 1000000000ull;
		}
	}
	return NULL;
}

static void *gui_thread(void *arg)
{
	(void)arg;
	/* RISC OS's pixels as the screen's, not scaled up by Windows */
	HMODULE u = GetModuleHandleW(L"user32.dll");
	BOOL (WINAPI *aware)(HANDLE) = (BOOL (WINAPI *)(HANDLE))(void *)GetProcAddress(u, "SetProcessDpiAwarenessContext");
	if (aware)
		aware((HANDLE)-4);	/* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
	HINSTANCE hi = GetModuleHandleW(NULL);
	WNDCLASSEXW wc = { .cbSize = sizeof wc, .style = CS_HREDRAW | CS_VREDRAW, .lpfnWndProc = wndproc,
			   .hInstance = hi, .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW),
			   .lpszClassName = L"RoWin" };
	/* RoWin's icon (David's, apps/rowin/icons, resource 1 of RoWin.exe), at
	   the sizes Windows wants; runway.exe has none: Windows's own */
	wc.hIcon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
				     GetSystemMetrics(SM_CYICON), 0);
	wc.hIconSm = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
				       GetSystemMetrics(SM_CYSMICON), 0);
	if (!wc.hIcon)
		wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
	RegisterClassExW(&wc);
	HDC sdc = GetDC(NULL);
	double sc = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0;
	ReleaseDC(NULL, sdc);
	RECT r = { 0, 0, (int)(1024 * sc), (int)(768 * sc) + (int)(26 * sc + 0.5) };
	AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, TRUE, 0);	/* (with the menu bar and status bar) */
	HWND h = CreateWindowExW(0, L"RoWin", L"RoWin", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				 r.right - r.left, r.bottom - r.top, NULL, NULL, hi, NULL);
	if (!h) {
		rw_log("screen: no window (%lu)", GetLastError());
		return NULL;
	}
	hwnd = h;
	DWORD sb = 1;
	if (reg_get(L"StatusBar", &sb, sizeof sb))
		show_status = sb != 0;
	read_settings();
	make_menus(h);
	if (hide_menu)
		SetMenu(h, NULL);	/* (Auto-Hide the Menu Bar) */
	raw_input_on(h);
	title(h);
	/* RISC OS resetting itself (the Task Manager's Restart): RoWin starts it again */
	extern void (*host_restart_hook)(void);
	host_restart_hook = restart_now;
	/* a new version of RoWin: the last one's files gone, and a check a
	   little after the start (not in tests, unless RUNWAY_UPDATE_MANIFEST) */
	appupdate_win_cleanup();
	if (update_check_on() && (!rw_getenv("RUNWAY_EVENTS") || rw_getenv("RUNWAY_UPDATE_MANIFEST")))
		SetTimer(h, UPDATE_TIMER, 4000, NULL);
	SetTimer(h, STATUS_TIMER, 500, NULL);
	integ_init(h);	/* the clipboard, drops and drags out (the !RoWin task) */
	SetTimer(h, INTEG_TIMER, 16, NULL);
	fit_window(h);
	/* RUNWAY_WINDOW=quiet (tests): shown without taking the keyboard */
	const char *v = rw_getenv("RUNWAY_WINDOW");
	WINDOWPLACEMENT wp;
	DWORD was_full = 0;
	if (v && !strcmp(v, "quiet"))
		ShowWindow(h, SW_SHOWNOACTIVATE);
	else if (remember && reg_get(L"Placement", &wp, sizeof wp) && wp.length == sizeof wp &&
		 MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONULL)) {
		/* where it was last time, if that's still on a screen */
		wp.showCmd = wp.showCmd == SW_SHOWMAXIMIZED ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
		wp.flags = 0;
		SetWindowPlacement(h, &wp);
		SetForegroundWindow(h);
		if (reg_get(L"FullScreen", &was_full, sizeof was_full) && was_full)
			set_full(h, true);
	} else {
		ShowWindow(h, SW_SHOWNORMAL);
		SetForegroundWindow(h);
	}
	pthread_t pt;
	pthread_create(&pt, NULL, paint_thread, h);
	pthread_detach(pt);
	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return NULL;
}

static char **env_set(char **envp, const char *name, const char *value, bool keep)
{
	size_t l = strlen(name), n = 0;
	for (; envp[n]; n++)
		if (!strncmp(envp[n], name, l) && envp[n][l] == '=') {
			if (keep)
				return envp;
			break;
		}
	char *v = malloc(l + strlen(value) + 2);
	sprintf(v, "%s=%s", name, value);
	if (envp[n]) {
		envp[n] = v;
		return envp;
	}
	char **e = malloc((n + 2) * sizeof *e);
	memcpy(e, envp, n * sizeof *e);
	e[n] = v;
	e[n + 1] = NULL;
	return e;
}

char **win_kvm_prepare(char **envp)
{
	win_fds_init();
	envp = net_env(envp, win_root());	/* the name servers */
	cmd_win_init(win_root());	/* Windows commands for *Linux and RiSH */
	media_win_init(win_root());	/* the PC's drives on the icon bar */
	const char *dir = rw_getenv("RUNWAY_HEADLESS"), *v;
	bool window = (v = rw_getenv("RUNWAY_WINDOW")) && *v && strcmp(v, "0");
	if ((!dir || !*dir) && !window)
		return envp;
	if (dir)
		snprintf(outdir, sizeof outdir, "%s", dir);
	if (window)
		interval = total = 0;
	if ((v = rw_getenv("RUNWAY_HEADLESS_INTERVAL")))
		interval = atof(v);
	if ((v = rw_getenv("RUNWAY_HEADLESS_SECS")))
		total = atof(v);
	const char *script = rw_getenv("RUNWAY_HEADLESS_SCRIPT");
	FILE *f = script ? fopen(script, "r") : NULL;
	char line[256];
	while (f && nev < 256 && fgets(line, sizeof line, f)) {
		struct ev *e = &evs[nev];
		memset(e, 0, sizeof *e);
		if (line[0] == '#' || sscanf(line, "%lf %15s", &e->t, e->what) < 2)
			continue;
		char *p = strstr(line, e->what) + strlen(e->what);
		if (!strcmp(e->what, "shot") || !strcmp(e->what, "wshot") || !strcmp(e->what, "wbar") || !strcmp(e->what, "ashot") || !strcmp(e->what, "mshot") || !strcmp(e->what, "pshot"))
			sscanf(p, "%63s", e->name);
		else
			sscanf(p, "%i %i %i", &e->a, &e->b, &e->c);
		nev++;
	}
	if (f)
		fclose(f);
	int fd;
	kvm = win_seq_pair(31, &fd);
	char num[16];
	snprintf(num, sizeof num, "%d", fd);
	envp = env_set(envp, "RISC_OS_SocketKVM_Socket", num, false);
	/* strict hardware mode: StrictHW$On for !Boot's StrictHW (stricthw.c) */
	if (stricthw_on())
		envp = env_set(envp, "RISC_OS_StrictHW_On", "1", true);
	/* the desktop's size: last time's in the window, else 1024 x 768 */
	remember = window && strcmp(rw_getenv("RUNWAY_WINDOW"), "quiet") != 0;
	DWORD wh[2];
	char ws[16] = "1024", hs[16] = "768";
	if (remember && reg_get(L"Desktop", wh, sizeof wh) && wh[0] >= 320 && wh[1] >= 200 && wh[0] <= 8192 && wh[1] <= 8192) {
		snprintf(ws, sizeof ws, "%lu", (unsigned long)wh[0]);
		snprintf(hs, sizeof hs, "%lu", (unsigned long)wh[1]);
	}
	envp = env_set(envp, "RISC_OS_ROL_ScreenWidth", ws, true);
	envp = env_set(envp, "RISC_OS_ROL_ScreenHeight", hs, true);
	pthread_t th;
	if (window) {
		pthread_create(&th, NULL, gui_thread, NULL);
		pthread_detach(th);
	}
	pthread_create(&th, NULL, kvm_thread, NULL);
	pthread_detach(th);
	rw_log("screen: SocketKVM on descriptor %d, %s%s%s", fd, window ? "the window" : "headless",
	       outdir[0] ? ", screenshots to " : "", outdir);
	return envp;
}
