/*
 * macwin.m
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway's macOS window: a SocketKVM front end inside the process. RISC OS
 * sends its screen (a memfd, which here is a file descriptor in this same
 * process), its mode and palette over one end of a socket pair; the window
 * shows the screen and sends the keyboard and mouse back as RISC OS
 * low-level key numbers and pointer positions.
 *
 * Under the screen, a status bar shows how fast the processor is going:
 * guest instructions a second, screen updates a second, SWIs a second and
 * the host CPU Runway is using.
 */
#import <Carbon/Carbon.h>
#import <IOKit/IOKitLib.h>
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import "appupdate_mac.h"
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <crt_externs.h>
#include <dirent.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "tarmac.h"

#include "macwin.h"
#include "display.h"

void risc3d_stop(void);	/* RISC3D's player stopped (engine/mac/risc3d.c) */
void host_restart_self(void);
bool stricthw_on(void);	/* strict hardware mode, read once at the start (engine/stricthw.c) */
bool exactcount_on(void);	/* Exact Instruction Counting, read once at the start (engine/thread.c) */
void rw_log(const char *fmt, ...);
const char *rw_getenv(const char *name);

/* The protocol's messages (as tools/runway-headless.c has them). */
enum { R_MOUSE = 0, R_KEYDOWN = 1, R_KEYUP = 2, R_MODE_SYNC = 3, R_RESIZE = 4, R_CLOSE = 5, R_VERSION = 6,
       R_MOUSE_REL = 7 };
enum { C_MODE_CHANGE = 0, C_SET_PALETTE = 1, C_POINTER = 2, C_VERSION = 6, C_ACTIVESCREEN = 7, C_STARTSCREEN = 8,
       C_LEDS = 9, C_POINTER_POS = 10 };
/* RISC OS's keyboard LEDs (C_LEDS: bit 0 Caps Lock, 1 Num Lock), -1 until it
   says; we report protocol version 2 (as rol-fb: "it sets the keyboard
   LEDs"), so SocketKVM sends them */
static volatile int ro_leds = -1;
/* RISC OS's pointer, as SocketKVM tells front ends of version 3: whether it
   is on (c_pointer's visible flag; off while a game has it hidden), its
   active point in the shape, and where RISC OS has that point (c_pointer_pos,
   sent only while the pointer is on). See "the mouse for games" below. */
static volatile int ro_ptr_shown = 1;
static volatile int ro_ptr_ax, ro_ptr_ay;
static volatile int ro_ptr_x = -1, ro_ptr_y = -1;
static volatile bool leds_pending;
static double leds_sent;
struct report { int32_t reason; uint32_t a, b, c; };

#define SCREEN_MAX (100u << 20)

static int sock = -1;
static pthread_mutex_t scr_lock = PTHREAD_MUTEX_INITIALIZER;
static int screen_fd = -1;
static unsigned char *pixels;
static int width = 0, height = 0, log2bpp = -1, row_bytes;
/* The shape of a RISC OS pixel on the Mac, as a monitor showed the mode: the
   mode change doesn't give the eigen factors, so the old low-resolution modes
   are known by their size. 320 x 480 or 320 x 400 (a VGA-timed mode at half
   the pixel rate) fill a 4:3 screen with pixels twice as wide as tall;
   640 x 256 or 640 x 200 (TV-timed) with pixels twice as tall as wide.
   Every other mode, the desktop's included, has square pixels. */
static double pix_w = 1, pix_h = 1;	/* points; half a one in High Resolution (pix_update) */
static int asked_w, asked_h;	/* the last mode request_mode sent: a desktop the window's size */
static double asked_at;	/* when it asked for a mode that hasn't come yet; else 0 */
static double asked_win_w, asked_win_h;	/* the window's screen area (points) when it asked */

static int asked_e = 1;		/* and its eigen factors: 0 in High Resolution */
static uint32_t modeflags, palette[256], start_addr, active_addr;
static bool have_start, have_active;
static int req_w = 1024, req_h = 768;
static const char *engine_name = "native";

static double now_s_(void);
static bool scripted;	/* RUNWAY_EVENTS: the script's input only */
static bool quit_confirmed;	/* a scripted quit: no question */
static bool restart_requested;	/* Restart RISC OS: Runway runs again as it quits */
static bool show_status = true;	/* the ShowStatusBar setting */
static bool sizing_self;	/* RoMac is resizing the window to a mode */
/* A resize while RISC OS's pointer is off (a game has the mouse): no new
   mode under the game, which keeps the screen size it started with (Quake
   3's mouse went far off scale); the picture is scaled to the window, and
   the window's mode is asked for once the pointer has been back on a
   second (the game quit) */
static bool mode_deferred;
static double ptr_on_since;
static double hold_frame_until;	/* after a restart: modes on the way to the old one keep the window */
static bool script_zoom;	/* the test script's "zoom" */

static double last_input;	/* when RISC OS was last sent a key or a move */

static void send_report(int reason, uint32_t a, uint32_t b, uint32_t c)
{
	struct report r = { reason, a, b, c };
	if (reason != R_MODE_SYNC && reason != R_VERSION)
		last_input = now_s_();
	if (send(sock, &r, sizeof r, 0) < 0 && errno != EAGAIN)
		perror("runway: window: send");
}

/* ---- messages from RISC OS ---- */

static void *reader(void *arg)
{
	(void)arg;
	union { int32_t reason; uint32_t w[80]; } c;
	for (;;) {
		union { char buf[CMSG_SPACE(sizeof(int)) * 2]; struct cmsghdr align; } ctl;
		struct iovec iov = { &c, sizeof c };
		struct msghdr msg = { 0 };
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = ctl.buf;
		msg.msg_controllen = sizeof ctl.buf;
		ssize_t s = recvmsg(sock, &msg, 0);
		if (s < 0 && errno == EINTR)
			continue;
		if (s <= 0)
			return NULL;
		pthread_mutex_lock(&scr_lock);
		for (struct cmsghdr *m = CMSG_FIRSTHDR(&msg); m; m = CMSG_NXTHDR(&msg, m))
			if (m->cmsg_level == SOL_SOCKET && m->cmsg_type == SCM_RIGHTS) {
				int fd;
				memcpy(&fd, CMSG_DATA(m), sizeof fd);
				if (screen_fd >= 0)
					close(screen_fd);
				screen_fd = fd;
				if (mmap(pixels, SCREEN_MAX, PROT_READ, MAP_FIXED | MAP_SHARED, fd, 0) == MAP_FAILED)
					perror("runway: window: mmap screen");
			}
		if (s >= 4)
			switch (c.reason) {
			case C_MODE_CHANGE: {
				int extra = 0;
				log2bpp = (int)c.w[2];
				width = (int)c.w[6];
				height = (int)c.w[12];
				asked_at = 0;
				modeflags = 0;
				for (int k = 17; k + 1 < 80 && c.w[k] != 0xFFFFFFFFu; k += 2)
					switch (c.w[k]) {
					case 14: extra = (int)c.w[k + 1]; break;
					case 16: modeflags = c.w[k + 1]; break;
					}
				row_bytes = ((width << log2bpp) >> 3) + extra;
				send_report(R_MODE_SYNC, 0, 0, 0);
				break;
			}
			case C_SET_PALETTE:
				if (c.w[3] == 0 && c.w[2] < 256)
					palette[c.w[2]] = c.w[1] >> 8;	/* 0x00BBGGRR */
				break;
			case C_VERSION:
				/* 3: we take relative moves (ev_mouse_rel) and want
				   the pointer's position (c_pointer_pos) and when it
				   goes off: SocketKVM from 5.31-29 (8 November 2026). 4: we
				   draw 2, 4 and 16 colours, which it offers from 5.31-46 */
				send_report(R_VERSION, 4, 0, 0);
				break;
			case C_POINTER:	/* width, height, active x, y; visible */
				if (s >= 9) {
					if ((c.w[1] >> 8) & 0xFF) {
						ro_ptr_ax = (int)((c.w[1] >> 16) & 0xFF);
						ro_ptr_ay = (int)(c.w[1] >> 24);
					}
					ro_ptr_shown = (c.w[2] & 0xFF) != 0;
					if (rw_getenv("RUNWAY_POINTER_LOG"))
						rw_log("window: RISC OS's pointer %s", ro_ptr_shown ? "on" : "off");
				}
				break;
			case C_POINTER_POS:	/* its top left: the active point added */
				if (s >= 12) {
					ro_ptr_x = (int32_t)c.w[1] + ro_ptr_ax;
					ro_ptr_y = (int32_t)c.w[2] + ro_ptr_ay;
					ro_ptr_shown = 1;	/* (sent only while it is on) */
					if (rw_getenv("RUNWAY_POINTER_LOG"))
						rw_log("window: RISC OS's pointer at %d, %d", ro_ptr_x, ro_ptr_y);
				}
				break;
			case C_ACTIVESCREEN:
				active_addr = c.w[1];
				have_active = true;
				break;
			case C_LEDS:
				ro_leds = (int)(c.w[1] & 7);
				leds_pending = false;
				if (rw_getenv("RUNWAY_LED_LOG"))
					rw_log("window: RISC OS's LEDs %d (Caps %s, Num %s)", ro_leds, ro_leds & 1 ? "on" : "off", ro_leds & 2 ? "on" : "off");
				break;
			case C_STARTSCREEN:
				start_addr = c.w[1];
				have_start = true;
				break;
			}
		pthread_mutex_unlock(&scr_lock);
	}
}

/* The screen as shown: only what changed since the last tick is copied
   and converted. grab() compares the screen with its copy (last_raw) row by
   row, narrowing each changed row to its changed bytes, so each tick finds
   one changed rectangle; it copies only that into last_raw, and converts
   only that into an IOSurface, which Core Animation shows as it is (no
   upload of the whole screen). Three surfaces are used in turn, so the one
   written isn't one still on the way to the display; each keeps the
   rectangle it has missed (stale), brought up to date when its turn comes.
   current_image() makes a whole CGImage from last_raw, only when asked for
   one (screenshots, the drag-out check). RUNWAY_FULL_FRAMES=1 converts the
   whole screen every time something changes (for comparing). */
static uint8_t *last_raw;
static size_t last_raw_len;
static int shown_w, shown_h, shown_l2 = -1, shown_rb;	/* last_raw's shape */
static uint32_t shown_mf, shown_pal[256];
struct drect { int x0, y0, x1, y1; };	/* pixels, x1 and y1 past the end; empty if x0 >= x1 */
#define NSURF 3
static IOSurfaceRef surf[NSURF];
static struct drect stale[NSURF];
static int surf_w, surf_h, surf_cur;
uint64_t grab_px_converted;	/* (for the status line) */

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

/* one RISC OS pixel as R, G, B (as the CGImage path has always shown them) */
static inline void ro_rgb(const uint8_t *row, int x, int l2, uint32_t mf, const uint32_t *pal, uint32_t *r,
			  uint32_t *g, uint32_t *b)
{
	uint32_t px;
	if (l2 == 5) {
		memcpy(&px, row + 4 * x, 4);
		*r = px & 255; *g = (px >> 8) & 255; *b = (px >> 16) & 255;
	} else if (l2 == 4) {
		px = (uint32_t)row[2 * x] | (uint32_t)row[2 * x + 1] << 8;
		if (mf & (1u << 12)) {	/* 5-6-5 */
			*r = (px & 31) << 3; *g = ((px >> 5) & 63) << 2; *b = ((px >> 11) & 31) << 3;
		} else {
			*r = (px & 31) << 3; *g = ((px >> 5) & 31) << 3; *b = ((px >> 10) & 31) << 3;
		}
	} else {
		int bpp = 1 << l2;
		px = (row[(x * bpp) >> 3] >> ((x * bpp) & 7)) & ((1u << bpp) - 1);
		px = pal[px];
		*r = px & 255; *g = (px >> 8) & 255; *b = (px >> 16) & 255;
	}
	if (mf & (1u << 14)) {	/* RGB, not BGR, order */
		uint32_t t = *r; *r = *b; *b = t;
	}
}

/* last_raw's rectangle d into a BGRA surface */
static void convert_rect(IOSurfaceRef s, struct drect d)
{
	if (d.x0 >= d.x1 || d.y0 >= d.y1)
		return;
	IOSurfaceLock(s, 0, NULL);
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t stride = IOSurfaceGetBytesPerRow(s);
	int l2 = shown_l2;
	uint32_t mf = shown_mf;
	for (int y = d.y0; y < d.y1; y++) {
		const uint8_t *row = last_raw + (size_t)y * (size_t)shown_rb;
		uint32_t *o = (uint32_t *)(void *)(base + (size_t)y * stride);
		if (l2 == 5 && (mf & (1u << 14))) {	/* B, G, R, X bytes: BGRA already */
			const uint32_t *in = (const uint32_t *)(const void *)row;
			for (int x = d.x0; x < d.x1; x++)
				o[x] = in[x] | 0xFF000000u;
		} else if (l2 == 5) {	/* &XXBBGGRR words */
			const uint32_t *in = (const uint32_t *)(const void *)row;
			for (int x = d.x0; x < d.x1; x++) {
				uint32_t v = in[x];
				o[x] = 0xFF000000u | (v & 0xFF) << 16 | (v & 0xFF00) | ((v >> 16) & 0xFF);
			}
		} else {
			for (int x = d.x0; x < d.x1; x++) {
				uint32_t r, g, b;
				ro_rgb(row, x, l2, mf, shown_pal, &r, &g, &b);
				o[x] = 0xFF000000u | r << 16 | g << 8 | b;
			}
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
	grab_px_converted += (uint64_t)(d.x1 - d.x0) * (uint64_t)(d.y1 - d.y0);
}

static IOSurfaceRef new_surface(int w, int h)
{
	NSDictionary *p = @{
		(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4,
		(id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
	};
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
	if (s) {
		CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		CFPropertyListRef pl = CGColorSpaceCopyPropertyList(cs);
		if (pl) {
			IOSurfaceSetValue(s, kIOSurfaceColorSpace, pl);
			CFRelease(pl);
		}
		CGColorSpaceRelease(cs);
	}
	return s;
}

/* The surface to show now, or NULL if there's nothing to show or nothing
   has changed since the last tick (*changed false). */
static IOSurfaceRef grab(bool *changed)
{
	*changed = false;
	pthread_mutex_lock(&scr_lock);
	if (screen_fd < 0 || log2bpp < 0 || width <= 0 || height <= 0) {
		pthread_mutex_unlock(&scr_lock);
		return NULL;
	}
	const unsigned char *base = pixels;
	if (have_start && have_active && active_addr >= start_addr)
		base += active_addr - start_addr;
	struct stat st;
	size_t len = (size_t)row_bytes * (size_t)height;
	if (fstat(screen_fd, &st) || (size_t)st.st_size < (size_t)(base - pixels) + len) {
		static double said;
		if (rw_getenv("RUNWAY_STATUS") && now_s_() - said > 2) {
			said = now_s_();
			rw_log("window: screen not shown: %dx%d (%d bytes a row) at %#zx past the start (start %#x, active %#x), screen memory %lld bytes",
			       width, height, row_bytes, (size_t)(base - pixels), start_addr, active_addr, (long long)st.st_size);
		}
		pthread_mutex_unlock(&scr_lock);
		return NULL;
	}
	int w = width, h = height, l2 = log2bpp, rb = row_bytes;
	uint32_t mf = modeflags;
	bool full = !last_raw || last_raw_len != len || w != shown_w || h != shown_h || l2 != shown_l2 ||
		    rb != shown_rb || mf != shown_mf || (l2 < 4 && memcmp(palette, shown_pal, sizeof shown_pal));
	struct drect d = {0, 0, 0, 0};
	if (full) {
		if (last_raw_len != len) {
			free(last_raw);
			last_raw = malloc(len);
			last_raw_len = len;
		}
		memcpy(last_raw, base, len);
		memcpy(shown_pal, palette, sizeof shown_pal);
		shown_w = w, shown_h = h, shown_l2 = l2, shown_rb = rb, shown_mf = mf;
		d = (struct drect){0, 0, w, h};
	} else {
		/* the changed rows, and the changed bytes in them */
		int y0 = -1, y1 = -1;
		size_t bx0 = (size_t)rb, bx1 = 0;
		for (int y = 0; y < h; y++) {
			const uint8_t *a = base + (size_t)y * (size_t)rb, *b = last_raw + (size_t)y * (size_t)rb;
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
		if (y0 < 0) {
			pthread_mutex_unlock(&scr_lock);
			return NULL;
		}
		for (int y = y0; y <= y1; y++)
			memcpy(last_raw + (size_t)y * (size_t)rb + bx0, base + (size_t)y * (size_t)rb + bx0, bx1 - bx0);
		int bpp = 1 << l2;
		int x0 = (int)(bx0 * 8 / (size_t)bpp), x1 = (int)((bx1 * 8 + (size_t)bpp - 1) / (size_t)bpp);
		d = (struct drect){x0, y0, x1 < w ? x1 : w, y1 + 1};
		static int full_frames = -1;
		if (full_frames < 0)
			full_frames = rw_getenv("RUNWAY_FULL_FRAMES") != NULL;
		if (full_frames)
			d = (struct drect){0, 0, w, h};
	}
	pthread_mutex_unlock(&scr_lock);
	*changed = true;

	if (!surf[0] || surf_w != w || surf_h != h) {
		for (int i = 0; i < NSURF; i++) {
			if (surf[i])
				CFRelease(surf[i]);
			surf[i] = new_surface(w, h);
			stale[i] = (struct drect){0, 0, w, h};
		}
		surf_w = w, surf_h = h;
		if (!surf[0] || !surf[1] || !surf[2])
			return NULL;
	}
	for (int i = 0; i < NSURF; i++)
		drect_add(&stale[i], d);
	int next = (surf_cur + 1) % NSURF;
	convert_rect(surf[next], stale[next]);
	stale[next] = (struct drect){0, 0, 0, 0};
	surf_cur = next;
	return surf[next];
}

static CGImageRef current_image(void);

/* The way before changed-area updates (0.1 releases), kept to fall back
   on: the whole screen compared, copied and made into a CGImage whenever
   anything changed. On with RUNWAY_CLASSIC_SCREEN=1, or
   "defaults write com.davidsharp.romac ClassicScreenUpdates -bool YES"
   (read when RoMac starts). */
static bool classic_screen(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = rw_getenv("RUNWAY_CLASSIC_SCREEN");
		on = e ? *e && *e != '0' : [NSUserDefaults.standardUserDefaults boolForKey:@"ClassicScreenUpdates"];
		if (on)
			rw_log("window: classic screen updates (the whole screen each time)");
	}
	return on;
}

static CGImageRef grab_classic(bool *changed)
{
	*changed = false;
	pthread_mutex_lock(&scr_lock);
	if (screen_fd < 0 || log2bpp < 0 || width <= 0 || height <= 0) {
		pthread_mutex_unlock(&scr_lock);
		return NULL;
	}
	const unsigned char *base = pixels;
	if (have_start && have_active && active_addr >= start_addr)
		base += active_addr - start_addr;
	struct stat st;
	size_t len = (size_t)row_bytes * (size_t)height;
	if (fstat(screen_fd, &st) || (size_t)st.st_size < (size_t)(base - pixels) + len) {
		pthread_mutex_unlock(&scr_lock);
		return NULL;
	}
	if (last_raw && last_raw_len == len && !memcmp(last_raw, base, len)) {
		pthread_mutex_unlock(&scr_lock);
		return NULL;
	}
	if (last_raw_len != len) {
		free(last_raw);
		last_raw = malloc(len);
		last_raw_len = len;
	}
	memcpy(last_raw, base, len);
	shown_w = width, shown_h = height, shown_l2 = log2bpp, shown_rb = row_bytes, shown_mf = modeflags;
	memcpy(shown_pal, palette, sizeof shown_pal);
	pthread_mutex_unlock(&scr_lock);
	*changed = true;
	return current_image();
}

/* The screen as last shown, as a whole CGImage (made now), or NULL */
static CGImageRef current_image(void)
{
	if (!last_raw || shown_w <= 0 || shown_h <= 0)
		return NULL;
	int w = shown_w, h = shown_h, l2 = shown_l2, rb = shown_rb;
	size_t len = (size_t)rb * (size_t)h;
	bool rgb = (shown_mf & (1u << 14)) != 0;	/* RGB, not BGR, order */
	CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGImageRef img;
	if (l2 == 5) {
		/* 0x00BBGGRR words are R, G, B, X bytes; RGB order is B, G, R, X */
		CFDataRef d = CFDataCreate(NULL, last_raw, (CFIndex)len);
		CGDataProviderRef p = CGDataProviderCreateWithCFData(d);
		CGBitmapInfo bi = rgb ? (kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst)
				      : (kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
		img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)rb, cs, bi, p, NULL, false,
				    kCGRenderingIntentDefault);
		CGDataProviderRelease(p);
		CFRelease(d);
	} else {
		uint8_t *out = malloc((size_t)w * (size_t)h * 4);
		for (int y = 0; y < h; y++) {
			const uint8_t *row = last_raw + (size_t)y * (size_t)rb;
			uint8_t *o = out + (size_t)y * (size_t)w * 4;
			for (int x = 0; x < w; x++) {
				uint32_t r, g, b;
				ro_rgb(row, x, l2, shown_mf, shown_pal, &r, &g, &b);
				o[4 * x] = (uint8_t)r;
				o[4 * x + 1] = (uint8_t)g;
				o[4 * x + 2] = (uint8_t)b;
				o[4 * x + 3] = 255;
			}
		}
		CFDataRef d = CFDataCreateWithBytesNoCopy(NULL, out, (CFIndex)((size_t)w * (size_t)h * 4), kCFAllocatorMalloc);
		CGDataProviderRef p = CGDataProviderCreateWithCFData(d);
		img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, cs,
				    kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaNoneSkipLast, p, NULL, false,
				    kCGRenderingIntentDefault);
		CGDataProviderRelease(p);
		CFRelease(d);
	}
	CGColorSpaceRelease(cs);
	return img;
}

/* ---- keys: macOS virtual key codes to RISC OS low-level key numbers ---- */

static int riscos_key(unsigned short k)
{
	static const short map[128] = {
		[0x00] = 0x3C, [0x01] = 0x3D, [0x02] = 0x3E, [0x03] = 0x3F,	/* A S D F */
		[0x04] = 0x41, [0x05] = 0x40, [0x06] = 0x4E, [0x07] = 0x4F,	/* H G Z X */
		[0x08] = 0x50, [0x09] = 0x51, [0x0A] = 0x10, [0x0B] = 0x52,	/* C V section B */
		[0x0C] = 0x27, [0x0D] = 0x28, [0x0E] = 0x29, [0x0F] = 0x2A,	/* Q W E R */
		[0x10] = 0x2C, [0x11] = 0x2B, [0x12] = 0x11, [0x13] = 0x12,	/* Y T 1 2 */
		[0x14] = 0x13, [0x15] = 0x14, [0x16] = 0x16, [0x17] = 0x15,	/* 3 4 6 5 */
		[0x18] = 0x1C, [0x19] = 0x19, [0x1A] = 0x17, [0x1B] = 0x1B,	/* = 9 7 - */
		[0x1C] = 0x18, [0x1D] = 0x1A, [0x1E] = 0x32, [0x1F] = 0x2F,	/* 8 0 ] O */
		[0x20] = 0x2D, [0x21] = 0x31, [0x22] = 0x2E, [0x23] = 0x30,	/* U [ I P */
		[0x24] = 0x47, [0x25] = 0x44, [0x26] = 0x42, [0x27] = 0x46,	/* Return L J ' */
		[0x28] = 0x43, [0x29] = 0x45, [0x2A] = 0x33, [0x2B] = 0x55,	/* K ; \ , */
		[0x2C] = 0x57, [0x2D] = 0x53, [0x2E] = 0x54, [0x2F] = 0x56,	/* / N M . */
		[0x30] = 0x26, [0x31] = 0x5F, [0x32] = 0x10, [0x33] = 0x1E,	/* Tab Space ` Backspace */
		[0x35] = 0x00,							/* Escape */
		[0x38] = 0x4C, [0x39] = 0x5D, [0x3A] = 0x5E, [0x3B] = 0x3B,	/* Shift Caps Option Control */
		[0x3C] = 0x58, [0x3D] = 0x60, [0x3E] = 0x61,			/* right Shift Option Control */
		[0x41] = 0x66, [0x43] = 0x24, [0x45] = 0x4B, [0x47] = 0x22,	/* KP . * + Clear(NumLock) */
		[0x4B] = 0x23, [0x4C] = 0x67, [0x4E] = 0x3A, [0x51] = 0x25,	/* KP / Enter - =(#) */
		[0x52] = 0x65, [0x53] = 0x5A, [0x54] = 0x5B, [0x55] = 0x5C,	/* KP 0 1 2 3 */
		[0x56] = 0x48, [0x57] = 0x49, [0x58] = 0x4A, [0x59] = 0x37,	/* KP 4 5 6 7 */
		[0x5B] = 0x38, [0x5C] = 0x39,					/* KP 8 9 */
		[0x60] = 0x05, [0x61] = 0x06, [0x62] = 0x07, [0x63] = 0x03,	/* F5 F6 F7 F3 */
		[0x64] = 0x08, [0x65] = 0x09, [0x67] = 0x0B, [0x69] = 0x0D,	/* F8 F9 F11 F13(Print) */
		[0x6B] = 0x0E, [0x6D] = 0x0A, [0x6F] = 0x0C, [0x71] = 0x0F,	/* F14(Scroll) F10 F12 F15(Break) */
		[0x6E] = 0x71,							/* a PC keyboard's Menu: the Menu button */
		[0x72] = 0x1F, [0x73] = 0x20, [0x74] = 0x21, [0x75] = 0x34,	/* Help(Insert) Home PgUp Delete */
		[0x76] = 0x04, [0x77] = 0x35, [0x78] = 0x02, [0x79] = 0x36,	/* F4 End(Copy) F2 PgDn */
		[0x7A] = 0x01, [0x7B] = 0x62, [0x7C] = 0x64, [0x7D] = 0x63,	/* F1 Left Right Down */
		[0x7E] = 0x59,							/* Up */
	};
	if (k >= 128)
		return -1;
	/* on an ISO keyboard (a UK Mac's), 0x32 is the key left of Z, and
	   0x0A the one left of 1; on ANSI, 0x32 is left of 1 */
	static int iso = -1;
	if (iso < 0)
		iso = KBGetLayoutType(LMGetKbdType()) == kKeyboardISO;
	if (k == 0x32)
		return iso ? 0x4D : 0x10;
	/* A (0x00) is the only key whose number is 0 legitimately besides Escape */
	if (k == 0x35)
		return 0x00;
	return map[k] ? map[k] : -1;
}

/* ---- the view ---- */

static bool riscos_buttons;	/* RISC OS's mouse button order (View menu) */

/* Mac integration, Runway's side (hd4-overlay/always/!Boot/Resources/!RoMac, the task "RoMac", is RISC OS's):
   files in /riscos/host that the task in RISC OS polls (see its !RunImage) */
const char *media_dir(void);	/* mac/media.c */
bool root_grant(const char *m, char *out, size_t n);	/* mac/root.c */
size_t name_to_riscos(const char *in, char *out, size_t n);	/* mac/syscall.c */
bool guest_mac_path(const char *g, char *out, size_t n);	/* mac/syscall.c */
/* guest memory (runway.h) */
bool mem_ok(uint32_t a, uint32_t len, bool write);
void mem_copy_in(void *dst, uint32_t a, uint32_t len);
void mem_copy_out(uint32_t a, const void *src, uint32_t len);
void media_show_network(bool on);
#include "../../engine/discs.h"
void cmd_tty_dir(const char *host_dir);	/* mac/cmd.c */
void root_show_hidden(bool show);
static void show_hidden(bool on);
static char integ_dir[1024];

static bool integ_ready(void)
{
	if (!integ_dir[0]) {
		const char *b = media_dir();
		if (!b)
			return false;
		snprintf(integ_dir, sizeof integ_dir, "%s/host", b);
		mkdir(integ_dir, 0755);
		char f[1100];
		snprintf(f, sizeof f, "%s/flag-at", integ_dir);
		unlink(f);	/* (a last run's: the task makes it again) */
	}
	return true;
}

/* written whole, then renamed into place, so RISC OS never sees half */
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
static bool integ_find(const char *name, char *out, size_t n);

static void integ_write(const char *name, const void *d, size_t n)
{
	char f[1100], t[1100];
	snprintf(f, sizeof f, "%s/%s", integ_dir, name);
	snprintf(t, sizeof t, "%s/.%s.tmp", integ_dir, name);
	int fd = open(t, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return;
	bool ok = n == 0 || write(fd, d, n) == (ssize_t)n;
	close(fd);
	if (!ok || rename(t, f))
		unlink(t);
	else if (integ_signal(name)) {
		integ_write("ready", "", 0);
		integ_flag();
	}
}

/* The task's flag word (its address in flag-at, hex), set to 1 after
   "ready": the task reads it at each poll and looks through IXFS for
   "ready" only when it's set (or every 5 s). Written only where the next
   word is the task's "FLWR", so an address left from before a restart is
   never written; it's data, never code, so Tarmac needs no word of it. */
static uint32_t integ_words(void)
{
	char f[1100], s[16] = { 0 };
	snprintf(f, sizeof f, "%s/flag-at", integ_dir);
	int fd = open(f, O_RDONLY);
	if (fd < 0) {
		if (!integ_find("flag-at", f, sizeof f) || (fd = open(f, O_RDONLY)) < 0)
			return 0;
	}
	ssize_t got = read(fd, s, sizeof s - 1);
	close(fd);
	if (got <= 0)
		return 0;
	uint32_t a = (uint32_t)strtoul(s, NULL, 16);
	uint32_t magic = 0;
	if (!a || (a & 3) || !mem_ok(a, 8, true))
		return 0;
	mem_copy_in(&magic, a + 4, 4);
	return magic == 0x52574C46u ? a : 0;
}

static void integ_flag(void)
{
	uint32_t a = integ_words(), one = 1;
	if (a)
		mem_copy_out(a, &one, 4);
}

/* The desktop's X eigen factor, as the task has it in the words after its
   flag (the mode change on the socket doesn't give it), with the mode's size
   it is for; -1 until the task has started. */
static int ro_eigen(int *w, int *h)
{
	static uint32_t at;
	static double looked;
	uint32_t v[4];
	if (at && (!mem_ok(at, 16, false) || (mem_copy_in(v, at, 16), v[1] != 0x52574C46u)))
		at = 0;
	if (!at) {
		if (now_s_() - looked < 0.5 || !integ_ready())
			return -1;
		looked = now_s_();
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

/* a file RISC OS saved here: IXFS may have put its type on the name
   (",fff"); the host path of the first whose name is name or name,xxx */
static bool integ_find(const char *name, char *out, size_t n)
{
	DIR *d = opendir(integ_dir);
	if (!d)
		return false;
	size_t l = strlen(name);
	struct dirent *e;
	bool found = false;
	while (!found && (e = readdir(d)))
		if (!strncmp(e->d_name, name, l) && (!e->d_name[l] || (e->d_name[l] == ',' && strlen(e->d_name + l) == 4))) {
			snprintf(out, n, "%s/%s", integ_dir, e->d_name);
			found = true;
		}
	closedir(d);
	return found;
}

/* the length of a name without a ",xxx" RISC OS type at its end (IXFS
   shows "Prog,ffb" as Prog, a BASIC file) */
static size_t untyped_len(const char *p, size_t l)
{
	if (l > 4 && p[l - 4] == ',' && isxdigit((unsigned char)p[l - 3]) && isxdigit((unsigned char)p[l - 2]) &&
	    isxdigit((unsigned char)p[l - 1]))
		return l - 4;
	return l;
}

/* a Mac path as IXFS names it: its place in RISC OS's tree (mac/root.c:
   IXFS:$.riscos.Mac..., or one made under IXFS:$.riscos.drops for a file
   from elsewhere), in RISC OS's characters; '/' and '.' swap, a space is a
   hard space, and a ",xxx" type on the last name goes (IXFS names it
   without) */
static bool ro_path(const char *mac, char *out, size_t n)
{
	char g[4096], gr[4096];
	if (!root_grant(mac, g, sizeof g))
		return false;
	name_to_riscos(g, gr, sizeof gr);
	const char *p = gr;
	size_t o = snprintf(out, n, "IXFS:$");
	const char *end = p + strlen(p), *leaf = strrchr(p, '/');
	if (leaf && !strchr(leaf + 1, '.'))
		end = p + untyped_len(p, (size_t)(end - p));
	for (; p < end; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 32 || o + 2 >= n)
			return false;
		out[o++] = c == '/' ? '.' : c == '.' ? '/' : c == ' ' ? (char)160 : (char)c;
	}
	out[o] = 0;
	return true;
}

/* Mac text for RISC OS: Latin-1 (others as '?'), LF line ends */
static NSData *ro_text(NSString *t)
{
	t = [t stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"];
	t = [t stringByReplacingOccurrencesOfString:@"\r" withString:@"\n"];
	return [t dataUsingEncoding:NSISOLatin1StringEncoding allowLossyConversion:YES];
}

/* the clipboard, both ways, twice a second: the Mac's text when it changes
   (as Latin-1, LF line ends) for the task to claim RISC OS's clipboard
   with; and the text a RISC OS program put on its clipboard, once the task
   has saved it here, onto the Mac's */
/* settings the task reads when it starts: "show-dragout" (the default
   ShowDragOutWindow, or RUNWAY_SHOW_DRAGOUT=1) makes the window that takes
   RISC OS's end of a drag out a visible grey square, for finding faults */
static void integ_settings(void)
{
	static bool done;
	if (done || !integ_ready())
		return;
	done = true;
	const char *e = rw_getenv("RUNWAY_SHOW_DRAGOUT");
	bool show = e ? *e && *e != '0' : [NSUserDefaults.standardUserDefaults boolForKey:@"ShowDragOutWindow"];
	char f[1100];
	if (show)
		integ_write("show-dragout", "", 0);
	else if (integ_find("show-dragout", f, sizeof f))
		unlink(f);
}

/* set while a Command-V gives the clipboard's files or image: the drop list
   starts "#paste", and the task gives them to the window with the input
   focus (a selected Filer window, or a program's at its caret; none,
   nothing happens), not the one under the pointer; an image to a program is pasted there (Ctrl-V)
   instead of loaded */
static bool paste_drop;

/* the Mac's clipboard: the general pasteboard, or for tests one of its own
   (RUNWAY_PASTEBOARD=NAME), so a test leaves the user's clipboard alone */
static NSPasteboard *clip_pb(void)
{
	const char *n = rw_getenv("RUNWAY_PASTEBOARD");
	return n && *n ? [NSPasteboard pasteboardWithName:@(n)] : NSPasteboard.generalPasteboard;
}

/* an image on the Mac's clipboard (a screenshot, Copy Image), or nil */
static NSBitmapImageRep *clip_image(NSPasteboard *pb)
{
	NSData *d = [pb dataForType:NSPasteboardTypePNG];
	if (!d)
		d = [pb dataForType:NSPasteboardTypeTIFF];
	return d ? [NSBitmapImageRep imageRepWithData:d] : nil;
}

/* an image as a RISC OS sprite file (&FF9): one 32 bpp sprite ("macclip",
   90 dpi, no mask), drawn on white so transparent parts look as they did */
static NSData *sprite_file(NSBitmapImageRep *rep)
{
	NSInteger w = rep.pixelsWide, h = rep.pixelsHigh;
	if (w <= 0 || h <= 0 || w * h > 64L * 1024 * 1024)
		return nil;
	uint32_t *px = calloc((size_t)(w * h), 4);
	CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef c = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w * 4, cs,
					       kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
	CGColorSpaceRelease(cs);
	if (!c) {
		free(px);
		return nil;
	}
	CGContextSetRGBFillColor(c, 1, 1, 1, 1);
	CGContextFillRect(c, CGRectMake(0, 0, w, h));
	CGContextDrawImage(c, CGRectMake(0, 0, w, h), rep.CGImage);
	CGContextRelease(c);
	/* the file: the sprite area's header without its size word, then the
	   sprite: next, name, width in words - 1, height - 1, first and last
	   bits used, image and mask offsets, the mode word (32 bpp, 90 dpi) */
	uint32_t img = 44, size = img + (uint32_t)(w * h * 4);
	NSMutableData *f = [NSMutableData dataWithLength:12 + size];
	uint32_t *hd = f.mutableBytes;
	hd[0] = 1, hd[1] = 16, hd[2] = 16 + size;
	uint32_t *sp = hd + 3;
	sp[0] = size;
	memcpy(&sp[1], "macclip\0\0\0\0\0", 12);
	sp[4] = (uint32_t)w - 1, sp[5] = (uint32_t)h - 1, sp[6] = 0, sp[7] = 31;
	sp[8] = img, sp[9] = img;
	sp[10] = (6u << 27) | (90u << 14) | (90u << 1) | 1;
	/* rows top first, as in the context (its first row is the top); each
	   pixel &00BBGGRR: the context's little-endian xRGB is &xxRRGGBB */
	uint32_t *out = (uint32_t *)((uint8_t *)sp + img);
	for (NSInteger i = 0; i < w * h; i++) {
		uint32_t v = px[i];
		out[i] = ((v >> 16) & 0xFF) | (v & 0xFF00) | ((v & 0xFF) << 16);
	}
	free(px);
	return f;
}

static void integ_remove(const char *name)
{
	char f[1100];
	while (integ_find(name, f, sizeof f))
		unlink(f);
}

static NSInteger clip_seen = -1;	/* the Mac clipboard's changeCount RISC OS has */

/* the clipboard both ways; true if the Mac's has just been given to RISC
   OS (its task claims RISC OS's clipboard a moment later) */
static bool clip_sync(void)
{
	if (rw_getenv("RUNWAY_NO_CLIPBOARD") || !integ_ready())
		return false;
	NSPasteboard *pb = clip_pb();
	char f[1100], flag[1100];
	if (integ_find("clip-ro-new", flag, sizeof flag)) {
		unlink(flag);
		if (integ_find("clip-ro", f, sizeof f)) {
			NSData *d = [NSData dataWithContentsOfFile:@(f)];
			unlink(f);
			NSString *t = d ? [[NSString alloc] initWithData:d encoding:NSISOLatin1StringEncoding] : nil;
			if (t.length) {
				[pb clearContents];
				[pb setString:t forType:NSPasteboardTypeString];
				clip_seen = pb.changeCount;	/* not given back to RISC OS */
			}
		}
	}
	if (pb.changeCount == clip_seen)
		return false;
	clip_seen = pb.changeCount;
	NSString *t = [pb stringForType:NSPasteboardTypeString];
	if (t) {
		NSData *d = ro_text(t);
		if (!d)
			return false;
		integ_remove("clip-mac-spr");
		integ_remove("clip-mac-png");
		integ_write("clip-mac", d.bytes, d.length);
		integ_write("clip-mac-new", "", 0);
		return true;
	}
	/* an image and no text: RISC OS's clipboard offers it as a sprite
	   and as a PNG, whichever the pasting program asks for */
	NSBitmapImageRep *rep = clip_image(pb);
	NSData *spr = rep ? sprite_file(rep) : nil;
	NSData *png = rep ? [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] : nil;
	if (!spr || !png)
		return false;
	integ_remove("clip-mac");
	integ_write("clip-mac-spr,ff9", spr.bytes, spr.length);
	integ_write("clip-mac-png,b60", png.bytes, png.length);
	integ_write("clip-mac-new", "", 0);
	rw_log("clipboard: an image %ldx%ld for RISC OS", (long)rep.pixelsWide, (long)rep.pixelsHigh);
	return true;
}

/* twice a second; and at each paste (paste_key), so a paste never gets
   what was copied before */
static void clip_poll(double now)
{
	integ_settings();
	static double last, every;
	if (!every) {
		const char *e = rw_getenv("RUNWAY_CLIP_POLL");	/* seconds (tests: only pastes look) */
		every = e && atof(e) > 0 ? atof(e) : 0.5;
		last = now;
	}
	if (now - last < every)
		return;
	last = now;
	clip_sync();
}

/* RISC OS's paste key, V with Ctrl held (with_ctrl: pressed and let go
   here too, for Command-V): straight away if RISC OS already has the Mac's
   clipboard, else a quarter of a second after giving it, once the task has
   claimed RISC OS's clipboard for it */
static void paste_key(bool with_ctrl)
{
	void (^tap)(void) = ^{
		int ctrl = riscos_key(0x3B), k = riscos_key(0x09);
		if (with_ctrl)
			send_report(R_KEYDOWN, (uint32_t)ctrl, 0, 0);
		send_report(R_KEYDOWN, (uint32_t)k, 0, 0);
		send_report(R_KEYUP, (uint32_t)k, 0, 0);
		if (with_ctrl)
			send_report(R_KEYUP, (uint32_t)ctrl, 0, 0);
	};
	if (clip_sync()) {
		rw_log("paste: the Mac's clipboard is new: given first");
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(), tap);
	} else
		tap();
}

static BOOL drop_from(NSPasteboard *pb, int x, int y);

/* Command-V: Finder files on the Mac's clipboard go where the pointer is,
   as a drop of them would (a Filer window copies them, a program loads
   them); an image with no text, over a Filer window, a PNG file there, and
   anywhere else a paste (the task decides, as it knows what's under the
   pointer). Gives false for text, which is RISC OS's Ctrl-V as it is. */
static bool paste_command(int x, int y)
{
	NSPasteboard *pb = clip_pb();
	NSArray *files = [pb readObjectsForClasses:@[ NSURL.class ] options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
	bool image = !files.count && ![pb stringForType:NSPasteboardTypeString] && clip_image(pb);
	if (!files.count && !image)
		return false;
	rw_log("paste: %s at %d,%d", files.count ? "files" : "an image", x, y);
	if (image)
		clip_sync();	/* claimed before the task's Ctrl-V (it looks at that first) */
	paste_drop = true;
	drop_from(pb, x, y);
	paste_drop = false;
	return true;
}

/* the last pointer position sent, in RISC OS pixels */
static int ptr_x, ptr_y;

/* a path inside an app's private store (Photos' library, Mail's and
   Messages' folders, app containers) */
static bool in_app_store(const char *path)
{
	return strstr(path, ".photoslibrary/") || strstr(path, "/Library/Containers/") ||
	       strstr(path, "/Library/Group Containers/") || strstr(path, "/Library/Mail/") ||
	       strstr(path, "/Library/Messages/");
}

/* a new folder for one drop's files, so names never clash */
static NSURL *drop_folder(void)
{
	const char *e = rw_getenv("RUNWAY_DROPDIR");
	char top[1100];
	if (e && *e)
		snprintf(top, sizeof top, "%s", e);
	else if (integ_ready())
		snprintf(top, sizeof top, "%s/dropped", integ_dir);
	else
		return nil;
	mkdir(top, 0755);
	for (int n = 1; n < 100000; n++) {
		char d[1200];
		snprintf(d, sizeof d, "%s/%d", top, n);
		if (mkdir(d, 0755) == 0)
			return [NSURL fileURLWithPath:@(d) isDirectory:YES];
		if (errno != EEXIST)
			return nil;
	}
	return nil;
}

/* a file with its RISC OS type, as IXFS keeps it (user.RISC_OS.LoadExec:
   load and exec addresses, stamped now, and attributes WR) */
static bool save_drop(NSURL *f, NSData *d, unsigned type)
{
	if (!d || ![d writeToURL:f atomically:NO])
		return false;
	uint64_t cs = ((uint64_t)time(NULL) + 2208988800ull) * 100;
	uint32_t load = 0xFFF00000u | type << 8 | (uint32_t)(cs >> 32 & 0xFF), exec = (uint32_t)cs;
	uint8_t a[9] = {(uint8_t)load, (uint8_t)(load >> 8), (uint8_t)(load >> 16), (uint8_t)(load >> 24),
			(uint8_t)exec, (uint8_t)(exec >> 8), (uint8_t)(exec >> 16), (uint8_t)(exec >> 24), 3};
	setxattr(f.path.fileSystemRepresentation, "user.RISC_OS.LoadExec", a, sizeof a, 0, 0);
	return true;
}

/* Mac files for whatever is under RISC OS's pointer at x, y. made_up:
   names Runway chose (Link, Text, Image), marked "*" for the task, which
   then never replaces a file of that name in a Filer window */
static BOOL give_files_as(NSArray<NSURL *> *urls, int x, int y, bool made_up)
{
	NSMutableData *list = [NSMutableData data];
	if (paste_drop)
		[list appendBytes:"#paste\n" length:7];
	for (NSURL *u in urls) {
		char ro[4096];
		if (made_up)
			[list appendBytes:"*" length:1];
		if (ro_path(u.path.fileSystemRepresentation, ro, sizeof ro)) {
			[list appendBytes:ro length:strlen(ro)];
			[list appendBytes:"\n" length:1];
		}
	}
	if (!list.length || !integ_ready())
		return NO;
	/* back where the drop was (a promised file can take a while), then a
	   moment for the pointer to arrive before the task looks */
	send_report(R_MOUSE, (uint32_t)x, (uint32_t)y, 0);
	usleep(30000);
	integ_write("drop", list.bytes, list.length);
	return YES;
}

static BOOL give_files(NSArray<NSURL *> *urls, int x, int y)
{
	return give_files_as(urls, x, y, false);
}

/* Drags out of RISC OS onto the Mac. RISC OS's pointer can't leave its
   screen, so when the Mac's pointer leaves the window with a button held:
   1. Runway asks the task for a drag-out ("dragout": a folder number N);
   2. the task opens a small window of its own under RISC OS's pointer (at
      the screen's edge) and says so ("dragout-open");
   3. Runway lets the button go in RISC OS, so whatever was being dragged
      is dropped on that window: a Filer drag sends Message_DataLoad (the
      task copies the objects), a save box Message_DataSave (the program
      saves there); anything else (a window moved, a selection box) sends
      nothing;
   4. the task puts what it got in out.N, named for the Mac (with an
      extension from MimeMap), and says how many ("dragout-done");
   5. Runway starts a Mac drag of those files, while the button is still
      held (Filer objects on IXFS with an extension, and folders, as the Mac
      files themselves: no copy, so no 4 GB limit; dragout-src lists them).
      Dropped back on Runway's own window, the drag is RISC OS's own again:
      the objects' own paths go to whatever is under the pointer (where they
      came from, nothing happens; another Filer window copies them). Never
      the copies in out.N: one may be cut short at 4 GB, and RISC OS put it
      over the file it came from (RoWin, 24 November 2026). */
enum { DO_IDLE, DO_ASKED, DO_RELEASED, DO_READY };
static int dragout_state;
static double dragout_t;
static unsigned dragout_key;
static bool dragout_cancelled;
/* what the task saw under the pointer when the button went down: a
   window's work area or icons (Filer objects, a save box's file icon) can
   be dragged out; its title bar, scroll bars and size icon (a move, a
   resize, a scroll) and the bare desktop can't, and those drags stay at
   the window's edge as before */
enum { DK_UNKNOWN, DK_OK, DK_NO };
static int drag_kind;

/* The screen when the button went down, and where. A selection box (on
   the backdrop, or in a Filer window, which draws its objects in its work
   area) can reach the screen's edge too: RISC OS draws it as a dotted
   rectangle from where the button went down to the pointer, so the lines
   from that point have changed; an object's drag leaves them alone (its
   sprite or box is at the pointer). */
static CGImageRef down_img;
static int down_x, down_y;

/* the fraction of pixels changed along a line from (x0, y0) to (x1, y1)
   (one of them equal), leaving out those near the press and the pointer;
   -1 if too few are left */
static double changed_along(const uint8_t *a, const uint8_t *b, size_t rb, int w, int h, int x0, int y0, int x1,
			   int y1, int px, int py)
{
	int n = 0, c = 0;
	int dx = x1 > x0 ? 1 : x1 < x0 ? -1 : 0, dy = y1 > y0 ? 1 : y1 < y0 ? -1 : 0;
	for (int x = x0, y = y0;; x += dx, y += dy) {
		bool near_press = abs(x - down_x) < 64 && abs(y - down_y) < 64;
		bool near_ptr = abs(x - px) < 48 && abs(y - py) < 48;
		if (x >= 0 && y >= 0 && x < w && y < h && !near_press && !near_ptr) {
			size_t o = (size_t)y * rb + (size_t)x * 4;
			n++;
			c += memcmp(a + o, b + o, 3) != 0;
		}
		if (x == x1 && y == y1)
			break;
	}
	return n >= 24 ? (double)c / n : -1;
}

static void write_ppm(CGImageRef img, const char *name);
static bool selection_box_of(CGImageRef latest);
static bool selection_box(void)
{
	CGImageRef latest = current_image();	/* the screen now */
	bool box = selection_box_of(latest);
	if (latest)
		CGImageRelease(latest);
	return box;
}

static bool selection_box_of(CGImageRef latest)
{
	if (!down_img || !latest || CGImageGetWidth(down_img) != CGImageGetWidth(latest) ||
	    CGImageGetHeight(down_img) != CGImageGetHeight(latest) ||
	    CGImageGetBitsPerPixel(down_img) != 32 || CGImageGetBitsPerPixel(latest) != 32 ||
	    CGImageGetBytesPerRow(down_img) != CGImageGetBytesPerRow(latest))
		return false;
	CFDataRef da = CGDataProviderCopyData(CGImageGetDataProvider(down_img));
	CFDataRef db = CGDataProviderCopyData(CGImageGetDataProvider(latest));
	bool box = false;
	if (da && db) {
		const uint8_t *a = CFDataGetBytePtr(da), *b = CFDataGetBytePtr(db);
		size_t rb = CGImageGetBytesPerRow(latest);
		int w = (int)CGImageGetWidth(latest), h = (int)CGImageGetHeight(latest);
		int ax = down_x, ay = down_y, px = ptr_x, py = ptr_y;
		/* the rectangle's four sides */
		double f[4] = {changed_along(a, b, rb, w, h, ax, ay, px, ay, px, py),
			       changed_along(a, b, rb, w, h, ax, ay, ax, py, px, py),
			       changed_along(a, b, rb, w, h, ax, py, px, py, px, py),
			       changed_along(a, b, rb, w, h, px, ay, px, py, px, py)};
		double sum = 0;
		int k = 0;
		for (int i = 0; i < 4; i++)
			if (f[i] >= 0)
				sum += f[i], k++;
		box = k && sum / k >= 0.25;
		rw_log("dragout: lines from the press %.2f %.2f %.2f %.2f: %s", f[0], f[1], f[2], f[3],
		       box ? "a selection box" : "an object");
		if (rw_getenv("RUNWAY_DRAGOUT_SHOTS")) {
			static int nshot;
			char n1[32], n2[32];
			snprintf(n1, sizeof n1, "dragout%d-down", ++nshot);
			snprintf(n2, sizeof n2, "dragout%d-now", nshot);
			write_ppm(down_img, n1);
			write_ppm(latest, n2);
		}
	}
	if (da)
		CFRelease(da);
	if (db)
		CFRelease(db);
	return box;
}

/* a button went down: the task looks at what's under the pointer */
static void dragout_pressed(void)
{
	char f[1100];
	drag_kind = DK_UNKNOWN;
	if (down_img)
		CGImageRelease(down_img);
	down_img = current_image();
	down_x = ptr_x, down_y = ptr_y;
	if (dragout_state != DO_IDLE || !integ_ready() || rw_getenv("RUNWAY_NO_DRAGOUT"))
		return;
	if (integ_find("drag-ok", f, sizeof f))
		unlink(f);
	if (integ_find("drag-no", f, sizeof f))
		unlink(f);
	integ_write("dragstart", "", 0);
}

static void drag_kind_poll(void)
{
	char f[1100];
	if (drag_kind != DK_UNKNOWN || !integ_dir[0])
		return;
	if (integ_find("drag-ok", f, sizeof f))
		unlink(f), drag_kind = DK_OK;
	else if (integ_find("drag-no", f, sizeof f))
		unlink(f), drag_kind = DK_NO;
}
static NSMutableArray<NSURL *> *dragout_files;
static char dragout_dir[1200];
static NSString *own_src;	/* the task's dragout-src: the drag's Filer objects */
static int too_big;		/* files a drop left out: 4 GB or more */

/* a RISC OS path (IXFS:$...) as the Mac's: the file itself, with its ",xxx"
   type if IXFS keeps one on its name */
static bool mac_of_ro(const char *ro, char *out, size_t n)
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
	if (!o || !guest_mac_path(g, out, n))
		return false;
	struct stat st;
	if (!lstat(out, &st))
		return true;
	char *slash = strrchr(out, '/');
	if (!slash)
		return false;
	*slash = 0;
	DIR *d = opendir(out);
	*slash = '/';
	size_t l = strlen(slash + 1);
	struct dirent *e;
	bool found = false;
	while (d && !found && (e = readdir(d)))
		if (!strncmp(e->d_name, slash + 1, l) && e->d_name[l] == ',' && strlen(e->d_name + l) == 4 &&
		    (size_t)(slash + 1 - out) + strlen(e->d_name) < n) {
			strcpy(slash + 1, e->d_name);
			found = true;
		}
	if (d)
		closedir(d);
	return found;
}

/* ---- Alt+Menu on a Filer window (the task's menu) ----
   The task leaves "here": the action on the first line (show, copy,
   rocopy, terminal, rish), the folder's IXFS:$ path on the second (for
   rocopy, its RISC OS path as the window's title has it). Done here, then
   deleted: for rish the task waits for that, then opens a RiSH terminal,
   whose shell starts in the folder (cmd_tty_dir). */
static void here_poll(double now)
{
	static double last;
	char f[1100];
	if (now - last < 0.1 || !integ_dir[0])
		return;
	last = now;
	if (!integ_find("here", f, sizeof f))
		return;
	NSString *t = [NSString stringWithContentsOfFile:@(f) encoding:NSISOLatin1StringEncoding error:nil];
	unlink(f);
	NSArray<NSString *> *l = [t componentsSeparatedByString:@"\n"];
	if (l.count < 2)
		return;
	NSString *act = l[0];
	if ([act isEqualToString:@"rocopy"]) {	/* the RISC OS path, as the Filer window's title has it */
		NSPasteboard *pb = clip_pb();
		[pb clearContents];
		[pb setString:l[1] forType:NSPasteboardTypeString];
		rw_log("here: rocopy %s", l[1].UTF8String);
		return;
	}
	char mac[4096];
	if (!mac_of_ro(l[1].UTF8String, mac, sizeof mac)) {
		rw_log("here: %s: no Mac folder for %s", act.UTF8String, l[1].UTF8String);
		NSBeep();
		return;
	}
	rw_log("here: %s %s", act.UTF8String, mac);
	NSURL *u = [NSURL fileURLWithPath:@(mac) isDirectory:YES];
	NSWorkspace *ws = NSWorkspace.sharedWorkspace;
	NSURL *app = nil;
	if ([act isEqualToString:@"show"])
		app = [ws URLForApplicationWithBundleIdentifier:@"com.apple.finder"];
	else if ([act isEqualToString:@"terminal"])
		app = [ws URLForApplicationWithBundleIdentifier:@"com.apple.Terminal"];
	else if ([act isEqualToString:@"copy"]) {
		/* (the clipboard goes on to RISC OS too, as any Mac copy does) */
		NSPasteboard *pb = clip_pb();
		[pb clearContents];
		[pb setString:@(mac) forType:NSPasteboardTypeString];
	} else if ([act isEqualToString:@"rish"])
		cmd_tty_dir(mac);
	if (app && rw_getenv("RUNWAY_HERE_LOG_ONLY")) {	/* (tests: nothing opened on the Mac's screen) */
		rw_log("here: would open %s with %s", mac, app.path.UTF8String);
		app = nil;
	}
	if (app)
		[ws openURLs:@[ u ] withApplicationAtURL:app configuration:[NSWorkspaceOpenConfiguration configuration]
			completionHandler:^(NSRunningApplication *a, NSError *e) {
				if (e)
					rw_log("here: %s", e.localizedDescription.UTF8String);
			}];
}

static void cut_short_alert(NSString *text)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		NSAlert *a = [NSAlert new];
		a.messageText = text;
		a.informativeText = @"RISC OS's files stop at 4 GB. Copy it in the Finder instead.";
		a.alertStyle = NSAlertStyleWarning;
		[a runModal];
	});
}

static void dragout_begin(unsigned key)
{
	if (dragout_state != DO_IDLE || !integ_ready() || rw_getenv("RUNWAY_NO_DRAGOUT"))
		return;
	static int n;
	char top[1100], req[16];
	snprintf(top, sizeof top, "%s/out", integ_dir);
	/* the last drag-out's files are the Mac's by now */
	[NSFileManager.defaultManager removeItemAtPath:@(top) error:nil];
	mkdir(top, 0755);
	snprintf(dragout_dir, sizeof dragout_dir, "%s/%d", top, ++n);
	snprintf(req, sizeof req, "%d\n", n);
	char f[1100];
	if (integ_find("dragout-done", f, sizeof f))
		unlink(f);
	if (integ_find("dragout-cancel", f, sizeof f))
		unlink(f);
	integ_write("dragout", req, strlen(req));
	dragout_state = DO_ASKED;
	dragout_t = now_s_();
	dragout_key = key;
	dragout_cancelled = false;
	rw_log("dragout: asked (%d)", n);
}

/* RISC OS file types the Mac can keep: a file whose name has no extension
   (the task gave a dragged file one where MimeMap knows its type) gets its
   type as ",xxx", so it isn't lost where the xattr is (another Mac, a
   share, an archive). IXFS reads such names back as typed. Folders'
   contents too (an application's !RunImage,ffb and !Sprites,ff9). p is
   updated to the new name. */
static void type_names(char *p, size_t n)
{
	struct stat st;
	if (lstat(p, &st))
		return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(p);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			if (e->d_name[0] == '.')
				continue;
			char q[1500];
			snprintf(q, sizeof q, "%s/%s", p, e->d_name);
			type_names(q, sizeof q);
		}
		if (d)
			closedir(d);
		return;
	}
	const char *leaf = strrchr(p, '/');
	leaf = leaf ? leaf + 1 : p;
	uint8_t a[16];	/* IXFS writes 12 bytes; Runway's drops 9 */
	if (strchr(leaf, '.') || untyped_len(leaf, strlen(leaf)) != strlen(leaf) ||
	    getxattr(p, "user.RISC_OS.LoadExec", a, sizeof a, 0, 0) < 8)
		return;
	uint32_t load = a[0] | a[1] << 8 | a[2] << 16 | (uint32_t)a[3] << 24;
	if ((load & 0xFFF00000u) != 0xFFF00000u)
		return;
	char q[1500];
	snprintf(q, sizeof q, "%s,%03x", p, load >> 8 & 0xFFF);
	if (strlen(q) < n && !rename(p, q))
		strcpy(p, q);
}

static void dragout_poll(double now)
{
	char f[1100];
	if (dragout_state == DO_ASKED) {
		if (integ_find("dragout-no", f, sizeof f)) {
			/* not something to drag out after all: RISC OS's drag goes
			   on, at the window's edge */
			unlink(f);
			drag_kind = DK_NO;
			dragout_state = DO_IDLE;
			rw_log("dragout: a window's frame, the desktop or a selection box: stays in RISC OS");
		} else if (integ_find("dragout-open", f, sizeof f)) {
			unlink(f);
			if (selection_box()) {
				/* RISC OS's drag goes on; the task closes its window */
				integ_write("dragout-cancel", "", 0);
				drag_kind = DK_NO;
				dragout_state = DO_IDLE;
				return;
			}
			if (!dragout_cancelled)
				send_report(R_KEYUP, dragout_key, 0, 0);
			dragout_state = DO_RELEASED;
			dragout_t = now;
		} else if (now - dragout_t > 1.0) {
			if (integ_find("dragout", f, sizeof f))
				unlink(f);
			rw_log("dragout: the RoMac task (!RoMac) didn't answer");
			if (!dragout_cancelled)
				send_report(R_KEYUP, dragout_key, 0, 0);
			dragout_state = DO_IDLE;
		}
		return;
	}
	if (dragout_state != DO_RELEASED)
		return;
	if (!integ_find("dragout-done", f, sizeof f)) {
		if (now - dragout_t > 10.0) {
			rw_log("dragout: nothing came back");
			dragout_state = DO_IDLE;
		}
		return;
	}
	unlink(f);
	dragout_files = [NSMutableArray array];
	own_src = @"";
	if (integ_find("dragout-src", f, sizeof f)) {
		NSData *src = [NSData dataWithContentsOfFile:@(f)];
		unlink(f);
		own_src = src ? [[NSString alloc] initWithData:src encoding:NSISOLatin1StringEncoding] : @"";
		for (NSString *line in [own_src componentsSeparatedByString:@"\n"]) {
			char mac[1500];
			if (![line hasPrefix:@"="])
				continue;
			const char *ro = [[line substringFromIndex:1] cStringUsingEncoding:NSISOLatin1StringEncoding];
			if (ro && mac_of_ro(ro, mac, sizeof mac)) {
				rw_log("dragout: %s (itself)", mac);
				[dragout_files addObject:[NSURL fileURLWithPath:@(mac)]];
			} else
				rw_log("dragout: %s: no Mac file", ro ? ro : "?");
		}
	}
	bool cut = false;
	DIR *d = opendir(dragout_dir);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		char p[1500];
		snprintf(p, sizeof p, "%s/%s", dragout_dir, e->d_name);
		/* RISC OS's copy stops at 4 GB - 1: one that size was (almost
		   certainly) cut short, and is never handed on */
		struct stat st;
		if (!stat(p, &st) && S_ISREG(st.st_mode) && st.st_size >= 0xFFFFFFFFll) {
			rw_log("dragout: %s: 4 GB, cut short", p);
			cut = true;
		}
		type_names(p, sizeof p);
		[dragout_files addObject:[NSURL fileURLWithPath:@(p)]];
	}
	if (d)
		closedir(d);
	rw_log("dragout: %lu from RISC OS%s", (unsigned long)dragout_files.count, dragout_cancelled ? " (button let go: dropped)" : "");
	if (cut) {
		[NSFileManager.defaultManager removeItemAtPath:@(dragout_dir) error:nil];
		dragout_state = DO_IDLE;
		drag_kind = DK_NO;
		cut_short_alert(@"RISC OS could give the Mac only the first 4 GB of a file in that drag, so RoMac stopped it.");
		return;
	}
	for (NSURL *u in dragout_files)
		rw_log("dragout: %s", u.path.UTF8String);
	dragout_state = dragout_files.count && !dragout_cancelled ? DO_READY : DO_IDLE;
	drag_kind = DK_NO;	/* once a press: RISC OS's drag has ended */
}

/* a link's title as a RISC OS leaf name: plain ASCII, no characters RISC OS
   gives meaning to, at most 40 characters; "Link" if nothing's left */
static NSString *link_name(NSString *title)
{
	NSString *t = [title stringByFoldingWithOptions:NSDiacriticInsensitiveSearch locale:nil];
	t = [t stringByReplacingOccurrencesOfString:@": " withString:@" - "];
	NSMutableString *n = [NSMutableString string];
	for (NSUInteger i = 0; i < t.length && n.length < 40; i++) {
		unichar c = [t characterAtIndex:i];
		if (c < 32 || c > 126 || strchr("$&%@\\^:#*\"|<>/.", c))
			c = c == '.' || c == ':' || c == '/' ? '-' : c == ' ' ? ' ' : '_';
		[n appendFormat:@"%C", c];
	}
	NSString *r = [n stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" _-"]];
	return r.length ? r : @"Link";
}

static BOOL drop_from(NSPasteboard *pb, int x, int y);
static BOOL own_drop(int x, int y);
static unsigned button_key[32];
static unsigned key_for(NSEvent *e);

/* ---- the mouse for games ----
   A game (SDL's relative mouse, Quake 3, Doom 3) turns the pointer off and
   puts it back in the middle of its window each frame (OS_Word 21,3),
   counting how far it went. RoMac normally sends where the Mac's pointer is
   (R_MOUSE), which undoes that, and turning stops at the window's edge.
   So while RISC OS's pointer is off, RoMac's window has the keyboard and the
   Mac's pointer is over RISC OS's screen, the Mac's pointer is captured:
   hidden, held still, and its movement goes to RISC OS as relative moves
   (R_MOUSE_REL), which RISC OS scales by its mouse speed and keeps on the
   screen. Let go when RISC OS's pointer comes back on (the game's menu),
   when the window loses the keyboard (Cmd-Tab, another window), or on
   Command; the Mac's pointer then appears where RISC OS's is. After
   Command, a click on the window captures it again. */
static bool captured;
static bool released_by_user;	/* Command let go: wait for a click */
static bool command_alone;	/* Command is down, with no other key yet */
static int swallow_button = -1;	/* that click's button: its up isn't sent either */
static double rel_fx, rel_fy;	/* parts of a RISC OS pixel not sent yet */
/* While captured, the moves come from the mouse itself (GameController's
   GCMouse): its counts, one RISC OS pixel each, as RISC OS on a Pi gets
   them, with no macOS pointer acceleration (which made a quick turn go much
   further than a slow one of the same distance, and felt like momentum).
   A trackpad, or a Mac with no GCMouse, gives only the pointer's moves
   (NSEvent), sent at one RISC OS pixel a point. Neither depends on the
   window's size (a smaller window made turning faster). */
static double gc_last;		/* when GCMouse last gave a move */
/* GCMouse's y is up, NSEvent's down. (It was once learned by comparing the
   two over the first stretch of moves, but macOS's pointer acceleration
   weights quick moves more, so an up-and-down start could give the wrong
   answer, and turned the view upside down for the rest of the run.) */
static const int gc_ysign = -1;

@interface ScreenView : NSView <NSDraggingSource>
- (void)pointerAt:(NSPoint)loc;
- (void)captureCheck;
- (void)releaseMouse;
- (void)showScreen:(id)img;
- (void)dragoutStart;
- (void)gcMove:(double)dx y:(double)dy;
@end

@implementation ScreenView {
	CALayer *screen;	/* RISC OS's screen, placed at the mode's shape */
	NSTrackingArea *track;
	NSEventModifierFlags mods;
	NSEvent *last_drag;	/* for starting a drag out */
}

- (BOOL)acceptsFirstResponder { return YES; }
/* the click that brings the window forward also goes to RISC OS, so a
   RISC OS window can be dragged straight away */
- (BOOL)acceptsFirstMouse:(NSEvent *)e { return YES; }
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }

- (instancetype)initWithFrame:(NSRect)r
{
	self = [super initWithFrame:r];
	self.wantsLayer = YES;
	self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
	screen = [CALayer layer];
	screen.contentsGravity = kCAGravityResize;
	screen.magnificationFilter = kCAFilterNearest;
	screen.minificationFilter = kCAFilterLinear;
	[self.layer addSublayer:screen];
	[self registerForDraggedTypes:[@[
		NSPasteboardTypeFileURL, NSPasteboardTypeURL, NSPasteboardTypePNG, NSPasteboardTypeTIFF,
		NSPasteboardTypeString, NSPasteboardTypeRTF, NSPasteboardTypeHTML
	] arrayByAddingObjectsFromArray:NSFilePromiseReceiver.readableDraggedTypes]];
	return self;
}

/* Drops on the window, all the kinds macOS has: the pointer follows the
   drag, and on the drop RISC OS paths go to the RoMac task (!RoMac),
   which gives them to what's under the pointer (Message_DataLoad, or a
   copy into a Filer window). What isn't a file yet becomes one first, in
   a folder of its own under RUNWAY_DROPDIR (emptied when Runway starts):
   - Finder files and folders: their own paths;
   - promised files (Photos, Mail attachments, Safari images, Messages):
     written there by the app they come from, then given;
   - a web link: a URL file (&B28, opened by NetSurf);
   - image data: a PNG (&B60);
   - text (plain, or rich text and HTML as their text): a text file (&FFF),
     Latin-1 with LF line ends */
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)s
{
	/* a drag out that comes back (the user changed their mind) is taken
	   like one from the Finder: RISC OS gets copies, under the pointer */
	if (!integ_ready())
		return NSDragOperationNone;
	[self pointerAt:s.draggingLocation];
	/* a copy where the source allows one, else whatever it does allow
	   (RISC OS always gets a copy) */
	NSDragOperation m = s.draggingSourceOperationMask;
	return m & NSDragOperationCopy ? NSDragOperationCopy : m & NSDragOperationGeneric ? NSDragOperationGeneric
	     : m & NSDragOperationMove ? NSDragOperationMove : m & NSDragOperationLink ? NSDragOperationLink : NSDragOperationNone;
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)s
{
	return [self draggingEntered:s];
}

- (void)draggingExited:(id<NSDraggingInfo>)s
{
	rw_log("drag left the window: offered %s", [[s.draggingPasteboard.types componentsJoinedByString:@" "] UTF8String]);
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)s
{
	if (!integ_ready())
		return NO;
	[self pointerAt:s.draggingLocation];
	[self.window makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];
	if (s.draggingSource == self)
		return own_drop(ptr_x, ptr_y);
	return drop_from(s.draggingPasteboard, ptr_x, ptr_y);
}

/* RoMac's own drag out, dropped back on its window: RISC OS's own drag
   ends there, with the objects' own paths, never the Mac files */
static BOOL own_drop(int x, int y)
{
	NSMutableData *list = [NSMutableData data];
	for (NSString *line in [own_src componentsSeparatedByString:@"\n"]) {
		if (line.length < 2)
			continue;
		NSData *ro = [[line substringFromIndex:1] dataUsingEncoding:NSISOLatin1StringEncoding];
		if (!ro)
			continue;
		[list appendData:ro];
		[list appendBytes:"\n" length:1];
	}
	rw_log("drop: RoMac's own drag back: RISC OS's drag ends here (%s)", list.length ? "its objects" : "nothing");
	if (!list.length || !integ_ready())
		return NO;
	send_report(R_MOUSE, (uint32_t)x, (uint32_t)y, 0);
	usleep(30000);
	integ_write("drop", list.bytes, list.length);
	return NO;	/* (the Mac gave nothing) */
}

/* a file a drop can't give RISC OS: RoMac's own drag-out copies (one may
   be cut short, and RISC OS would put it over the file it came from), and
   files of 4 GB or more (RISC OS's copy would be cut short) */
static bool not_for_riscos(const char *path)
{
	char out[1100];
	snprintf(out, sizeof out, "%s/out/", integ_dir);
	if (integ_dir[0] && !strncmp(path, out, strlen(out))) {
		rw_log("drop: %s is RoMac's own drag-out copy: not given", path);
		return true;
	}
	struct stat st;
	if (!stat(path, &st) && S_ISREG(st.st_mode) && st.st_size >= 0xFFFFFFFFll) {
		rw_log("drop: %s is 4 GB or more: not given", path);
		too_big++;
		return true;
	}
	return false;
}

/* what a drop's pasteboard holds, for RISC OS at x, y */
static BOOL drop_from(NSPasteboard *pb, int x, int y)
{
	rw_log("drop at %d,%d: %s", x, y,
	       [[pb.types componentsJoinedByString:@" "] UTF8String]);
	NSArray<NSURL *> *files = [pb readObjectsForClasses:@[ NSURL.class ]
						     options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
	NSArray<NSFilePromiseReceiver *> *proms = [pb readObjectsForClasses:@[ NSFilePromiseReceiver.class ] options:nil];
	/* a file from an app's own store that the app also promises (Photos):
	   the promise, which names it properly and gives it as the app shows it
	   (with its edits), not the store's copy */
	bool from_store = false;
	for (NSURL *u in files)
		from_store |= in_app_store(u.path.fileSystemRepresentation);
	if (files.count && !(from_store && proms.count)) {
		/* a file macOS's privacy rules keep from RISC OS (the Photos
		   library, say): the drop lets Runway read it now, so a copy */
		NSMutableArray<NSURL *> *give = [NSMutableArray array];
		NSURL *dir = nil;
		too_big = 0;
		for (NSURL *u in files) {
			/* in an app's private store, readable now perhaps but not
			   by the time RISC OS looks: always a copy */
			const char *path = u.path.fileSystemRepresentation;
			if (not_for_riscos(path))
				continue;
			int fd = in_app_store(path) ? -1 : open(path, O_RDONLY);
			if (fd >= 0) {
				close(fd);
				[give addObject:u];
				continue;
			}
			if (!dir)
				dir = drop_folder();
			NSURL *c = [dir URLByAppendingPathComponent:u.lastPathComponent];
			bool scoped = [u startAccessingSecurityScopedResource];
			NSError *err = nil;
			if (dir && [NSFileManager.defaultManager copyItemAtURL:u toURL:c error:&err]) {
				rw_log("drop: copied %s", u.path.UTF8String);
				[give addObject:c];
			}
			else
				rw_log("drop: can't copy %s: %s", u.path.UTF8String,
				       err ? err.localizedDescription.UTF8String : strerror(errno));
			if (scoped)
				[u stopAccessingSecurityScopedResource];
		}
		if (too_big)
			cut_short_alert(@"RISC OS can't copy a file of 4 GB or more (its copy would be cut short), so RoMac left it out.");
		return give.count && give_files(give, x, y);
	}

	/* Safari's address bar also promises a .webloc bookmark: the link
	   itself (a URL file, named by its title) suits RISC OS better */
	if (proms.count && [pb readObjectsForClasses:@[ NSURL.class ] options:nil].count) {
		bool only_bookmarks = true;
		for (NSFilePromiseReceiver *r in proms)
			for (NSString *t in r.fileTypes)
				only_bookmarks &= [t isEqualToString:@"com.apple.web-internet-location"] ||
						  [t isEqualToString:@"com.apple.internet-location"];
		if (only_bookmarks)
			proms = @[];
	}
	NSURL *dir = proms.count || pb.types.count ? drop_folder() : nil;
	if (!dir)
		return NO;
	if (proms.count) {
		static NSOperationQueue *q;
		if (!q)
			q = [NSOperationQueue new];
		__block NSInteger left = 0;
		for (NSFilePromiseReceiver *r in proms)
			left += MAX(1, (NSInteger)r.fileNames.count);
		NSMutableArray<NSURL *> *got = [NSMutableArray array];
		for (NSFilePromiseReceiver *r in proms)
			[r receivePromisedFilesAtDestination:dir
						     options:@{}
					      operationQueue:q
						      reader:^(NSURL *f, NSError *err) {
							if (err)
								rw_log("drop: a promised file wasn't made: %s",
								       err.localizedDescription.UTF8String);
							dispatch_async(dispatch_get_main_queue(), ^{
								if (!err && f)
									[got addObject:f];
								rw_log("drop: promised %s", f.path.UTF8String);
								if (--left == 0 && got.count)
									give_files(got, x, y);
							});
						      }];
		return YES;
	}

	NSArray<NSURL *> *links = [pb readObjectsForClasses:@[ NSURL.class ] options:nil];
	if (links.count) {
		NSURL *u = links.firstObject;
		NSString *t = [u.absoluteString stringByAppendingString:@"\n"];
		NSString *title = [pb stringForType:@"public.url-name"];
		NSURL *f = [dir URLByAppendingPathComponent:link_name(title ?: @"")];
		return save_drop(f, [t dataUsingEncoding:NSISOLatin1StringEncoding allowLossyConversion:YES], 0xB28) &&
		       give_files_as(@[ f ], x, y, true);
	}

	NSData *png = [pb dataForType:NSPasteboardTypePNG];
	NSData *tiff = png ? nil : [pb dataForType:NSPasteboardTypeTIFF];
	if (tiff)
		png = [[NSBitmapImageRep imageRepWithData:tiff] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
	if (png) {
		NSURL *f = [dir URLByAppendingPathComponent:@"Image"];
		return save_drop(f, png, 0xB60) && give_files_as(@[ f ], x, y, true);
	}

	NSString *t = [pb stringForType:NSPasteboardTypeString];
	if (!t) {
		NSData *rtf = [pb dataForType:NSPasteboardTypeRTF];
		NSData *html = rtf ? nil : [pb dataForType:NSPasteboardTypeHTML];
		NSAttributedString *a = rtf ? [[NSAttributedString alloc] initWithRTF:rtf documentAttributes:NULL]
				    : html ? [[NSAttributedString alloc] initWithHTML:html documentAttributes:NULL] : nil;
		t = a.string;
	}
	if (t.length) {
		NSURL *f = [dir URLByAppendingPathComponent:@"Text"];
		return save_drop(f, ro_text(t), 0xFFF) && give_files_as(@[ f ], x, y, true);
	}
	return NO;
}

- (void)updateTrackingAreas
{
	if (track)
		[self removeTrackingArea:track];
	track = [[NSTrackingArea alloc] initWithRect:self.bounds
					     options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow |
						     NSTrackingInVisibleRect | NSTrackingCursorUpdate
					       owner:self
					    userInfo:nil];
	[self addTrackingArea:track];
	[super updateTrackingAreas];
}

/* the pointer as RISC OS pixels from the screen's top left */
- (void)sendPointer:(NSEvent *)e
{
	[self pointerAt:e.locationInWindow];
}

/* Where RISC OS's screen goes in the view: as large as fits, at the mode's
   shape (pix_w x pix_h for each pixel), centred */
- (NSRect)screenRect
{
	NSSize v = self.bounds.size;
	double dw = (double)width * pix_w, dh = (double)height * pix_h;
	if (dw <= 0 || dh <= 0)
		return NSMakeRect(0, 0, v.width, v.height);
	double s = fmin(v.width / dw, v.height / dh);
	/* a whole scale when the fit is within 2% over one (1498 pixels in a
	   1499-pixel window is 100%, not 100.07%): the few spare pixels go to
	   the border, and nothing is resampled */
	if (s >= 1 && s - floor(s) < 0.02)
		s = floor(s);
	/* on whole device pixels: centring left the screen half a pixel in on a
	   1x monitor, and every column was blended with its neighbour (blurred
	   labels and backdrop) */
	NSRect r = NSMakeRect((v.width - dw * s) / 2, (v.height - dh * s) / 2, dw * s, dh * s);
	double b = self.window ? self.window.backingScaleFactor : 1;
	r.origin.x = floor(r.origin.x * b) / b;
	r.origin.y = floor(r.origin.y * b) / b;
	return r;
}

- (void)showScreen:(id)img
{
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	NSRect r = [self screenRect];
	if (!NSEqualRects(NSRectFromCGRect(screen.frame), r))
		screen.frame = NSRectToCGRect(r);
	screen.contents = img;
	[CATransaction commit];
}

- (void)setFrameSize:(NSSize)n
{
	[super setFrameSize:n];
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	screen.frame = NSRectToCGRect([self screenRect]);
	[CATransaction commit];
}

/* moved between a Retina screen and a 1x one: whole pixels are different
   sizes there */
- (void)viewDidChangeBackingProperties
{
	[super viewDidChangeBackingProperties];
	[self placeScreen];
}

- (void)placeScreen
{
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	screen.frame = NSRectToCGRect([self screenRect]);
	[CATransaction commit];
}

- (BOOL)mouseOverScreen
{
	NSPoint p = [self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
	return NSPointInRect(p, [self screenRect]);
}

/* each frame: capture or let go (see "the mouse for games") */
- (void)captureCheck
{
	if (scripted && !rw_getenv("RUNWAY_TEST_CAPTURE"))
		return;
	if (ro_ptr_shown)
		released_by_user = false;
	bool want = !ro_ptr_shown && self.window.isKeyWindow && NSApp.isActive;
	if (captured && !want)
		[self releaseMouse];
	else if (!captured && want && !released_by_user && (scripted || [self mouseOverScreen]))
		[self captureMouse];
}

- (void)captureMouse
{
	captured = true;
	rel_fx = rel_fy = 0;
	[NSCursor hide];
	CGAssociateMouseAndMouseCursorPosition(false);
	self.window.subtitle = @"Press \u2318 to release the mouse";
	rw_log("window: the mouse is captured (RISC OS's pointer is off); Command lets it go");
}

- (void)releaseMouse
{
	if (!captured)
		return;
	captured = false;
	/* the Mac's pointer where RISC OS has its own */
	if (ro_ptr_x >= 0 && width > 0 && height > 0) {
		NSRect r = [self screenRect];
		double x = fmin(fmax(ro_ptr_x + 0.5, 0), width - 0.5), y = fmin(fmax(ro_ptr_y + 0.5, 0), height - 0.5);
		NSPoint v = NSMakePoint(r.origin.x + x * r.size.width / width, r.origin.y + y * r.size.height / height);
		NSPoint w = [self.window convertPointToScreen:[self convertPoint:v toView:nil]];
		CGFloat top = NSScreen.screens.firstObject.frame.size.height;
		CGWarpMouseCursorPosition(CGPointMake(w.x, top - w.y));
	}
	CGAssociateMouseAndMouseCursorPosition(true);
	[NSCursor unhide];
	self.window.subtitle = @"";
	rw_log("window: the mouse is let go");
}

/* a move while captured: RISC OS pixels, y up (RISC OS's way) */
- (void)relMove:(NSEvent *)e
{
	if (now_s_() - gc_last < 0.5)
		return;	/* the mouse gives its own moves */
	[self relSend:e.deltaX y:e.deltaY];
}

/* dy down, as NSEvent's */
- (void)relSend:(double)ex y:(double)ey
{
	rel_fx += ex;
	rel_fy += ey;
	int dx = (int)rel_fx, dy = (int)rel_fy;
	rel_fx -= dx;
	rel_fy -= dy;
	if (dx || dy)
		send_report(R_MOUSE_REL, (uint32_t)dx, (uint32_t)-dy, 0);
}

- (void)gcMove:(double)dx y:(double)dy
{
	if (!captured || scripted)
		return;
	gc_last = now_s_();
	[self relSend:dx y:dy * gc_ysign];
}

- (void)pointerAt:(NSPoint)loc
{
	/* not while RISC OS's pointer is off and the mouse isn't captured (after
	   Command, or another app active): a game puts the pointer back in the
	   middle each frame, and every Mac position would count as a move all
	   the way from there (its view spun) */
	if (scripted || captured || !ro_ptr_shown)
		return;
	int w = width, h = height;
	if (w <= 0 || h <= 0)
		return;
	NSPoint p = [self convertPoint:loc fromView:nil];
	NSRect r = [self screenRect];
	int x = (int)((p.x - r.origin.x) * w / r.size.width);
	int y = (int)((p.y - r.origin.y) * h / r.size.height);
	x = x < 0 ? 0 : x >= w ? w - 1 : x;
	y = y < 0 ? 0 : y >= h ? h - 1 : y;
	ptr_x = x, ptr_y = y;
	send_report(R_MOUSE, (uint32_t)x, (uint32_t)y, 0);
}

- (void)mouseMoved:(NSEvent *)e
{
	if (captured && !scripted)
		[self relMove:e];
	else
		[self sendPointer:e];
}
- (void)mouseDragged:(NSEvent *)e { [self dragged:e]; }
- (void)rightMouseDragged:(NSEvent *)e { [self dragged:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self dragged:e]; }

/* a button held: the pointer, until it goes a little way out of the
   window, which asks RISC OS for a drag out (see dragout_begin); RISC OS's
   pointer then stays where it left */
- (void)dragged:(NSEvent *)e
{
	if (scripted)
		return;
	if (captured) {
		[self relMove:e];
		return;
	}
	last_drag = e;
	if (dragout_state != DO_IDLE) {
		dragout_poll(now_s_());
		[self dragoutStart];
		return;
	}
	NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
	if (NSPointInRect(p, NSInsetRect(self.bounds, -6, -6))) {
		[self sendPointer:e];
		return;
	}
	drag_kind_poll();
	if (drag_kind == DK_NO) {
		[self sendPointer:e];
		return;
	}
	/* RISC OS's pointer to the edge where this one left (the task tells a
	   drag held in a box of its own by its not getting there) */
	[self sendPointer:e];
	unsigned k = button_key[e.buttonNumber & 31];
	dragout_begin(k ? k : key_for(e));
}

/* the files RISC OS gave, as a Mac drag, while the button is still held */
- (void)dragoutStart
{
	if (dragout_state != DO_READY || !last_drag)
		return;
	dragout_state = DO_IDLE;
	if (!NSEvent.pressedMouseButtons) {
		rw_log("dragout: button let go first: dropped");
		return;
	}
	NSPoint at = [self convertPoint:last_drag.locationInWindow fromView:nil];
	NSMutableArray<NSDraggingItem *> *items = [NSMutableArray array];
	int i = 0;
	for (NSURL *u in dragout_files) {
		NSDraggingItem *it = [[NSDraggingItem alloc] initWithPasteboardWriter:u];
		NSImage *icon = [NSWorkspace.sharedWorkspace iconForFile:u.path];
		[it setDraggingFrame:NSMakeRect(at.x - 24 + 8 * i, at.y - 24 + 8 * i, 48, 48) contents:icon];
		[items addObject:it];
		i++;
	}
	NSDraggingSession *s = [self beginDraggingSessionWithItems:items event:last_drag source:self];
	s.animatesToStartingPositionsOnCancelOrFail = NO;
	s.draggingFormation = NSDraggingFormationPile;
}

- (NSDragOperation)draggingSession:(NSDraggingSession *)s sourceOperationMaskForDraggingContext:(NSDraggingContext)c
{
	(void)c;	/* back on RoMac's window too: a copy, as from the Finder */
	return NSDragOperationCopy;
}

- (void)draggingSession:(NSDraggingSession *)s endedAtPoint:(NSPoint)p operation:(NSDragOperation)op
{
	/* a drop on another Mac (Universal Control) says none, though it took it */
	rw_log("dragout: ended (%s)", op == NSDragOperationNone ? "no operation reported" : "copied");
}

/* left: Select; with RISC OS's button order (the default; View menu, kept
   in the defaults), middle (a wheel's click): Menu and right: Adjust, as on
   a three-button mouse on RISC OS; without it, the Mac's way for a mouse
   with no middle button, right: Menu and middle (and any other): Adjust (a mouse's clicks only: a
   trackpad's secondary click stays Menu). A button goes up as the
   key it went down as, whatever the order is by then. */
static unsigned button_key[32];
static unsigned key_for(NSEvent *e)
{
	NSInteger b = e.buttonNumber;
	if (b == 0)
		return 0x70;
	/* a trackpad's clicks are touch events: its secondary click stays Menu
	   (it has no middle button), so RISC OS's order is a mouse's only */
	bool ro = riscos_buttons && e.subtype != NSEventSubtypeTouch;
	return (b == 1) == !ro ? 0x71 : 0x72;
}
static void mods_sync(NSEventModifierFlags f);
- (void)buttonDown:(NSEvent *)e
{
	if (scripted)
		return;
	if (rw_getenv("RUNWAY_CLICK_LOG")) {	/* for telling a trackpad from a mouse */
		CGEventRef c = e.CGEvent;
		NSMutableString *f = [NSMutableString string];
		for (int k = 0; k < 140; k++) {
			int64_t v = c ? CGEventGetIntegerValueField(c, (CGEventField)k) : 0;
			if (v)
				[f appendFormat:@" %d=%lld", k, v];
		}
		rw_log("click: button %ld subtype %d pressure %.3f assoc %#llx fields%s", (long)e.buttonNumber,
		       (int)e.subtype, e.pressure, (unsigned long long)e.associatedEventsMask, f.UTF8String);
	}
	/* after Command let the mouse go, a click on RISC OS's screen takes it
	   again (the click itself isn't sent) */
	if (!captured && released_by_user && !ro_ptr_shown && [self mouseOverScreen]) {
		released_by_user = false;
		swallow_button = (int)e.buttonNumber;
		[self captureMouse];
		return;
	}
	[self sendPointer:e];
	/* Shift, Ctrl and Alt as held for this click: one pressed while
	   another app had the keyboard never came as a flagsChanged, and
	   Alt+Menu (the !RoMac task's Filer menu) gave the Filer's */
	mods_sync(e.modifierFlags);
	unsigned k = key_for(e);
	button_key[e.buttonNumber & 31] = k;
	send_report(R_KEYDOWN, k, 0, 0);
	dragout_pressed();
}
- (void)buttonUp:(NSEvent *)e
{
	if (scripted)
		return;
	if (dragout_state != DO_IDLE) {
		/* let go outside before the Mac drag began: RISC OS's button
		   goes up where it is (if it hasn't already), and nothing more */
		if (dragout_state == DO_ASKED)
			send_report(R_KEYUP, dragout_key, 0, 0);
		dragout_cancelled = true;
		if (dragout_state == DO_READY)
			dragout_state = DO_IDLE;
		return;
	}
	if (swallow_button == (int)e.buttonNumber) {
		swallow_button = -1;
		return;
	}
	[self sendPointer:e];
	unsigned k = button_key[e.buttonNumber & 31];
	send_report(R_KEYUP, k ? k : key_for(e), 0, 0);
}
- (void)mouseDown:(NSEvent *)e { [self buttonDown:e]; }
- (void)mouseUp:(NSEvent *)e { [self buttonUp:e]; }
- (void)rightMouseDown:(NSEvent *)e { [self buttonDown:e]; }
- (void)rightMouseUp:(NSEvent *)e { [self buttonUp:e]; }
- (void)otherMouseDown:(NSEvent *)e { [self buttonDown:e]; }
- (void)otherMouseUp:(NSEvent *)e { [self buttonUp:e]; }

/* The scroll wheel and trackpad, as rol-fb sends them: key numbers &1F0-&1F3
   (up, down, left, right), a press each notch, which the KVMWheel module
   turns into PointerV WheelChange (and WindowScroll scrolls windows by).
   macOS's deltas already follow the user's scrolling direction: positive Y
   shows what is above (up), positive X what is to the left. A mouse wheel
   gives lines (a notch each); a trackpad gives points (a notch each 12),
   with its momentum, so a flick runs on. */
- (void)scrollWheel:(NSEvent *)e
{
	static double ax, ay;
	if (scripted)
		return;
	[self sendPointer:e];
	if (e.phase == NSEventPhaseBegan) {
		ax = 0;
		ay = 0;
	}
	double step = e.hasPreciseScrollingDeltas ? 12 : 1;
	ax += e.scrollingDeltaX / step;
	ay += e.scrollingDeltaY / step;
	int n = 0;
	for (; ay >= 1 && n < 8; ay -= 1, n++) { send_report(R_KEYDOWN, 0x1F0, 0, 0); send_report(R_KEYUP, 0x1F0, 0, 0); }
	for (; ay <= -1 && n < 8; ay += 1, n++) { send_report(R_KEYDOWN, 0x1F1, 0, 0); send_report(R_KEYUP, 0x1F1, 0, 0); }
	for (; ax >= 1 && n < 8; ax -= 1, n++) { send_report(R_KEYDOWN, 0x1F2, 0, 0); send_report(R_KEYUP, 0x1F2, 0, 0); }
	for (; ax <= -1 && n < 8; ax += 1, n++) { send_report(R_KEYDOWN, 0x1F3, 0, 0); send_report(R_KEYUP, 0x1F3, 0, 0); }
	/* more than 8 notches in one event: the rest is dropped, as rol-fb does */
	if (n == 8)
		ax = ay = 0;
}

/* the keys RISC OS has been told are down, so that none is left held: a
   key let go while RoMac's window hasn't the keyboard never sends its up
   here, and RISC OS would repeat it until pressed again */
static bool key_held[0x200];
static void key_report(int k, bool down)
{
	if (k < 0 || k >= 0x200 || key_held[k] == down)
		return;
	key_held[k] = down;
	send_report(down ? R_KEYDOWN : R_KEYUP, (uint32_t)k, 0, 0);
}

/* every held key let go (the window lost the keyboard) */
static void keys_release_all(void)
{
	for (int k = 0; k < 0x200; k++)
		if (key_held[k] && k != 0x70 && k != 0x71 && k != 0x72)	/* not the mouse buttons */
			key_report(k, false);
}

/* Shift, Ctrl and Alt as macOS says they are now: one pressed before the
   window had the keyboard (straight after switching apps) never came here
   as a flagsChanged, and Ctrl-V reached RISC OS as V */
static void mods_sync(NSEventModifierFlags f)
{
	static const struct { unsigned short code; NSEventModifierFlags dev; } side[] = {
		{ 0x38, 0x02 }, { 0x3C, 0x04 }, { 0x3B, 0x01 }, { 0x3E, 0x2000 }, { 0x3A, 0x20 }, { 0x3D, 0x40 },
	};
	for (unsigned i = 0; i < sizeof side / sizeof side[0]; i++)
		key_report(riscos_key(side[i].code), (f & side[i].dev) != 0);
}

/* Command-C, Command-V and Command-X as the Mac has them: RISC OS's Ctrl-C,
   Ctrl-V and Ctrl-X (copy, paste, cut), so the clipboard works with the same
   keys on both sides. Chosen by the character (any keyboard layout), sent as
   the key where C, V or X are, as one tap; any other Command key that isn't
   a RoMac menu shortcut goes nowhere (before, Command-S typed an s) */
static unsigned short command_key(NSEvent *e)
{
	NSString *c = e.charactersIgnoringModifiers.lowercaseString;
	return [c isEqualToString:@"c"] ? 0x08 : [c isEqualToString:@"v"] ? 0x09 : [c isEqualToString:@"x"] ? 0x07 : 0xFFFF;
}

- (void)keyDown:(NSEvent *)e
{
	if (scripted)
		return;
	if (e.isARepeat)	/* RISC OS repeats keys itself */
		return;
	mods_sync(e.modifierFlags);
	command_alone = false;
	if (e.modifierFlags & NSEventModifierFlagCommand) {
		unsigned short mk = command_key(e);
		if (mk == 0xFFFF)
			return;
		if (mk == 0x09) {
			if (!paste_command(ptr_x, ptr_y))
				paste_key(!key_held[riscos_key(0x3B) & 0x1FF]);
			return;
		}
		/* a whole tap now: macOS sends no key-ups while Command is held,
		   so a key left down here would repeat in RISC OS */
		int ctrl = riscos_key(0x3B), k = riscos_key(mk);
		bool had = ctrl >= 0 && ctrl < 0x200 && key_held[ctrl];
		key_report(ctrl, true);
		key_report(k, true);
		key_report(k, false);
		if (!had)
			key_report(ctrl, false);
		return;
	}
	/* RISC OS's own Ctrl-V: the Mac's clipboard given first if it's new */
	if ((e.modifierFlags & NSEventModifierFlagControl) && command_key(e) == 0x09) {
		paste_key(false);
		return;
	}
	key_report(riscos_key(e.keyCode), true);
}

- (void)keyUp:(NSEvent *)e
{
	if (scripted)
		return;
	key_report(riscos_key(e.keyCode), false);
	mods_sync(e.modifierFlags);
}

- (void)flagsChanged:(NSEvent *)e
{
	if (scripted)
		return;
	/* Command on its own lets the mouse go, as it comes up: with another
	   key (Command-S, a screenshot) it stays captured */
	if (e.keyCode == 0x37 || e.keyCode == 0x36) {
		if (e.modifierFlags & NSEventModifierFlagCommand)
			command_alone = captured;
		else if (command_alone && captured) {
			command_alone = false;
			released_by_user = true;
			[self releaseMouse];
		}
		if (captured || command_alone)
			return;
	}
	if (e.modifierFlags & NSEventModifierFlagCommand)
		command_alone = false;	/* Shift, Ctrl or Option with it */
	int k = riscos_key(e.keyCode);
	NSEventModifierFlags bit = 0;
	switch (e.keyCode) {
	case 0x38: case 0x3C: bit = NSEventModifierFlagShift; break;
	case 0x3B: case 0x3E: bit = NSEventModifierFlagControl; break;
	case 0x3A: case 0x3D: bit = NSEventModifierFlagOption; break;
	case 0x39: bit = NSEventModifierFlagCapsLock; break;
	}
	if (k < 0 || !bit)
		return;
	if (bit == NSEventModifierFlagCapsLock)
		return;		/* (macOS gives its state: RISC OS follows it, sync_leds) */
	bool down = (e.modifierFlags & bit) != 0 && !(mods & bit ? false : false);
	/* the device-dependent bits tell left from right */
	static const struct { unsigned short code; NSEventModifierFlags dev; } side[] = {
		{ 0x38, 0x02 }, { 0x3C, 0x04 }, { 0x3B, 0x01 }, { 0x3E, 0x2000 }, { 0x3A, 0x20 }, { 0x3D, 0x40 },
	};
	for (unsigned i = 0; i < sizeof side / sizeof side[0]; i++)
		if (side[i].code == e.keyCode)
			down = (e.modifierFlags & side[i].dev) != 0;
	mods = e.modifierFlags;
	key_report(k, down);
}

@end

/* ---- the status bar ---- */

/* The About window's text: Command-C copies and Command-A selects all,
   handled here as RoMac has no Edit menu */
@interface AboutText : NSTextView
@end
@implementation AboutText
- (BOOL)performKeyEquivalent:(NSEvent *)e
{
	if ((e.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask) == NSEventModifierFlagCommand &&
	    self.window.firstResponder == self) {
		if ([e.charactersIgnoringModifiers isEqualToString:@"c"]) {
			[self copy:nil];
			return YES;
		}
		if ([e.charactersIgnoringModifiers isEqualToString:@"a"]) {
			[self selectAll:nil];
			return YES;
		}
	}
	return [super performKeyEquivalent:e];
}
@end

@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

/* Settings > Drives on the Icon Bar: each disc RoMac knows, ticked when it
   has an icon; unticking hides it, at later starts too (engine/discs.h) */
@interface DiscMenu : NSObject <NSMenuDelegate>
@end
@implementation DiscMenu
- (void)menuNeedsUpdate:(NSMenu *)menu
{
	/* the discs: the items before the first separator, made again */
	while (menu.numberOfItems && !menu.itemArray[0].isSeparatorItem)
		[menu removeItemAtIndex:0];
	struct media_disc d[32];
	int n = media_discs(d, 32);
	if (!n) {
		[menu insertItemWithTitle:@"No Drives" action:nil keyEquivalent:@"" atIndex:0];
		return;
	}
	for (int i = n - 1; i >= 0; i--) {
		NSString *label = [NSString stringWithUTF8String:d[i].label] ?: [NSString stringWithUTF8String:d[i].name];
		NSMenuItem *it = [menu insertItemWithTitle:label action:@selector(toggleDisc:) keyEquivalent:@"" atIndex:0];
		it.target = self;
		it.representedObject = [NSString stringWithUTF8String:d[i].name];
		it.state = d[i].hidden ? NSControlStateValueOff : NSControlStateValueOn;
		NSString *sym = !strcmp(d[i].kind, "network") ? @"server.rack"
			      : !strcmp(d[i].kind, "cd")      ? @"opticaldiscdrive"
			      : !strcmp(d[i].kind, "image")   ? @"opticaldisc"
			      : !strcmp(d[i].kind, "hard")    ? @"internaldrive"
							      : @"externaldrive";
		it.image = [NSImage imageWithSystemSymbolName:sym accessibilityDescription:nil];
		it.toolTip = [NSString stringWithFormat:@"%@ in RISC OS. Unticked, it has no icon on the icon bar, at later "
							@"starts too; Filer windows already open on it still work.",
							it.representedObject];
	}
}
- (void)toggleDisc:(NSMenuItem *)item
{
	media_hide(((NSString *)item.representedObject).UTF8String, item.state == NSControlStateValueOn);
}
- (void)toggleHideNew:(NSMenuItem *)item
{
	media_hide_new(item.state != NSControlStateValueOn);
}
- (BOOL)validateMenuItem:(NSMenuItem *)item
{
	if (item.action == @selector(toggleHideNew:))
		item.state = media_hide_new(-1) ? NSControlStateValueOn : NSControlStateValueOff;
	return YES;
}
@end

static bool shot_pending;	/* RUNWAY_SHOT: the screen has changed since the last one written */

/* RUNWAY_EVENTS=SCRIPT (tools/runway-headless's -e format): input at given
   times, "SECS key N", "SECS move X Y", "SECS click X Y B",
   "SECS down B", "SECS up B" (a button held, for drags), "SECS dragout B"
   (button B, held, taken out of the window: the log names the files), "SECS full" (full
   screen on or off), "SECS mode W H" (ask RISC OS for a mode), "SECS drop X Y PATH" (a Mac file
   dropped from the Finder), "SECS droptext|droplink|dropimage X Y TEXT|URL [TITLE]|PNG", "SECS shot NAME"
   (to RUNWAY_SHOTDIR/NAME.ppm), "SECS restart" (Restart RISC OS, unasked), "SECS paste" (Command-V), "SECS quit" (as the menu's Quit RoMac), "SECS zoom" (as a double click on the title bar), "SECS about" (About RoMac), "SECS hidden 0|1" (Show Hidden Mac Files, not saved). For
   tests. */
struct sev { double t; char what[16]; int a, b, c; char name[512]; };
static struct sev sevs[1024];
static int nsev, next_sev;
static double t_start;

static void load_events(void)
{
	const char *script = rw_getenv("RUNWAY_EVENTS");
	FILE *f = script ? fopen(script, "r") : NULL;
	scripted = f != NULL;
	char line[640];
	while (f && nsev < 1024 && fgets(line, sizeof line, f)) {
		struct sev *e = &sevs[nsev];
		memset(e, 0, sizeof *e);
		if (line[0] == '#' || sscanf(line, "%lf %15s", &e->t, e->what) < 2)
			continue;
		char *p = strstr(line, e->what) + strlen(e->what);
		if (!strcmp(e->what, "shot"))
			sscanf(p, "%63s", e->name);
		else if (!strcmp(e->what, "drop") || !strcmp(e->what, "droptext") || !strcmp(e->what, "droplink") ||
			 !strcmp(e->what, "dropimage"))
			sscanf(p, "%i %i %511[^\n]", &e->a, &e->b, e->name);
		else
			sscanf(p, "%i %i %i", &e->a, &e->b, &e->c);
		nsev++;
	}
	if (f)
		fclose(f);
}

static void write_ppm(CGImageRef img, const char *name)
{
	const char *dir = rw_getenv("RUNWAY_SHOTDIR");
	if (!img || !dir)
		return;
	size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
	uint8_t *buf = calloc(w * h, 4);
	CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef c = CGBitmapContextCreate(buf, w, h, 8, w * 4, cs,
					       kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
	CGContextDrawImage(c, CGRectMake(0, 0, w, h), img);
	char path[1024];
	snprintf(path, sizeof path, "%s/%s.ppm", dir, name);
	FILE *f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6\n%zu %zu\n255\n", w, h);
		for (size_t i = 0; i < w * h; i++)
			fwrite(buf + 4 * i, 1, 3, f);
		fclose(f);
	}
	CGContextRelease(c);
	CGColorSpaceRelease(cs);
	free(buf);
}

/* RUNWAY_SHOT_SURFACE=1 (tests): the surface on show, as NAME-surface.ppm
   beside each shot, to check the changed-area updates against the shot */
static void write_surface_ppm(const char *name)
{
	const char *dir = rw_getenv("RUNWAY_SHOTDIR");
	IOSurfaceRef s = surf[surf_cur];
	if (!dir || !s)
		return;
	char path[1024];
	snprintf(path, sizeof path, "%s/%s-surface.ppm", dir, name);
	FILE *f = fopen(path, "wb");
	if (!f)
		return;
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *b = IOSurfaceGetBaseAddress(s);
	size_t stride = IOSurfaceGetBytesPerRow(s);
	fprintf(f, "P6\n%d %d\n255\n", surf_w, surf_h);
	for (int y = 0; y < surf_h; y++)
		for (int x = 0; x < surf_w; x++) {
			const uint8_t *p = b + (size_t)y * stride + (size_t)x * 4;	/* B, G, R, A */
			uint8_t rgb[3] = {p[2], p[1], p[0]};
			fwrite(rgb, 1, 3, f);
		}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	fclose(f);
}

static void run_events(void)
{
	double t = now_s_() - t_start;
	while (next_sev < nsev && t >= sevs[next_sev].t) {
		struct sev *e = &sevs[next_sev++];
		if (!strcmp(e->what, "key")) {
			send_report(R_KEYDOWN, (uint32_t)e->a, 0, 0);
			send_report(R_KEYUP, (uint32_t)e->a, 0, 0);
		} else if (!strcmp(e->what, "rel")) {	/* "SECS rel DX DY": a relative move, y up */
			send_report(R_MOUSE_REL, (uint32_t)e->a, (uint32_t)e->b, 0);
		} else if (!strcmp(e->what, "move")) {
			if (rw_getenv("RUNWAY_LOG_TIME"))
				rw_log("window: move %d %d (due %.4f)", e->a, e->b, e->t);
			send_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b, 0);
			ptr_x = e->a, ptr_y = e->b;
		} else if (!strcmp(e->what, "click")) {
			send_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b, 0);
			send_report(R_KEYDOWN, (uint32_t)e->c, 0, 0);
			send_report(R_KEYUP, (uint32_t)e->c, 0, 0);
		} else if (!strcmp(e->what, "down")) {
			send_report(R_KEYDOWN, (uint32_t)e->a, 0, 0);
			dragout_pressed();
		} else if (!strcmp(e->what, "dragout")) {
			dragout_begin((unsigned)e->a);
		} else if (!strcmp(e->what, "up")) {
			send_report(R_KEYUP, (uint32_t)e->a, 0, 0);
		} else if (!strcmp(e->what, "zoom")) {	/* as a double click on the title bar */
			script_zoom = true;	/* cleared once the zoom settles */
			[NSApp.mainWindow ?: NSApp.windows.firstObject zoom:nil];
		} else if (!strcmp(e->what, "paste")) {	/* as Command-V */
			if (!paste_command(ptr_x, ptr_y))
				paste_key(true);
		} else if (!strcmp(e->what, "hidden")) {	/* "SECS hidden 0|1": as Show Hidden Mac Files, unsaved */
			show_hidden(e->a != 0);
		} else if (!strcmp(e->what, "about")) {	/* as About RoMac */
			[NSApp sendAction:@selector(showAbout:) to:nil from:nil];
		} else if (!strcmp(e->what, "quit")) {	/* as the menu's Quit RoMac, unasked */
			quit_confirmed = true;
			[NSApp sendAction:@selector(quitFromMenu:) to:nil from:nil];
		} else if (!strcmp(e->what, "restart")) {
			restart_requested = true;
			[NSApp terminate:nil];
		} else if (!strcmp(e->what, "shot")) {
			CGImageRef img = current_image();
			write_ppm(img, e->name);
			if (img)
				CGImageRelease(img);
			if (rw_getenv("RUNWAY_SHOT_SURFACE"))
				write_surface_ppm(e->name);
		} else if (!strncmp(e->what, "drop", 4) && e->what[4]) {
			/* a drop of text, a web link or an image (PATH is a PNG file) */
			NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
			[pb clearContents];
			NSString *arg = @(e->name);
			if (!strcmp(e->what, "droptext"))
				[pb setString:arg forType:NSPasteboardTypeString];
			else if (!strcmp(e->what, "droplink")) {
				/* URL, then the link's title */
				NSRange sp = [arg rangeOfString:@" "];
				NSString *u = sp.length ? [arg substringToIndex:sp.location] : arg;
				[pb writeObjects:@[ [NSURL URLWithString:u] ]];
				if (sp.length)
					[pb setString:[arg substringFromIndex:sp.location + 1] forType:@"public.url-name"];
			}
			else
				[pb setData:[NSData dataWithContentsOfFile:arg] forType:NSPasteboardTypePNG];
			send_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b, 0);
			drop_from(pb, e->a, e->b);
			[pb releaseGlobally];
		} else if (!strcmp(e->what, "drop")) {
			/* a Finder drop of one Mac file at x, y */
			char ro[1024];
			send_report(R_MOUSE, (uint32_t)e->a, (uint32_t)e->b, 0);
			if (integ_ready() && ro_path(e->name, ro, sizeof ro - 1)) {
				strcat(ro, "\n");
				usleep(30000);
				integ_write("drop", ro, strlen(ro));
			}
		} else if (!strcmp(e->what, "full")) {
			[NSApp.windows.firstObject toggleFullScreen:nil];
		} else if (!strcmp(e->what, "screen")) {	/* "SECS screen N": the window to the middle of the Mac's Nth */
			NSArray<NSScreen *> *all = NSScreen.screens;
			NSWindow *w = NSApp.windows.firstObject;
			if (e->a < (int)all.count) {
				NSRect v = all[(NSUInteger)e->a].visibleFrame, f = w.frame;
				[w setFrameOrigin:NSMakePoint(NSMidX(v) - f.size.width / 2, NSMidY(v) - f.size.height / 2)];
				rw_log("window: moved to screen %d (%.0f pixels to a point), %.0fx%.0f", e->a,
				       all[(NSUInteger)e->a].backingScaleFactor, f.size.width, f.size.height);
			}
		} else if (!strcmp(e->what, "settled")) {	/* as macOS saying the window's size has settled */
			[(id)NSApp.delegate performSelector:@selector(zoomSettled)];
		} else if (!strcmp(e->what, "mode")) {
			send_report(R_RESIZE, (uint32_t)e->a, (uint32_t)e->b, 0);
		}
	}
}

static NSString *cpu_name(void);

@implementation AppDelegate {
	NSWindow *win;
	ScreenView *view;
	NSTextField *speed, *detail, *scaleLabel;
	NSView *meter;
	CALayer *meterFill;
	NSTimer *timer;
	double t_last, cpu_last;
	uint64_t insns_last, swis_last, run_ns_last;
	double mips;
	unsigned frames;
	double mips_peak;
	int sized_w, sized_h;
	NSView *statusBar;
	bool full;		/* in macOS full screen */
	int pre_w, pre_h, pre_e;	/* the mode before it */
	double linked;		/* when the display's refresh last came */
	bool shown;		/* some of the window can be seen */
	bool eigen_seen;	/* the task has been there since RISC OS started */
	NSRect pre_frame;	/* and the window's frame */
}

/* Ask RISC OS for a desktop mode of w x h (the window's size, in points),
   as rol-fb does when its screen changes size: SocketKVM's resize report.
   RISC OS on Linux's start-up monitor file (Monitors.Other.UTM) takes any
   size. Halved until it fits the port's screen memory in 16M colours
   (64 MB from RISC OS 5.31-19). */
static bool hires_on;		/* the HighResolution setting */
static double hires_backing = 1;	/* the Mac pixels to a point where the window is */

/* the eigen factors a desktop of w x h points should have: 0 in High
   Resolution on a Retina screen, where it is twice as many pixels each way
   (if they fit in the screen memory), and 1 otherwise */
static int wanted_eigen(int w, int h)
{
	return hires_on && hires_backing >= 2 && (long)w * 2 * h * 2 * 4 <= 64L << 20 ? 0 : 1;
}

/* a mode of w x h pixels with eigen factors e, for a window area of win_w x
   win_h points */
static void request_pixels(int w, int h, int e, int win_w, int win_h)
{
	int ew = 0, eh = 0, now = ro_eigen(&ew, &eh);
	if (now < 0)
		e = 1;		/* the task that sets them isn't there (yet: hires_check) */
	if (w < 320 || h < 200 || (w == width && h == height && (now < 0 || now == e)))
		return;
	asked_w = w, asked_h = h, asked_e = e;
	asked_win_w = win_w, asked_win_h = win_h;
	asked_at = now_s_();
	if (rw_getenv("RUNWAY_STATUS"))
		rw_log("window: asking RISC OS for a %dx%d desktop, eigen factors %d (the mode is %dx%d, %d)", w, h, e, width, height, now);
	if (now >= 0 && now != e) {
		/* SocketKVM's report has no eigen factors (its task keeps those in
		   force): RoMac's own task sets them */
		char m[64];
		int n = snprintf(m, sizeof m, "%d %d %d %d\n", w, h, e, e);
		integ_write("mode", m, (size_t)n);
	} else
		send_report(R_RESIZE, (uint32_t)w, (uint32_t)h, 0);
}

static void request_mode(int w, int h)
{
	int win_w = w, win_h = h;
	w &= ~1;
	int e = wanted_eigen(w, h);
	if (e == 0)
		w *= 2, h *= 2;
	while ((long)w * h * 4 > 64L << 20)
		w /= 2, h /= 2;
	request_pixels(w, h, e, win_w, win_h);
}

/* The size of a RISC OS pixel in points, from the mode's shape and its eigen
   factors. True if it has changed. */
static bool pix_update(void)
{
	int sw = 1, sh = 1, ew = 0, eh = 0;
	display_pixel_shape(width, height, asked_w, asked_h, &sw, &sh);
	int e = ro_eigen(&ew, &eh);
	if (e < 0 || ew != width || eh != height)	/* the task hasn't said yet */
		e = width == asked_w && height == asked_h ? asked_e : 1;
	/* a High Resolution mode stays at half a point to a pixel until RISC OS
	   leaves it: dragged to an ordinary screen, the window doubled in size
	   until the new mode came */
	static int half_w, half_h;
	if (e == 0 && hires_backing >= 2)
		half_w = width, half_h = height;
	else if (e != 0 || width != half_w || height != half_h)
		half_w = half_h = 0;
	double k = half_w ? 0.5 : 1;
	double w = sw * k, h = sh * k;
	if (w == pix_w && h == pix_h)
		return false;
	pix_w = w, pix_h = h;
	return true;
}

static double now_s_(void);
static double now_s(void) { return now_s_(); }
static double now_s_(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static double cpu_s(void)
{
	struct rusage u;
	getrusage(RUSAGE_SELF, &u);
	return u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6 + u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6;
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
	[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"ShowStatusBar" : @YES, @"ShowNetworkShares" : @YES }];
	show_status = [NSUserDefaults.standardUserDefaults boolForKey:@"ShowStatusBar"];
	/* RUNWAY_NETWORK_SHARES=0|1 overrides the setting (tests) */
	const char *nsh = rw_getenv("RUNWAY_NETWORK_SHARES");
	media_show_network(nsh ? atoi(nsh) != 0 : [NSUserDefaults.standardUserDefaults boolForKey:@"ShowNetworkShares"]);
	NSRect content = NSMakeRect(0, 0, req_w, req_h + (show_status ? 28 : 0));
	win = [[NSWindow alloc] initWithContentRect:content
					  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
						    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
					    backing:NSBackingStoreBuffered
					      defer:NO];
	/* extended logging (Help menu) and strict hardware mode (Settings) say so
	   in the title, so it's plain they're on */
	win.title = [NSString stringWithFormat:@"RoMac %s%@%@", display_version(),
					       stricthw_on() ? @" \u2014 Strict Hardware" : @"",
					       rw_getenv("RUNWAY_EXTENDED_LOG") ? @" \u2014 Extended Logging" : @""];
	win.delegate = self;
	/* a new version of RoMac (appupdate.m): its restart as Restart RISC OS's */
	appupdate_start(win, rw_getenv("RUNWAY_EVENTS") != NULL, ^{
		restart_requested = true;
		quit_reason = "a new version of RoMac";
		[NSApp terminate:nil];
	});
	win.backgroundColor = NSColor.blackColor;
	win.acceptsMouseMovedEvents = YES;

	NSView *root = [[NSView alloc] initWithFrame:content];
	view = [[ScreenView alloc] initWithFrame:NSMakeRect(0, show_status ? 28 : 0, req_w, req_h)];
	view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
	[root addSubview:view];
	/* each mouse's own moves (see "the mouse for games") */
	ScreenView *sv = view;
	void (^hook)(GCMouse *) = ^(GCMouse *m) {
		m.handlerQueue = dispatch_get_main_queue();
		m.mouseInput.mouseMovedHandler = ^(GCMouseInput *in, float dx, float dy) {
			[sv gcMove:dx y:dy];
		};
	};
	for (GCMouse *m in GCMouse.mice)
		hook(m);
	[NSNotificationCenter.defaultCenter addObserverForName:GCMouseDidConnectNotification object:nil
	    queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { hook(n.object); }];

	NSVisualEffectView *bar = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, req_w, 28)];
	bar.material = NSVisualEffectMaterialTitlebar;
	bar.autoresizingMask = NSViewWidthSizable;
	[root addSubview:bar];
	statusBar = bar;

	meter = [[NSView alloc] initWithFrame:NSMakeRect(10, 9, 120, 10)];
	meter.wantsLayer = YES;
	meter.layer.backgroundColor = [NSColor colorWithWhite:0.5 alpha:0.25].CGColor;
	meter.layer.cornerRadius = 5;
	meterFill = [CALayer layer];
	meterFill.frame = CGRectMake(0, 0, 0, 10);
	meterFill.cornerRadius = 5;
	meterFill.backgroundColor = NSColor.systemGreenColor.CGColor;
	[meter.layer addSublayer:meterFill];
	[bar addSubview:meter];

	speed = [NSTextField labelWithString:@"starting…"];
	speed.font = [NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightSemibold];
	speed.frame = NSMakeRect(140, 5, 200, 18);
	[bar addSubview:speed];

	detail = [NSTextField labelWithString:@""];
	detail.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular];
	detail.textColor = NSColor.secondaryLabelColor;
	detail.frame = NSMakeRect(340, 6, req_w - 490, 16);
	detail.autoresizingMask = NSViewWidthSizable;
	detail.lineBreakMode = NSLineBreakByTruncatingTail;
	[bar addSubview:detail];

	/* how big RISC OS's screen is drawn: 100% is one RISC OS pixel (or a
	   double one, in the old modes) to one point; less when a mode
	   bigger than the window is shrunk to fit */
	scaleLabel = [NSTextField labelWithString:@""];
	scaleLabel.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular];
	scaleLabel.textColor = NSColor.secondaryLabelColor;
	scaleLabel.alignment = NSTextAlignmentRight;
	scaleLabel.frame = NSMakeRect(req_w - 140, 6, 130, 16);
	scaleLabel.autoresizingMask = NSViewMinXMargin;
	scaleLabel.toolTip = @"The size RISC OS's screen is drawn at: 100% is one RISC OS pixel to one Mac point. "
			     @"Less when a mode bigger than the window is shrunk to fit it.";
	[bar addSubview:scaleLabel];
	statusBar.hidden = !show_status;

	win.contentView = root;
	win.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
	win.contentMinSize = NSMakeSize(320, 268);
	/* RUNWAY_DISPLAY=builtin: on the Mac's own screen (a laptop's, with
	   its 120 Hz refresh) rather than the main one */
	const char *want = rw_getenv("RUNWAY_DISPLAY");
	NSScreen *on = nil;
	if (want && !strcmp(want, "builtin"))
		for (NSScreen *sc in NSScreen.screens) {
			CGDirectDisplayID id = [sc.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
			if (CGDisplayIsBuiltin(id))
				on = sc;
		}
	/* after Restart RISC OS: the window where it was, at its size, on
	   whichever screen, and full screen again if it was (saveForRestart) */
	const char *rf = getenv("RUNWAY_WINDOW_FRAME");
	bool refull = getenv("RUNWAY_WINDOW_FULL") != NULL;
	double fx, fy, fw, fh;
	bool restored = false;
	if (rf && sscanf(rf, "%lf %lf %lf %lf", &fx, &fy, &fw, &fh) == 4) {
		NSRect f = NSMakeRect(fx, fy, fw, fh);
		for (NSScreen *sc in NSScreen.screens)
			if (NSIntersectsRect(sc.frame, f))
				restored = true;
		rw_log("window: frame from before the restart %s%s", rf, restored ? "" : ", on no screen now: not used");
		if (restored) {
			[win setFrame:f display:NO];
			sized_w = req_w, sized_h = req_h;	/* the mode it had: the window stays */
			hold_frame_until = now_s() + 60;	/* and through boot's own modes */
		}
	}
	unsetenv("RUNWAY_WINDOW_FRAME");
	unsetenv("RUNWAY_WINDOW_FULL");
	if (restored)
		;
	else if (on) {
		NSRect v = on.visibleFrame, f = win.frame;
		[win setFrameOrigin:NSMakePoint(NSMidX(v) - f.size.width / 2, NSMidY(v) - f.size.height / 2)];
	} else
		[win center];
	bool behind = rw_getenv("RUNWAY_BEHIND") != NULL;	/* (tests: behind the other windows, not taking the focus) */
	if (behind)
		[win orderBack:nil];
	else
		[win makeKeyAndOrderFront:nil];
	[win makeFirstResponder:view];
	if (restored && refull)
		[win toggleFullScreen:nil];
	if (!behind)
		[NSApp activateIgnoringOtherApps:YES];

	t_last = now_s();
	cpu_last = cpu_s();
	t_start = t_last;
	shown = true;		/* (windowDidChangeOcclusionState says when not) */
	hires_backing = win.backingScaleFactor;
	load_events();
	/* Frames come from the display's refresh (60 or 120 Hz), which macOS
	   keeps to time; a plain timer at 60 Hz was coalesced to 8-18 Hz,
	   capping the screen at that. The timer stays as a fallback (it runs
	   while the window is hidden, for scripted runs) at a low rate. */
	double hz = rw_getenv("RUNWAY_HZ") ? atof(rw_getenv("RUNWAY_HZ")) : 60;
	if (@available(macOS 14.0, *)) {
		if (!rw_getenv("RUNWAY_NO_DISPLAYLINK")) {
			CADisplayLink *dl = [view displayLinkWithTarget:self selector:@selector(frame:)];
			/* the display's top rate (120 Hz on a ProMotion screen) */
			dl.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 120);
			[dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
		}
	}
	timer = [NSTimer timerWithTimeInterval:1.0 / hz target:self selector:@selector(tick:) userInfo:nil repeats:YES];
	timer.tolerance = 0;
	[[NSRunLoop currentRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}

- (void)frame:(id)link
{
	linked = now_s();
	[self tick:nil];
}

static double draw_s, draw_max;	/* time in tick, for RUNWAY_SHOT's log */
static int draw_n;

- (void)tick:(NSTimer *)t
{
	double t0 = now_s();
	/* the timer is for when the display's refresh doesn't come. With no
	   one to see it, ten times a second will do: the clipboard, the lights
	   and the tests' scripts */
	static double timed;
	if (t && t0 - linked < 0.05)
		return;
	if (t && !shown && !scripted && !rw_getenv("RUNWAY_SHOT") && t0 - timed < 0.1)
		return;
	timed = t0;
	[self tick2];
	double d = now_s() - t0;
	draw_s += d;
	draw_n++;
	if (d > draw_max)
		draw_max = d;
}

/* RISC OS's Caps Lock follows the Mac's (macOS gives Caps Lock as a state,
   and RISC OS starts with its own on), and its Num Lock stays on (a Mac has
   no Num Lock key, and its keypad should type digits): a key press when
   they differ, then wait for RISC OS's LEDs to say it took */
static void sync_leds(double now)
{
	if (ro_leds < 0 || rw_getenv("RUNWAY_NO_LEDSYNC"))
		return;
	if (leds_pending && now - leds_sent < 1.0)
		return;
	bool mac_caps = (NSEvent.modifierFlags & NSEventModifierFlagCapsLock) != 0;
	bool sent = false;
	if (mac_caps != ((ro_leds & 1) != 0)) {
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
		leds_sent = now;
	}
}

/* the window's size for a mode RISC OS has changed to */
- (void)fitWindow
{
	if (width > 0 && !full && (width != sized_w || height != sized_h)) {
		sized_w = width;
		sized_h = height;
		NSRect f = win.frame;
		NSRect c = [win contentRectForFrameRect:f];
		bool held = now_s() < hold_frame_until;
		if (held && width == req_w && height == req_h)
			hold_frame_until = 0;	/* back in the mode it had before the restart */
		/* the mode the window asked for: its own size (a drag or a
		   zoom), so the window stays as it is, unless a program's
		   mode had changed it meanwhile (a game's 320x256, then
		   Escape to the desktop): then back to the size that asked */
		bool asked = width == asked_w && height == asked_h;
		bool own = asked && fabs(c.size.width - asked_win_w) < 1 &&
		    fabs(c.size.height - [self barH] - asked_win_h) < 1;
		if (own || held) {
		} else {
			/* a mode RISC OS chose (the monitor icon, a program), or
			   the window's own again after one:
			   the window's screen area at the mode's size, in
			   points, shrunk only as far as the screen needs */
			NSRect vis = win.screen.visibleFrame;
			double title = f.size.height - c.size.height;
			double dw = (double)width * pix_w, dh = (double)height * pix_h;
			if (asked)
				dw = asked_win_w, dh = asked_win_h;
			double sc = fmin(1.0, fmin(vis.size.width / dw, (vis.size.height - title - [self barH]) / dh));
			c.size = NSMakeSize(floor(dw * sc), floor(dh * sc) + [self barH]);
			NSRect nf = [win frameRectForContentRect:c];
			nf.origin.x = f.origin.x;
			nf.origin.y = f.origin.y + f.size.height - nf.size.height;	/* the top stays */
			/* and on the screen */
			if (NSMaxX(nf) > NSMaxX(vis))
				nf.origin.x = NSMaxX(vis) - nf.size.width;
			if (nf.origin.x < vis.origin.x)
				nf.origin.x = vis.origin.x;
			if (nf.origin.y < vis.origin.y)
				nf.origin.y = vis.origin.y;
			if (NSMaxY(nf) > NSMaxY(vis))
				nf.origin.y = NSMaxY(vis) - nf.size.height;
			if (rw_getenv("RUNWAY_STATUS"))
				rw_log("window: mode %dx%d from RISC OS: window %.0fx%.0f at %.0f,%.0f", width, height,
				       nf.size.width, nf.size.height, nf.origin.x, nf.origin.y);
			sizing_self = true;
			[win setFrame:nf display:YES animate:NO];
			sizing_self = false;
		}
	}
}

/* High Resolution: a mode to match when it's turned on or off, when the
   window goes to a screen of another kind, and when RISC OS's desktop has
   started (its first mode is an ordinary one) */
- (void)hiresCheck
{
	hires_backing = win.backingScaleFactor;
	int ew = 0, eh = 0, e = ro_eigen(&ew, &eh);
	if (e < 0) {
		eigen_seen = false;
		return;
	}
	NSRect c = [win contentRectForFrameRect:win.frame];
	int w = (int)c.size.width, h = (int)(c.size.height - [self barH]);
	static int last_want = 1;
	int want = wanted_eigen(w, h);
	bool first = !eigen_seen;
	if ((!first && want == last_want) || win.inLiveResize)
		return;
	/* not while the window is being dragged: it goes back and forth between
	   two screens' kinds, and each would be a new mode */
	if (!first && (NSEvent.pressedMouseButtons & 1) && !scripted)
		return;
	/* the size it asked for last, if RISC OS hasn't got to that mode yet: the
	   window may not be at its own size until it does */
	if (asked_at && now_s_() - asked_at < 2)
		w = (int)asked_win_w, h = (int)asked_win_h;
	eigen_seen = true;
	last_want = want;
	if (e == want || [self deferMode])
		return;
	rw_log("window: High Resolution %s: eigen factors %d (%.0f pixels to a point)", want ? "off" : "on", want, hires_backing);
	sized_w = sized_h = 0;
	request_mode(w, h);
}

- (void)toggleHires:(NSMenuItem *)item
{
	hires_on = !hires_on;
	[NSUserDefaults.standardUserDefaults setBool:hires_on forKey:@"HighResolution"];
	item.state = hires_on ? NSControlStateValueOn : NSControlStateValueOff;
	[self hiresCheck];
}

/* Nothing is drawn while none of the window can be seen (it's minimised,
   covered, or on another Space); RISC OS runs on. Then the latest screen at
   once when it can be. */
- (void)windowDidChangeOcclusionState:(NSNotification *)n
{
	bool s = (win.occlusionState & NSWindowOcclusionStateVisible) != 0;
	if (s == shown)
		return;
	shown = s;
	if (rw_getenv("RUNWAY_STATUS"))
		rw_log("window: %s", s ? "seen again: drawing" : "none of it can be seen: not drawing");
	if (s)
		[self tick2];
}

- (void)tick2
{
	sync_leds(now_s());
	if (!ro_ptr_shown)
		ptr_on_since = 0;
	else if (!ptr_on_since)
		ptr_on_since = now_s();
	if (mode_deferred && ptr_on_since && now_s() - ptr_on_since >= 1 && !full && !win.inLiveResize) {
		mode_deferred = false;
		NSRect c = [win contentRectForFrameRect:win.frame];
		rw_log("window: RISC OS's pointer is back on: asking for the window's mode");
		request_mode((int)c.size.width, (int)(c.size.height - [self barH]));
	}
	[view captureCheck];
	clip_poll(now_s());
	here_poll(now_s());
	dragout_poll(now_s());
	if (dragout_state == DO_READY && scripted)
		dragout_state = DO_IDLE;	/* the test reads the log */
	[view dragoutStart];
	bool changed;
	id img = nil;	/* an IOSurface, or (classic) a CGImage */
	[self hiresCheck];
	bool reshaped = pix_update();
	if (reshaped) {
		sized_w = sized_h = 0;
		[view placeScreen];
	}
	/* Nothing seen: nothing drawn. And a screen at rest (no change, and no
	   key or move, for half a second) is looked at 30 times a second, not
	   120: looking for changes means reading all of it, a quarter of a core
	   in High Resolution. The first change brings back every frame. */
	static double last_change, last_look;
	double look = now_s();
	bool rest = look - last_change > 0.5 && look - last_input > 0.5;
	if (!shown && !scripted && !rw_getenv("RUNWAY_SHOT"))
		;
	else if (rest && look - last_look < 0.03)
		;
	else if (last_look = look, classic_screen())
		img = (__bridge_transfer id)grab_classic(&changed);
	else
		img = (__bridge id)grab(&changed);
	if (img) {
		last_change = look;
		[view showScreen:img];
		if (rw_getenv("RUNWAY_SHOT"))
			shot_pending = true;
		frames++;
	}
	if (img || reshaped)
		[self fitWindow];
	run_events();
	double n = now_s();
	/* RUNWAY_SHOT=FILE.png: the latest screen, written there at most each
	   second (for checking the window without looking at it) */
	static double shot_t;
	if (shot_pending && n - shot_t >= 1) {
		shot_t = n;
		const char *shot = rw_getenv("RUNWAY_SHOT");
		CFURLRef u = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)shot, (CFIndex)strlen(shot), false);
		CGImageDestinationRef d = CGImageDestinationCreateWithURL(u, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
		CGImageRef img = current_image();
		if (d && img) {
			CGImageDestinationAddImage(d, img, NULL);
			CGImageDestinationFinalize(d);
		}
		if (d)
			CFRelease(d);
		if (img)
			CGImageRelease(img);
		CFRelease(u);
		shot_pending = false;
	}
	if (n - t_last >= 0.5) {
		uint64_t insns = __atomic_load_n(&guest_insns, __ATOMIC_RELAXED);
		uint64_t run_ns = __atomic_load_n(&guest_run_ns, __ATOMIC_RELAXED);
		uint64_t fast = 0, slow = 0;
		swi_stats(&fast, &slow);
		uint64_t swis = fast + slow;
		double dt = n - t_last, cpu = cpu_s();
		double ran = (double)(run_ns - run_ns_last) / 1e9;
		/* the processor's speed: instructions per second of running them
		   (RISC OS idles between events; that's the load, shown apart) */
		if (ran > 0.002)
			mips = (double)(insns - insns_last) / ran / 1e6;
		double load = fmin(100, ran / dt * 100);
		double swips = (double)(swis - swis_last) / dt;
		double fps = frames / dt;
		double cpupc = (cpu - cpu_last) / dt * 100;
		if (mips > mips_peak && ran > 0.05)
			mips_peak = mips;
		bool busy = load >= 10;
		NSColor *c = mips >= 1000 ? NSColor.systemGreenColor : mips >= 300 ? NSColor.systemYellowColor
										  : NSColor.systemOrangeColor;
		if (busy) {
			speed.stringValue = mips >= 1000 ? [NSString stringWithFormat:@"%.2f GIPS", mips / 1000]
							 : [NSString stringWithFormat:@"%.0f MIPS", mips];
			speed.textColor = c;
		} else {
			/* waiting for events: nothing to measure */
			speed.stringValue = @"idle";
			speed.textColor = NSColor.secondaryLabelColor;
			c = NSColor.tertiaryLabelColor;
		}
		detail.stringValue = [NSString
		    stringWithFormat:@"load %3.0f%%  ·  peak %.2f GIPS  ·  screen %2.0f fps  ·  SWIs %.0fk/s  ·  "
				     @"host CPU %3.0f%%  ·  %ld Hz display  ·  Tarmac %s · 32-bit ARM on %@, no VM",
				     load, mips_peak / 1000, fps, swips / 1000, cpupc, (long)win.screen.maximumFramesPerSecond, engine_name, cpu_name()];
		if (width > 0) {
			NSRect r = [view screenRect];
			double dw = (double)width * pix_w;
			scaleLabel.stringValue = [NSString stringWithFormat:@"%d×%d  %.0f%%", width, height,
									     dw > 0 ? r.size.width / dw * 100 : 100];
		}
		/* the meter: speed, full at 3 GIPS */
		double frac = busy ? fmin(1.0, mips / 3000.0) : 0;
		[CATransaction begin];
		[CATransaction setAnimationDuration:0.4];
		meterFill.frame = CGRectMake(0, 0, 120 * frac, 10);
		meterFill.backgroundColor = c.CGColor;
		[CATransaction commit];
		/* slow paths, into the log every 5 s while they're many: flat-map
		   faults (host) and the guest's own faults and undefined
		   instructions (each a signal frame in RISC OS) */
		{
			extern uint64_t block_faults, guest_aborts, guest_undefs;
			extern uint32_t guest_undef_last[2];
			extern void mem_fault_report(void);
			static uint64_t bf0, ga0, gu0;
			static double t5;
			if (n - t5 >= 5) {
				uint64_t bf = __atomic_load_n(&block_faults, __ATOMIC_RELAXED);
				uint64_t ga = __atomic_load_n(&guest_aborts, __ATOMIC_RELAXED);
				uint64_t gu = __atomic_load_n(&guest_undefs, __ATOMIC_RELAXED);
				double d5 = t5 ? n - t5 : 5;
				if (t5 && (bf - bf0 + ga - ga0 + gu - gu0) / d5 > 2000) {
					rw_log("slow paths: %.0f flat-map faults/s, %.0f guest aborts/s, %.0f undefined/s "
					       "(last %08x at %08x)", (bf - bf0) / d5, (ga - ga0) / d5, (gu - gu0) / d5,
					       guest_undef_last[0], guest_undef_last[1]);
					if ((bf - bf0) / d5 > 2000)
						mem_fault_report();
					extern uint64_t inval_calls[4], inval_bytes[4];
					extern uint32_t inval_last[4][2];
					static uint64_t ic0[2], ib0[2], mc0;
					extern uint64_t map_calls;
					rw_log("memory map calls per s: %.0f", (map_calls - mc0) / d5);
					mc0 = map_calls;
					rw_log("invalidations per s: map changes %.0f (%.0f KB, last %08x+%x), cacheflush %.0f "
					       "(%.0f KB, last %08x+%x)", (inval_calls[0] - ic0[0]) / d5,
					       (inval_bytes[0] - ib0[0]) / d5 / 1024, inval_last[0][0], inval_last[0][1],
					       (inval_calls[1] - ic0[1]) / d5, (inval_bytes[1] - ib0[1]) / d5 / 1024,
					       inval_last[1][0], inval_last[1][1]);
					for (int q = 0; q < 2; q++)
						ic0[q] = inval_calls[q], ib0[q] = inval_bytes[q];
				}
				/* Tarmac's translations: how often code is translated,
				   thrown away (its code changed, or an access kept
				   faulting), put back unchanged, or the whole cache
				   emptied; logged while any of it is busy */
				extern void threads_chunk_stats(tarmac_chunk_stats *);
				static tarmac_chunk_stats c0;
				tarmac_chunk_stats c;
				threads_chunk_stats(&c);
#define D(f) ((double)(c.f - c0.f) / d5)
				/* a full code cache drops its oldest eighth (Tarmac's T7), and
				   native code memory is reclaimed as a ring */
				if (t5 && (c.evictions != c0.evictions || c.native_reclaims != c0.native_reclaims))
					rw_log("cache evictions per s: %.2f (%.0f chunks), native code reclaims %.2f (%.0f chunks' code)",
					       D(evictions), D(evicted), D(native_reclaims), D(native_dropped));
				if (t5 && (D(translated) >= 100 || D(invalidated) >= 50 || c.flushes != c0.flushes))
					rw_log("translation per s: %.0f translated, %.0f discarded (%.0f while running), %.0f revived, "
					       "%.2f cache flushes (full: %llu chunks, %llu armlets, %llu code; asked %llu, in all); "
					       "holding %llu chunks, %llu KB of code",
					       D(translated), D(invalidated), D(exit_invalidated), D(revived), D(flushes),
					       (unsigned long long)c.flush_chunks_full, (unsigned long long)c.flush_armlets_full,
					       (unsigned long long)c.flush_code_full, (unsigned long long)c.flush_requested,
					       (unsigned long long)c.chunks_held, (unsigned long long)c.native_code_bytes >> 10);
#undef D
				c0 = c;
				bf0 = bf, ga0 = ga, gu0 = gu, t5 = n;
			}
		}
		if (rw_getenv("RUNWAY_SHOT") || rw_getenv("RUNWAY_STATUS"))
		{
			static uint64_t px_last;
			fprintf(stderr, "runway: status: %s | %s | %s | ticks %d, draw %.1f ms/s, max %.1f ms, converted %.2f Mpixel/s\n",
				speed.stringValue.UTF8String, detail.stringValue.UTF8String, scaleLabel.stringValue.UTF8String,
				draw_n, draw_s / dt * 1000, draw_max * 1000, (double)(grab_px_converted - px_last) / dt / 1e6);
			px_last = grab_px_converted;
		}
		draw_s = draw_max = 0;
		draw_n = 0;
		t_last = n;
		cpu_last = cpu;
		insns_last = insns;
		run_ns_last = run_ns;
		swis_last = swis;
		frames = 0;
	}
}

static NSString *cpu_name(void)
{
	static NSString *name;
	if (!name) {
		char b[128] = "";
		size_t l = sizeof b;
		sysctlbyname("machdep.cpu.brand_string", b, &l, NULL, 0);
		name = b[0] ? @(b) : @"Apple silicon";
	}
	return name;
}

/* The window resized without a live resize (a tiling, or a frame set from
   outside) and not by RoMac itself: a mode of its new size once it settles.
   A zoom (the green button, a double click on the title bar) animates as a
   live resize, so it ends in windowDidEndLiveResize. */
- (void)windowDidResize:(NSNotification *)n
{
	if (full || (scripted && !script_zoom) || sizing_self || win.inLiveResize || !statusBar)
		return;
	/* a zoom animates through many sizes: ask once it has settled */
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(zoomSettled) object:nil];
	[self performSelector:@selector(zoomSettled) withObject:nil afterDelay:0.3];
}

- (void)zoomSettled
{
	script_zoom = false;
	if (full || win.inLiveResize)
		return;
	NSRect c = [win contentRectForFrameRect:win.frame];
	if ([self deferMode])
		return;
	sized_w = sized_h = 0;
	if (rw_getenv("RUNWAY_STATUS"))
		rw_log("window: zoomed to %.0f x %.0f, asking for that mode", c.size.width, c.size.height - [self barH]);
	request_mode((int)c.size.width, (int)(c.size.height - [self barH]));
}

- (bool)deferMode
{
	if (ro_ptr_shown)
		return false;
	if (!mode_deferred)
		rw_log("window: resized while RISC OS's pointer is off (a game): the picture is scaled, the mode is kept till the pointer is back on");
	mode_deferred = true;
	return true;
}

/* The window resized by hand: a mode of its new size once the drag ends
   (while it lasts, the screen is scaled to fit) */
- (void)windowDidEndLiveResize:(NSNotification *)n
{
	if (full || (scripted && !script_zoom))
		return;
	script_zoom = false;
	NSRect c = [win contentRectForFrameRect:win.frame];
	if ([self deferMode])
		return;
	sized_w = sized_h = 0;		/* the mode that comes is the window's own size */
	request_mode((int)c.size.width, (int)(c.size.height - [self barH]));
}

/* macOS full screen: no status bar, and a mode the screen's size in points
   (so a Retina screen shows each RISC OS pixel as 2 x 2, sharp); back to
   the mode before when it ends */
- (void)windowWillEnterFullScreen:(NSNotification *)n
{
	full = true;
	pre_w = width;
	pre_h = height;
	pre_e = pix_w < 1 ? 0 : 1;
	pre_frame = win.frame;
	statusBar.hidden = YES;
	view.frame = win.contentView.bounds;
}

- (void)windowDidEnterFullScreen:(NSNotification *)n
{
	view.frame = win.contentView.bounds;
	/* the window's area, not the screen's: below a MacBook's camera notch */
	NSSize s = win.contentView.bounds.size;
	request_mode((int)s.width, (int)s.height);
	[self showFullScreenHint];
}

/* How to leave full screen, as it isn't obvious without the title bar: a
   soft message in the middle of the screen (easy to miss at the top of a
   big monitor) for a few seconds, each time */
- (void)showFullScreenHint
{
	static NSVisualEffectView *hint;
	[hint removeFromSuperview];
	NSTextField *t = [NSTextField labelWithString:
		@"To leave full screen, press Control-Command-F or Command-Return,\n"
		@"or move the pointer to the top of the screen and click the green button."];
	t.font = [NSFont systemFontOfSize:15 weight:NSFontWeightMedium];
	t.alignment = NSTextAlignmentCenter;
	t.maximumNumberOfLines = 2;
	[t sizeToFit];
	NSSize ts = t.frame.size;
	NSView *root = win.contentView;
	NSRect b = root.bounds;
	hint = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(floor((b.size.width - ts.width - 48) / 2),
								  floor((b.size.height - ts.height - 28) / 2), ts.width + 48, ts.height + 28)];
	hint.material = NSVisualEffectMaterialHUDWindow;
	hint.blendingMode = NSVisualEffectBlendingModeWithinWindow;
	hint.state = NSVisualEffectStateActive;
	hint.wantsLayer = YES;
	hint.layer.cornerRadius = 12;
	hint.layer.masksToBounds = YES;
	hint.autoresizingMask = NSViewMinXMargin | NSViewMaxXMargin | NSViewMinYMargin | NSViewMaxYMargin;
	t.frame = NSMakeRect(24, 14, ts.width, ts.height);
	[hint addSubview:t];
	[root addSubview:hint positioned:NSWindowAbove relativeTo:nil];
	NSVisualEffectView *mine = hint;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		[NSAnimationContext runAnimationGroup:^(NSAnimationContext *c) {
			c.duration = 1.0;
			mine.animator.alphaValue = 0;
		} completionHandler:^{
			[mine removeFromSuperview];
		}];
	});
}

/* the keyboard went to another window or app: RISC OS lets go of every key
   it thinks is held (their ups go elsewhere now) */
- (void)windowDidResignKey:(NSNotification *)n
{
	keys_release_all();
	[view releaseMouse];
}

/* back in RoMac (Cmd-Tab, a click): the mouse is captured again when it's
   over RISC OS's screen, without the click Command's letting go needs */
- (void)applicationDidBecomeActive:(NSNotification *)n
{
	released_by_user = false;
}

- (void)applicationDidResignActive:(NSNotification *)n
{
	keys_release_all();
	[view releaseMouse];
}

- (void)windowWillExitFullScreen:(NSNotification *)n
{
	statusBar.hidden = !show_status;
}

- (void)windowDidExitFullScreen:(NSNotification *)n
{
	full = false;
	NSRect b = win.contentView.bounds;
	view.frame = NSMakeRect(0, [self barH], b.size.width, b.size.height - [self barH]);
	sized_w = sized_h = 0;
	if (pre_w > 0)
		request_pixels(pre_w, pre_h, pre_e, (int)b.size.width, (int)(b.size.height - [self barH]));
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a
{
	if (!quit_reason)
		quit_reason = "the user closed the window";
	return YES;
}

/* The close button quits RoMac, after the same question as Quit: the window
   stays until the answer, so Cancel leaves everything as it was */
- (BOOL)windowShouldClose:(NSWindow *)w
{
	quit_reason = "the user closed the window";
	[NSApp terminate:w];
	return NO;
}

/* Confirm Before Quitting: the close button, Quit RoMac (menu, Command-Q)
   and the Dock's Quit ask first, as RISC OS stops at once, unsaved work and
   all. Not asked: restarts (asked already, or RISC OS's own), the Mac
   logging out, restarting or shutting down, scripted quits. */
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)a
{
	if (restart_requested || quit_confirmed || ![NSUserDefaults.standardUserDefaults boolForKey:@"ConfirmQuit"] ||
	    quit_is_system())
		return NSTerminateNow;
	NSAlert *al = [NSAlert new];
	al.messageText = @"Quit RoMac?";
	al.informativeText = @"Anything not saved will be lost. Choose Shutdown from the Task Manager menu to close "
			     @"applications before quitting.";
	[al addButtonWithTitle:@"Quit"];
	[al addButtonWithTitle:@"Cancel"];
	al.showsSuppressionButton = YES;
	al.suppressionButton.title = @"Don't ask again";
	void (^done)(NSModalResponse) = ^(NSModalResponse r) {
		bool yes = r == NSAlertFirstButtonReturn;
		if (yes && al.suppressionButton.state == NSControlStateValueOn) {
			[NSUserDefaults.standardUserDefaults setBool:NO forKey:@"ConfirmQuit"];
			confirm_item.state = NSControlStateValueOff;
		}
		if (!yes)
			quit_reason = NULL;
		[NSApp replyToApplicationShouldTerminate:yes];
	};
	[NSApp activateIgnoringOtherApps:YES];
	if (win.visible && !win.miniaturized && !win.attachedSheet)
		[al beginSheetModalForWindow:win completionHandler:done];
	else
		done([al runModal]);
	return NSTerminateLater;
}

- (void)toggleConfirmQuit:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"ConfirmQuit"];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
}

/* Quit RoMac (the menu, or Command-Q) */
- (void)quitFromMenu:(id)sender
{
	quit_reason = "the user chose Quit RoMac";
	[NSApp terminate:sender];
}

- (void)toggleButtonOrder:(NSMenuItem *)item
{
	riscos_buttons = !riscos_buttons;
	[NSUserDefaults.standardUserDefaults setBool:riscos_buttons forKey:@"RISCOSButtonOrder"];
	item.state = riscos_buttons ? NSControlStateValueOn : NSControlStateValueOff;
}

/* ---- Restart RISC OS ---- */

/* Restart: Runway runs again in its own place (the same process, arguments
   and environment, as if RoMac had been started afresh), with only standard
   input, output and error kept open: RISC OS boots from the beginning. In
   RoMac.app the launcher keeps waiting on the same process. */

/* Why RoMac is quitting, for the log: set by the menu's Quit and by the
   window closing; otherwise macOS sent the quit (logout, shutdown, restart,
   or another program such as a script), which its Apple event says. Every
   way RoMac ends writes a line, so a log with none ended in a crash. */
static const char *quit_reason;
static NSMenuItem *confirm_item;	/* Confirm Before Quitting */

/* the Mac logging out, restarting or shutting down */
static bool quit_is_system(void)
{
	NSAppleEventDescriptor *e = NSAppleEventManager.sharedAppleEventManager.currentAppleEvent;
	if (!e || e.eventID != kAEQuitApplication)
		return false;
	switch ([e attributeDescriptorForKeyword:kAEQuitReason].enumCodeValue) {
	case kAELogOut: case kAEReallyLogOut: case kAEShowRestartDialog: case kAERestart:
	case kAEShowShutdownDialog: case kAEShutDown:
		return true;
	default:
		return false;
	}
}

static const char *quit_reason_from_event(void)
{
	NSAppleEventDescriptor *e = NSAppleEventManager.sharedAppleEventManager.currentAppleEvent;
	if (!e || e.eventID != kAEQuitApplication)
		return "macOS asked RoMac to quit";
	switch ([e attributeDescriptorForKeyword:kAEQuitReason].enumCodeValue) {
	case kAELogOut:
	case kAEReallyLogOut:
		return "the user logged out";
	case kAEShowRestartDialog:
	case kAERestart:
		return "the Mac is restarting";
	case kAEShowShutdownDialog:
	case kAEShutDown:
		return "the Mac is shutting down";
	default:
		return "another program asked RoMac to quit (a script or the Dock)";
	}
}

/* stopped from outside by a signal (kill, Ctrl-C in Terminal, the
   launcher's own end): logged, then the usual 128 + signal status */
static void watch_stop_signals(void)
{
	static dispatch_source_t src[3];
	int sigs[3] = { SIGTERM, SIGINT, SIGHUP };
	for (int i = 0; i < 3; i++) {
		int sg = sigs[i];
		signal(sg, SIG_IGN);
		src[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sg, 0,
						dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
		dispatch_source_set_event_handler(src[i], ^{
			rw_log("stopped from outside by signal %d (%s): not a crash", sg, strsignal(sg));
			risc3d_stop();
			fflush(NULL);
			_exit(128 + sg);
		});
		dispatch_resume(src[i]);
	}
}

/* a file of NUL-separated strings (the launcher's launch-env, launch-args)
   added to v from v[n] (at most max, NULL-terminated); their memory isn't
   freed (the process is about to become another program) */
static int read_strings(const char *path, char **v, int n, int max)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return -1;
	size_t cap = 0, len = 0;
	char *buf = NULL;
	int c;
	while ((c = getc(f)) != EOF) {
		if (len + 1 >= cap)
			buf = realloc(buf, cap = cap ? cap * 2 : 65536);
		buf[len++] = (char)c;
	}
	fclose(f);
	for (size_t i = 0; buf && i < len && n < max; i += strlen(buf + i) + 1) {
		buf[len] = 0;
		v[n++] = buf + i;
	}
	v[n] = NULL;
	return n;
}

extern char **environ;

/* the settings the launcher saves (apps/romac/romac), by their names' starts */
static bool own_setting(const char *e)
{
	static const char *const own[] = { "ROMAC_", "RUNWAY_", "RISC_OS_", "ROL_", "TARMAC_" };
	for (size_t i = 0; i < sizeof own / sizeof *own; i++)
		if (!strncmp(e, own[i], strlen(own[i])))
			return true;
	return false;
}

/* Restart RISC OS: the launcher runs again, in this process, with what it
   was first given (its settings and arguments, saved in
   ROMAC_LAUNCH_SAVED-env and -args) and the window's place and size
   (saveForRestart), so the app's files and RoMac's settings are read afresh,
   as at a quit and reopen. Without a launcher: Runway itself again. */
static void restart_now(void)
{
	rw_log("restarting RISC OS");
	risc3d_stop();
	fflush(NULL);
	const char *l = getenv("ROMAC_LAUNCHER"), *s = getenv("ROMAC_LAUNCH_SAVED");
	if (l && s && access(l, X_OK) == 0) {
		enum { MAX = 4096 };
		static char *env[MAX + 8], *argv[258];
		static char path[PATH_MAX + 16], kv[8][1024];
		snprintf(path, sizeof path, "%s-env", s);
		/* this process's environment, but for our own settings: those are
		   the saved ones, as the launcher was given them */
		int ne = 0;
		for (char **e = environ; *e && ne < MAX; e++)
			if (!own_setting(*e))
				env[ne++] = *e;
		ne = read_strings(path, env, ne, MAX);
		argv[0] = (char *)l;
		snprintf(path, sizeof path, "%s-args", s);
		int na = read_strings(path, argv, 1, 256);
		if (ne > 0 && na >= 1) {
			/* what this run decided: replaces the saved value, if any */
			static const char *const keys[] = { "RUNWAY_WINDOW_FRAME", "RUNWAY_WINDOW_FULL",
							    "RISC_OS_ROL_ScreenWidth", "RISC_OS_ROL_ScreenHeight",
							    "ROMAC_RESTART" };
			setenv("ROMAC_RESTART", "1", 1);
			for (size_t k = 0; k < sizeof keys / sizeof *keys; k++) {
				const char *v = getenv(keys[k]);
				size_t kl = strlen(keys[k]);
				int j = 0;
				for (int i = 0; i < ne; i++)	/* the saved one dropped */
					if (strncmp(env[i], keys[k], kl) || env[i][kl] != '=')
						env[j++] = env[i];
				ne = j;
				if (v) {
					snprintf(kv[k], sizeof kv[k], "%s=%s", keys[k], v);
					env[ne++] = kv[k];
				}
			}
			env[ne] = NULL;
			posix_spawnattr_t at;
			posix_spawn_file_actions_t fa;
			posix_spawnattr_init(&at);
			posix_spawnattr_setflags(&at, POSIX_SPAWN_SETEXEC | POSIX_SPAWN_CLOEXEC_DEFAULT);
			posix_spawn_file_actions_init(&fa);
			for (int fd = 0; fd <= 2; fd++)
				posix_spawn_file_actions_addinherit_np(&fa, fd);
			int e = posix_spawn(NULL, l, &fa, &at, argv, env);
			rw_log("restart: the launcher %s didn't run (%s); Runway again instead", l, strerror(e));
		}
	}
	host_restart_self();
	_exit(1);
}

void macwin_restart_headless(void)
{
	restart_now();	/* (nothing of the window: the launcher's saved settings) */
}

/* Command-S: RISC OS's screen as last shown (a game's 3D picture is in
   it), at the mode's own pixels, as a PNG in HardDisc4.Screenshots (the
   data folder's hd4/Screenshots, ",b60" giving RISC OS its type), named by
   the date and time. Written off the main thread, so a game doesn't stall;
   the window's subtitle says so for a moment. */
- (void)saveScreenshot:(id)sender
{
	command_alone = false;
	const char *data = rw_getenv("RUNWAY_DATA");
	CGImageRef img = data ? current_image() : NULL;
	if (!img) {
		NSBeep();
		return;
	}
	NSDateFormatter *df = [NSDateFormatter new];
	df.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
	df.dateFormat = @"yyyy-MM-dd_HH-mm-ss";
	NSString *dir = [@(data) stringByAppendingPathComponent:@"hd4/Screenshots"];
	[NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *base = [NSString stringWithFormat:@"Shot_%@", [df stringFromDate:NSDate.date]];
	NSString *path = [dir stringByAppendingPathComponent:[base stringByAppendingString:@",b60"]];
	for (int n = 2; [NSFileManager.defaultManager fileExistsAtPath:path]; n++)
		path = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@_%d,b60", base, n]];
	NSWindow *w = win;
	NSString *was = w.subtitle;
	w.subtitle = @"Screenshot saved in HardDisc4.Screenshots";
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if ([w.subtitle isEqualToString:@"Screenshot saved in HardDisc4.Screenshots"])
			w.subtitle = captured ? @"Press \u2318 to release the mouse" : was;
	});
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		NSURL *u = [NSURL fileURLWithPath:path];
		CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)u, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
		bool ok = false;
		if (d) {
			CGImageDestinationAddImage(d, img, NULL);
			ok = CGImageDestinationFinalize(d);
			CFRelease(d);
		}
		rw_log("window: screenshot %zux%zu %s %s", CGImageGetWidth(img), CGImageGetHeight(img),
		       ok ? "saved as" : "not saved:", path.lastPathComponent.UTF8String);
		CGImageRelease(img);
	});
}


- (void)restartRISCOS:(id)sender
{
	NSAlert *a = [NSAlert new];
	a.messageText = @"Restart RISC OS?";
	a.informativeText = @"RISC OS starts again from the beginning, as after a reset. Anything not saved in RISC OS is lost.";
	[a addButtonWithTitle:@"Restart"];
	[a addButtonWithTitle:@"Cancel"];
	[a beginSheetModalForWindow:win completionHandler:^(NSModalResponse r) {
		if (r == NSAlertFirstButtonReturn) {
			restart_requested = true;
			[NSApp terminate:nil];
		}
	}];
}

/* the GPU(s), one line: "GPU: Apple M3 Pro, 18 cores, Metal 3" (Metal's
   name and family, the core count from the accelerator in IOKit) */
static const char *gpu_text(void)
{
	static char text[512];
	if (text[0])
		return text;
	int cores = 0;
	io_iterator_t it;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) == KERN_SUCCESS) {
		io_object_t o;
		while ((o = IOIteratorNext(it))) {
			CFTypeRef v = IORegistryEntryCreateCFProperty(o, CFSTR("gpu-core-count"), kCFAllocatorDefault, 0);
			if (v && CFGetTypeID(v) == CFNumberGetTypeID() && !cores)
				CFNumberGetValue(v, kCFNumberIntType, &cores);
			if (v)
				CFRelease(v);
			IOObjectRelease(o);
		}
		IOObjectRelease(it);
	}
	NSMutableString *g = [NSMutableString stringWithString:@"GPU: "];
	NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
	bool first = true;
	for (id<MTLDevice> d in all) {
		[g appendFormat:@"%@%@", first ? @"" : @"; ", d.name];
		if (cores && first)
			[g appendFormat:@", %d cores", cores];
		if ([d supportsFamily:MTLGPUFamilyMetal3])
			[g appendString:@", Metal 3"];
		else if ([d supportsFamily:MTLGPUFamilyCommon3])
			[g appendString:@", Metal 2"];
		if (!d.hasUnifiedMemory && d.recommendedMaxWorkingSetSize)
			[g appendFormat:@", %llu GB", (unsigned long long)(d.recommendedMaxWorkingSetSize >> 30)];
		first = false;
	}
	if (first)
		[g appendString:@"none found"];
	snprintf(text, sizeof text, "%s", g.UTF8String);
	return text;
}

/* Help: problems are reported as GitHub issues, with the log */
/* the Mac, for the build's details, one line each:
     MacBook Pro (14-inch, Nov 2023), Mac15,6
     Apple M3 Pro, 11 cores (5 performance, 6 efficiency), 36 GB
     macOS 15.6.1 (24G90), British keyboard
     GPU: Apple M3 Pro, 18 cores, Metal 3
     Displays: Built-in Retina Display 1512×982 points at 2×, 120 Hz; ... */
static NSString *host_details(void)
{
	char chip[128] = "", model[64] = "";
	size_t n = sizeof chip;
	sysctlbyname("machdep.cpu.brand_string", chip, &n, NULL, 0);
	n = sizeof model;
	sysctlbyname("hw.model", model, &n, NULL, 0);
	/* the Mac's name as About This Mac gives it (Apple silicon's device tree) */
	NSString *product = nil;
	io_registry_entry_t pe = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/product");
	if (pe) {
		CFTypeRef v = IORegistryEntryCreateCFProperty(pe, CFSTR("product-name"), kCFAllocatorDefault, 0);
		if (v && CFGetTypeID(v) == CFDataGetTypeID()) {
			NSData *d = (__bridge NSData *)v;
			product = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
			product = [product stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"\0 "]];
		}
		if (v)
			CFRelease(v);
		IOObjectRelease(pe);
	}
	int cores = 0, pc = 0, ec = 0;
	uint64_t mem = 0;
	n = sizeof cores;
	sysctlbyname("hw.physicalcpu", &cores, &n, NULL, 0);
	n = sizeof pc;
	sysctlbyname("hw.perflevel0.physicalcpu", &pc, &n, NULL, 0);
	n = sizeof ec;
	sysctlbyname("hw.perflevel1.physicalcpu", &ec, &n, NULL, 0);
	n = sizeof mem;
	sysctlbyname("hw.memsize", &mem, &n, NULL, 0);
	NSMutableString *h = [NSMutableString string];
	if (product.length)
		[h appendFormat:@"%@, %s\n", product, model];
	else
		[h appendFormat:@"%s\n", model];
	[h appendFormat:@"%s, %d cores", chip, cores];
	if (pc && ec)
		[h appendFormat:@" (%d performance, %d efficiency)", pc, ec];
	[h appendFormat:@", %llu GB\n", (unsigned long long)(mem >> 30)];
	NSString *os = [NSProcessInfo.processInfo.operatingSystemVersionString
	    stringByReplacingOccurrencesOfString:@"Version " withString:@"macOS "];
	os = [os stringByReplacingOccurrencesOfString:@"(Build " withString:@"("];
	TISInputSourceRef kb = TISCopyCurrentKeyboardLayoutInputSource();
	NSString *kbn = kb ? (__bridge NSString *)TISGetInputSourceProperty(kb, kTISPropertyLocalizedName) : nil;
	[h appendFormat:@"%@%@%@\n", os, kbn ? @", " : @"", kbn ? [kbn stringByAppendingString:@" keyboard"] : @""];
	if (kb)
		CFRelease(kb);
	[h appendFormat:@"%s\n", gpu_text()];
	[h appendString:@"Displays: "];
	bool first = true;
	for (NSScreen *sc in NSScreen.screens) {
		[h appendFormat:@"%@%@ %.0f×%.0f points at %.0f×, %ld Hz", first ? @"" : @"; ", sc.localizedName,
				sc.frame.size.width, sc.frame.size.height, sc.backingScaleFactor,
				(long)sc.maximumFramesPerSecond];
		first = false;
	}
	return h;
}

/* Help > Report a Problem: this build's details on the clipboard, then the
   website's contact form to paste them into (a GitHub issue needs an
   account) */
- (void)reportProblem:(id)sender
{
	NSString *text = [NSString stringWithUTF8String:display_report_text("RoMac", host_details().UTF8String)];
	[NSPasteboard.generalPasteboard clearContents];
	[NSPasteboard.generalPasteboard setString:text forType:NSPasteboardTypeString];
	NSAlert *a = [[NSAlert alloc] init];
	a.messageText = @"Report a Problem";
	a.informativeText = @"This RoMac's details are now on the clipboard. The contact form opens in your browser: "
			    @"paste them into your message (\u2318V), and say what you did and what happened.";
	[a addButtonWithTitle:@"Open the Contact Form"];
	[a addButtonWithTitle:@"Cancel"];
	if ([a runModal] == NSAlertFirstButtonReturn)
		[NSWorkspace.sharedWorkspace
		    openURL:[NSURL URLWithString:[NSString stringWithUTF8String:display_report_url()]]];
}

- (void)showLog:(id)sender
{
	NSURL *log = [NSFileManager.defaultManager.homeDirectoryForCurrentUser
	    URLByAppendingPathComponent:@"Library/Logs/RoMac.log"];
	if ([NSFileManager.defaultManager fileExistsAtPath:log.path])
		[NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ log ]];
	else
		[NSWorkspace.sharedWorkspace openURL:log.URLByDeletingLastPathComponent];
}

/* Help > Extended Logging: on, for the next start only (the launcher turns
   it off as it uses it); offers to restart RISC OS now */
/* Help > Extended Logging: ticked while it's on now or set for the next
   start. Ticking sets it for the next start and offers a restart; unticking
   clears it and, if it's on now, offers a restart without it */
- (void)toggleExtendedLogging:(NSMenuItem *)sender
{
	NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
	bool now = rw_getenv("RUNWAY_EXTENDED_LOG") != NULL;
	bool on = sender.state != NSControlStateValueOn;
	if (on)
		[d setBool:YES forKey:@"ExtendedLoggingNextStart"];
	else
		[d removeObjectForKey:@"ExtendedLoggingNextStart"];
	[d synchronize];
	sender.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	rw_log("extended logging %s for the next start", on ? "on" : "off");
	if (!on && !now)
		return;
	NSAlert *a = [NSAlert new];
	if (on) {
		a.messageText = @"Extended logging is on for the next start";
		a.informativeText = @"RISC OS logs every system call it makes, with times, for one start, then logging goes "
				    @"back to normal. The log gets large and RISC OS runs a little slower meanwhile. Restart "
				    @"RISC OS now to start it? Anything not saved in RISC OS is lost.";
	} else {
		a.messageText = @"Extended logging is off from the next start";
		a.informativeText = @"It stays on until RISC OS restarts. Restart RISC OS now without it? Anything not "
				    @"saved in RISC OS is lost.";
	}
	[a addButtonWithTitle:@"Restart Now"];
	[a addButtonWithTitle:@"Later"];
	[a beginSheetModalForWindow:win completionHandler:^(NSModalResponse r) {
		if (r == NSAlertFirstButtonReturn) {
			restart_requested = true;
			[NSApp terminate:nil];
		}
	}];
}

/* About RoMac: a window of its own (the standard panel is too narrow for
   the build's details): the name and version, the credits (display_credits,
   the same text RoWin will show), then this build's details as a problem
   report gives them (display_details, selectable, with Copy) */
- (void)showAbout:(id)sender
{
	static NSWindow *about;
	if (!about) {
		about = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 620, 640)
						    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
						      backing:NSBackingStoreBuffered
							defer:NO];
		about.title = @"About RoMac";
		about.releasedWhenClosed = NO;
	}
	NSView *v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 620, 640)];
	NSImageView *icon = [NSImageView imageViewWithImage:NSApp.applicationIconImage];
	/* 64 points, where the icon has an image of its own at 1x and 2x (64 and
	   128 pixels): at 72 a 1x screen got the 128 shrunk to 72, blurred */
	icon.frame = NSMakeRect(28, 552, 64, 64);
	[v addSubview:icon];
	NSTextField *name = [NSTextField labelWithString:@"RoMac"];
	name.font = [NSFont boldSystemFontOfSize:22];
	name.frame = NSMakeRect(112, 590, 480, 30);
	[v addSubview:name];
	/* what it is, under the name (RoWin's "RISC OS on Windows") */
	NSTextField *what = [NSTextField labelWithString:@"RISC OS on macOS"];
	what.font = [NSFont systemFontOfSize:13];
	what.frame = NSMakeRect(112, 568, 480, 20);
	[v addSubview:what];
	/* the author and the homepage, at the top */
	NSMutableAttributedString *by = [[NSMutableAttributedString alloc]
		initWithString:@"By David Sharp \u00b7 "
		    attributes:@{ NSFontAttributeName : [NSFont systemFontOfSize:13], NSForegroundColorAttributeName : NSColor.labelColor }];
	[by appendAttributedString:[[NSAttributedString alloc]
		initWithString:@"davidsharp.com/romac-rowin"
		    attributes:@{ NSFontAttributeName : [NSFont systemFontOfSize:13],
				  NSLinkAttributeName : [NSURL URLWithString:@"https://davidsharp.com/romac-rowin"] }]];
	NSTextField *author = [NSTextField labelWithAttributedString:by];
	author.selectable = YES;
	author.allowsEditingTextAttributes = YES;	/* (so the link can be clicked) */
	author.frame = NSMakeRect(112, 546, 480, 20);
	[v addSubview:author];
	NSTextField *ver = [NSTextField labelWithString:[NSString stringWithFormat:@"Version %s (%s)",
								       display_version(), display_build_date()]];
	ver.textColor = NSColor.secondaryLabelColor;
	ver.frame = NSMakeRect(112, 524, 480, 20);
	[v addSubview:ver];

	NSMutableAttributedString *t = [NSMutableAttributedString new];
	NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
	ps.paragraphSpacing = 4;
	NSFont *bold = [NSFont boldSystemFontOfSize:NSFont.smallSystemFontSize];
	NSFont *mono = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
	NSFont *small = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
	void (^add)(NSString *, NSFont *, NSColor *) = ^(NSString *str, NSFont *f, NSColor *c) {
		[t appendAttributedString:[[NSAttributedString alloc]
					      initWithString:str
						  attributes:@{
							  NSFontAttributeName : f,
							  NSForegroundColorAttributeName : c,
							  NSParagraphStyleAttributeName : ps
						  }]];
	};
	add(@"Credits\n", bold, NSColor.labelColor);
	add([[NSString stringWithUTF8String:display_credits("RoMac")] stringByAppendingString:@"\n\n"], small,
	    NSColor.secondaryLabelColor);
	/* "Tarmac" in "Powered by Tarmac": a link to its page */
	NSRange pw = [t.string rangeOfString:@"Powered by Tarmac"];
	if (pw.location != NSNotFound)
		[t addAttribute:NSLinkAttributeName value:[NSURL URLWithString:@DISPLAY_TARMAC_URL]
			  range:NSMakeRange(pw.location + 11, 6)];
	add(@"This build\n", bold, NSColor.labelColor);
	/* (UTF-8: %s would read the C string as Mac Roman) */
	add(@(display_details("RoMac", host_details().UTF8String)), mono, NSColor.labelColor);

	NSScrollView *sv = [[NSScrollView alloc] initWithFrame:NSMakeRect(24, 60, 572, 450)];
	sv.hasVerticalScroller = YES;
	sv.autohidesScrollers = YES;
	sv.scrollerStyle = NSScrollerStyleOverlay;
	sv.borderType = NSNoBorder;
	sv.drawsBackground = NO;
	NSTextView *tv = [[AboutText alloc] initWithFrame:NSMakeRect(0, 0, 572, 450)];
	tv.editable = NO;
	tv.selectable = YES;
	tv.drawsBackground = NO;
	tv.textContainer.widthTracksTextView = YES;
	[tv.textStorage setAttributedString:t];
	sv.documentView = tv;
	[v addSubview:sv];

	NSButton *copy = [NSButton buttonWithTitle:@"Copy Build Details" target:self action:@selector(copyDetails:)];
	copy.frame = NSMakeRect(24, 16, 180, 30);
	[v addSubview:copy];
	NSButton *upd = appupdate_about_checkbox();
	upd.frame = NSMakeRect(216, 20, 290, 22);
	[v addSubview:upd];
	NSButton *ok = [NSButton buttonWithTitle:@"OK" target:about action:@selector(performClose:)];
	ok.keyEquivalent = @"\r";
	ok.frame = NSMakeRect(516, 16, 80, 30);
	[v addSubview:ok];
	about.contentView = v;
	[about center];
	[NSApp activateIgnoringOtherApps:YES];
	[about makeKeyAndOrderFront:nil];
}

- (void)copyDetails:(id)sender
{
	NSString *d = [NSString stringWithUTF8String:display_details("RoMac", host_details().UTF8String)];
	[NSPasteboard.generalPasteboard clearContents];
	[NSPasteboard.generalPasteboard setString:d forType:NSPasteboardTypeString];
}

/* the status bar's height: 0 when hidden (the setting, or full screen) */
- (CGFloat)barH
{
	return statusBar && !statusBar.hidden ? 28 : 0;
}

/* Show Status Bar: the window keeps its size; RISC OS's screen gets the
   status bar's room, or gives it back, with a mode to match */
- (void)toggleStatusBar:(NSMenuItem *)item
{
	show_status = !show_status;
	[NSUserDefaults.standardUserDefaults setBool:show_status forKey:@"ShowStatusBar"];
	item.state = show_status ? NSControlStateValueOn : NSControlStateValueOff;
	if (full)
		return;
	statusBar.hidden = !show_status;
	NSRect b = win.contentView.bounds;
	view.frame = NSMakeRect(0, [self barH], b.size.width, b.size.height - [self barH]);
	sized_w = sized_h = 0;
	request_mode((int)b.size.width, (int)(b.size.height - [self barH]));
}

/* Show Network Shares on the Icon Bar: from now on (the disc watcher's next
   look, within a second) and at later starts */
- (void)toggleNetworkShares:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"ShowNetworkShares"];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	media_show_network(on);
}

/* Show Hidden Mac Files, from now on: open Filer windows are read again
   (the integration task tells the Filer IXFS changed) */
static void show_hidden(bool on)
{
	root_show_hidden(on);
	integ_write("refresh", "", 0);
}

/* Show Hidden Mac Files: the setting, and the windows open now */
- (void)toggleHiddenFiles:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"ShowHiddenMacFiles"];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	show_hidden(on);
}

/* Allow Untested RISC OS Updates: the setting the launcher reads at start,
   and the updater's flag file now, so Updates follows straight away */
- (void)toggleUntested:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"AllowUntestedUpdates"];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	const char *d = rw_getenv("RUNWAY_DATA");
	if (d) {
		char p[1100];
		snprintf(p, sizeof p, "%s/updates/allow-untested", d);
		if (on) {
			int fd = open(p, O_WRONLY | O_CREAT, 0644);
			if (fd >= 0)
				close(fd);
		} else
			unlink(p);
	}
}

/* Settings > Exact Instruction Counting: the setting the launcher reads at
   start (thread.c reads it once); a change offers to restart RISC OS now */
- (void)toggleExactCount:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"ExactInstructionCounting"];
	[NSUserDefaults.standardUserDefaults synchronize];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	rw_log("exact instruction counting %s from the next start", on ? "on" : "off");
	if (on == exactcount_on())
		return;
	NSAlert *a = [NSAlert new];
	a.messageText = on ? @"Exact Instruction Counting is on from the next start"
			   : @"Exact Instruction Counting is off from the next start";
	a.informativeText = on ? @"Programs' loops then run slower, with every pass counted: try it if a program "
				 @"behaves differently in RoMac than elsewhere. Restart RISC OS now? Anything not saved "
				 @"in RISC OS is lost."
			       : @"It stays on until RISC OS restarts. Restart RISC OS now without it? Anything not "
				 @"saved in RISC OS is lost.";
	[a addButtonWithTitle:@"Restart Now"];
	[a addButtonWithTitle:@"Later"];
	[a beginSheetModalForWindow:win completionHandler:^(NSModalResponse r) {
		if (r == NSAlertFirstButtonReturn) {
			restart_requested = true;
			[NSApp terminate:nil];
		}
	}];
}

/* Settings > Strict Hardware Mode: the setting the launcher reads at start
   (stricthw.c reads it once); a change offers to restart RISC OS now */
- (void)toggleStrictHardware:(NSMenuItem *)item
{
	bool on = item.state != NSControlStateValueOn;
	[NSUserDefaults.standardUserDefaults setBool:on forKey:@"StrictHardwareMode"];
	[NSUserDefaults.standardUserDefaults synchronize];
	item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
	rw_log("strict hardware mode %s from the next start", on ? "on" : "off");
	if (on == stricthw_on())
		return;
	NSAlert *a = [NSAlert new];
	if (on) {
		a.messageText = @"Strict Hardware Mode is on from the next start";
		a.informativeText = @"For testing your own programs: RISC OS then stops a program where a Raspberry Pi or "
				    @"other ARM board would, at an unaligned load or store, at code run from memory that "
				    @"isn't executable, and runs code a program changed as it was until the program says "
				    @"it changed it. Older programs that work in RoMac may stop. Restart RISC OS now? "
				    @"Anything not saved in RISC OS is lost.";
	} else {
		a.messageText = @"Strict Hardware Mode is off from the next start";
		a.informativeText = @"It stays on until RISC OS restarts. Restart RISC OS now without it? Anything not "
				    @"saved in RISC OS is lost.";
	}
	[a addButtonWithTitle:@"Restart Now"];
	[a addButtonWithTitle:@"Later"];
	[a beginSheetModalForWindow:win completionHandler:^(NSModalResponse r) {
		if (r == NSAlertFirstButtonReturn) {
			restart_requested = true;
			[NSApp terminate:nil];
		}
	}];
}

/* Restart RISC OS runs Runway again (host_restart_self, keeping the
   environment): the window's frame (before full screen, if it is), full
   screen and RISC OS's mode go with it, for the new window */
- (void)saveForRestart
{
	if (!win)
		return;
	NSRect f = full ? pre_frame : win.frame;
	char v[128];
	snprintf(v, sizeof v, "%.0f %.0f %.0f %.0f", f.origin.x, f.origin.y, f.size.width, f.size.height);
	setenv("RUNWAY_WINDOW_FRAME", v, 1);
	rw_log("window: restart keeps frame %s%s, mode %dx%d", v, full ? " (full screen)" : "", full ? pre_w : width, full ? pre_h : height);
	if (full)
		setenv("RUNWAY_WINDOW_FULL", "1", 1);
	int w = full ? pre_w : width, h = full ? pre_h : height;
	if ((full ? pre_e : pix_w < 1 ? 0 : 1) == 0)	/* (RISC OS starts in an ordinary mode: hiresCheck) */
		w /= 2, h /= 2;
	if (w >= 320 && h >= 240) {
		snprintf(v, sizeof v, "%d", w);
		setenv("RISC_OS_ROL_ScreenWidth", v, 1);
		snprintf(v, sizeof v, "%d", h);
		setenv("RISC_OS_ROL_ScreenHeight", v, 1);
	}
}

/* Out of full screen before a restart: RoMac starts again in the same
   process, so macOS doesn't see it end, and would keep the old window's
   desktop (Space) beside the new one's until RoMac quits. Not for long: a
   locked Mac never finishes it */
- (void)leaveFullScreen
{
	if (!(win.styleMask & NSWindowStyleMaskFullScreen))
		return;
	double t0 = now_s();
	[win toggleFullScreen:nil];
	while (full && now_s() - t0 < 3)
		[NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
	rw_log("window: %s full screen before the restart, %.1f s", full ? "still in" : "left", now_s() - t0);
}

- (void)applicationWillTerminate:(NSNotification *)n
{
	appupdate_at_quit();	/* a new version downloaded: in place before a restart starts it */
	risc3d_stop();	/* (this ends in _exit or an exec: no atexit handlers) */
	if (restart_requested) {
		[self saveForRestart];
		[self leaveFullScreen];
		restart_now();
	}
	rw_log("quitting cleanly: %s", quit_reason ? quit_reason : quit_reason_from_event());
	fflush(NULL);
	/* a Tarmac built with TARMAC_COMPILE_PROFILE writes its counts
	   (TARMAC_THUMB_COUNTS) from a static destructor: run them */
	if (getenv("TARMAC_FLAT_FAULTS") || getenv("TARMAC_COMPILE_PROFILE") || getenv("TARMAC_EXIT_PROFILE")) {
		extern void threads_destroy_for_profile(double secs);
		threads_destroy_for_profile(3);
	}
	if (getenv("TARMAC_THUMB_COUNTS") || getenv("TARMAC_FLAT_FAULTS") || getenv("TARMAC_COMPILE_PROFILE"))
		exit(0);
	_exit(0);
}

@end

/* ---- set-up ---- */

static AppDelegate *delegate;

int macwin_prepare(const char *engine)
{
	engine_name = engine;
	const char *e;
	if ((e = getenv("RISC_OS_ROL_ScreenWidth")))
		req_w = atoi(e);
	if ((e = getenv("RISC_OS_ROL_ScreenHeight")))
		req_h = atoi(e);
	if (req_w < 320) req_w = 1024;
	if (req_h < 240) req_h = 768;
	char v[32];
	snprintf(v, sizeof v, "%d", req_w);
	setenv("RISC_OS_ROL_ScreenWidth", v, 1);
	snprintf(v, sizeof v, "%d", req_h);
	setenv("RISC_OS_ROL_ScreenHeight", v, 1);

	/* datagrams keep each message whole, as the protocol's sequenced
	   packets do, and carry descriptors */
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) {
		perror("runway: socketpair");
		return -1;
	}
	int big = 256 << 10;
	for (int i = 0; i < 2; i++) {
		setsockopt(sv[i], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
		setsockopt(sv[i], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
		int one = 1;
		setsockopt(sv[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
	sock = fcntl(sv[0], F_DUPFD_CLOEXEC, 950);
	close(sv[0]);
	int guest = fcntl(sv[1], F_DUPFD, 31);
	close(sv[1]);
	snprintf(v, sizeof v, "%d", guest);
	setenv("RISC_OS_SocketKVM_Socket", v, 1);
	pixels = mmap(NULL, SCREEN_MAX, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	return 0;
}

/* RISC OS's own Restart (its shutdown window; status 100 from HAL_Reset):
   as Restart RISC OS in the RoMac menu, without asking, as RISC OS asked */
extern void (*host_restart_hook)(void);	/* mac/host.c */
static void restart_from_riscos(void)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		quit_reason = "RISC OS restarted itself";
		restart_requested = true;
		[NSApp terminate:nil];
	});
}

void macwin_run(void)
{
	host_restart_hook = restart_from_riscos;
	pthread_t th;
	pthread_create(&th, NULL, reader, NULL);
	@autoreleasepool {
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
		/* not run from an app with an icon (a build's runway on its own):
		   RoMac's icon from the app's Resources, for the Dock and About */
		const char *res = getenv("ROMAC_RESOURCES");
		if (![NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleIconFile"] && res) {
			NSImage *i = [[NSImage alloc] initWithContentsOfFile:
				[NSString stringWithFormat:@"%s/RoMac.icns", res]];
			if (i)
				NSApp.applicationIconImage = i;
		}
		/* One window, so no window tabs: this also stops macOS adding Show Tab Bar and
		   Show All Tabs to the View menu. */
		NSWindow.allowsAutomaticWindowTabbing = NO;
		NSMenu *bar = [NSMenu new], *appMenu = [NSMenu new];
		NSMenuItem *appItem = [NSMenuItem new];
		[bar addItem:appItem];
		[appMenu addItemWithTitle:@"About RoMac" action:@selector(showAbout:) keyEquivalent:@""];
		[appMenu addItem:[NSMenuItem separatorItem]];
		NSMenuItem *rs = [appMenu addItemWithTitle:@"Restart RISC OS\u2026" action:@selector(restartRISCOS:) keyEquivalent:@"r"];
		rs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
		rs.toolTip = @"Start RISC OS again from the beginning, as after a reset, without quitting RoMac.";
		[appMenu addItem:[NSMenuItem separatorItem]];
		[appMenu addItemWithTitle:@"Quit RoMac" action:@selector(quitFromMenu:) keyEquivalent:@"q"];
		appItem.submenu = appMenu;
		NSMenuItem *viewItem = [NSMenuItem new];
		NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
		NSMenuItem *fs = [viewMenu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
		fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
		/* and Command-Return, which any keyboard has (no Fn or globe key) */
		NSMenuItem *fs2 = [viewMenu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"\r"];
		fs2.keyEquivalentModifierMask = NSEventModifierFlagCommand;
		fs2.alternate = NO;
		fs2.hidden = YES;
		fs2.allowsKeyEquivalentWhenHidden = YES;
		[viewMenu addItem:[NSMenuItem separatorItem]];
		NSMenuItem *ss = [viewMenu addItemWithTitle:@"Save Screenshot" action:@selector(saveScreenshot:) keyEquivalent:@"s"];
		ss.toolTip = @"Save RISC OS's screen, a game's 3D picture and all, as a PNG in HardDisc4.Screenshots. A game keeps the mouse.";
		viewItem.submenu = viewMenu;
		/* Settings: every setting RoMac has, in one place */
		NSMenuItem *setItem = [NSMenuItem new];
		NSMenu *setMenu = [[NSMenu alloc] initWithTitle:@"Settings"];
		/* on unless turned off: most mice have a wheel that clicks, a
		   middle button */
		[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"RISCOSButtonOrder" : @YES }];
		riscos_buttons = [NSUserDefaults.standardUserDefaults boolForKey:@"RISCOSButtonOrder"];
		NSMenuItem *bo = [setMenu addItemWithTitle:@"RISC OS Mouse Button Order"
						     action:@selector(toggleButtonOrder:)
					      keyEquivalent:@""];
		bo.toolTip = @"For a mouse: middle button (a wheel's click) Menu and right button Adjust, as on RISC "
			     @"OS. The trackpad's secondary click stays Menu. Off, for a mouse with no middle button: "
			     @"right button Menu and middle Adjust.";
		bo.state = riscos_buttons ? NSControlStateValueOn : NSControlStateValueOff;
		[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"ConfirmQuit" : @YES }];
		confirm_item = [setMenu addItemWithTitle:@"Confirm Before Quitting"
						  action:@selector(toggleConfirmQuit:)
					   keyEquivalent:@""];
		confirm_item.toolTip = @"Closing the window, Quit RoMac and the Dock's Quit ask first, since RISC OS "
				       @"stops at once and its programs' unsaved work is lost.";
		confirm_item.state = [NSUserDefaults.standardUserDefaults boolForKey:@"ConfirmQuit"]
					     ? NSControlStateValueOn : NSControlStateValueOff;
		[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"HighResolution" : @YES }];	/* (David, 27 December) */
		NSMenuItem *hr = [setMenu addItemWithTitle:@"High Resolution (Retina)" action:@selector(toggleHires:) keyEquivalent:@""];
		hr.toolTip = @"On a Retina screen, RISC OS draws with every one of its pixels: text, lines and windows are "
			     @"the same size and sharper. Icons and pictures made for ordinary modes look as they did. "
			     @"There are four times as many pixels to draw, so it's slower.";
		const char *he = rw_getenv("RUNWAY_HIRES");	/* (for tests: the setting is the usual RoMac's too) */
		hires_on = he ? atoi(he) != 0 : [NSUserDefaults.standardUserDefaults boolForKey:@"HighResolution"];
		hr.state = hires_on ? NSControlStateValueOn : NSControlStateValueOff;
		NSMenuItem *sb = [setMenu addItemWithTitle:@"Show Status Bar" action:@selector(toggleStatusBar:) keyEquivalent:@""];
		sb.toolTip = @"The bar under RISC OS's screen: speed, load and the scale the screen is drawn at.";
		[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"ShowStatusBar" : @YES, @"ShowNetworkShares" : @YES }];
		sb.state = [NSUserDefaults.standardUserDefaults boolForKey:@"ShowStatusBar"] ? NSControlStateValueOn
											    : NSControlStateValueOff;
		/* Drives on the Icon Bar: a tick for each disc (filled in as it
		   opens, DiscMenu), then the settings for them all */
		NSMenuItem *dm = [setMenu addItemWithTitle:@"Drives on the Icon Bar" action:nil keyEquivalent:@""];
		NSMenu *discMenu = [[NSMenu alloc] initWithTitle:@"Drives on the Icon Bar"];
		static DiscMenu *disc_menu;
		disc_menu = [DiscMenu new];
		discMenu.delegate = disc_menu;
		[discMenu addItem:[NSMenuItem separatorItem]];
		NSMenuItem *ns = [discMenu addItemWithTitle:@"Show Network Shares"
						     action:@selector(toggleNetworkShares:)
					      keyEquivalent:@""];
		ns.toolTip = @"The Mac's network shares (from a NAS or another computer) get an icon on RISC OS's icon "
			     @"bar, as its discs do. Off, only discs, cards and disc images do.";
		ns.state = [NSUserDefaults.standardUserDefaults boolForKey:@"ShowNetworkShares"] ? NSControlStateValueOn
											       : NSControlStateValueOff;
		NSMenuItem *hn = [discMenu addItemWithTitle:@"Hide New Drives" action:@selector(toggleHideNew:) keyEquivalent:@""];
		hn.target = disc_menu;
		hn.toolTip = @"A drive RoMac hasn't seen before starts hidden: tick it here to give it an icon.";
		dm.submenu = discMenu;
		NSMenuItem *hf = [setMenu addItemWithTitle:@"Show Hidden Mac Files"
						     action:@selector(toggleHiddenFiles:)
					      keyEquivalent:@""];
		hf.toolTip = @"Off, Filer windows of the Mac's folders leave out what the Finder hides: names starting "
			     @"with a dot (shown with a / in RISC OS) and folders such as Library. HardDisc4 always "
			     @"shows everything. Open Filer windows update straight away.";
		hf.state = [NSUserDefaults.standardUserDefaults boolForKey:@"ShowHiddenMacFiles"] ? NSControlStateValueOn
											       : NSControlStateValueOff;
		NSMenuItem *ut = [setMenu addItemWithTitle:@"Allow Untested RISC OS Updates"
						     action:@selector(toggleUntested:)
					      keyEquivalent:@""];
		ut.toolTip = @"Configure's Updates normally offers only the RISC OS on Linux releases RoMac has been "
			     @"tested with. On, it offers the newest, as on Linux: for testers.";
		ut.state = [NSUserDefaults.standardUserDefaults boolForKey:@"AllowUntestedUpdates"] ? NSControlStateValueOn
												 : NSControlStateValueOff;
		NSMenuItem *st = [setMenu addItemWithTitle:@"Strict Hardware Mode"
						     action:@selector(toggleStrictHardware:)
					      keyEquivalent:@""];
		st.toolTip = @"For testing your own programs: RISC OS stops a program where a Raspberry Pi or other ARM "
			     @"board would (unaligned loads and stores, code run from memory that isn't executable, "
			     @"changed code run before the program says so). Off, RoMac is forgiving and runs older "
			     @"programs a Pi can't. Takes effect when RISC OS restarts; the title bar says when it's on.";
		st.state = [NSUserDefaults.standardUserDefaults boolForKey:@"StrictHardwareMode"] ? NSControlStateValueOn
												  : NSControlStateValueOff;
		NSMenuItem *ec = [setMenu addItemWithTitle:@"Exact Instruction Counting"
						     action:@selector(toggleExactCount:)
					      keyEquivalent:@""];
		ec.toolTip = @"Slower. RISC OS counts every pass of a program's loops, for the rare program that "
			     @"needs it. Off, loops run faster. Takes effect when RISC OS restarts.";
		ec.state = [NSUserDefaults.standardUserDefaults boolForKey:@"ExactInstructionCounting"] ? NSControlStateValueOn
													: NSControlStateValueOff;
		appupdate_menus(appMenu, 1, setMenu);	/* (after About) */
		setItem.submenu = setMenu;
		NSMenuItem *helpItem = [NSMenuItem new];
		NSMenu *helpMenu = [[NSMenu alloc] initWithTitle:@"Help"];
		NSMenuItem *rp = [helpMenu addItemWithTitle:@"Report a Problem\u2026"
						     action:@selector(reportProblem:)
					      keyEquivalent:@""];
		rp.toolTip = @"Start a new issue on GitHub, with this build's details filled in. Attach "
			     @"~/Library/Logs/RoMac.log (Show RoMac's Log).";
		[helpMenu addItemWithTitle:@"Show RoMac's Log" action:@selector(showLog:) keyEquivalent:@""];
		NSMenuItem *xl = [helpMenu addItemWithTitle:@"Extended Logging"
						     action:@selector(toggleExtendedLogging:)
					      keyEquivalent:@""];
		xl.toolTip = @"For investigating a problem: the next start of RISC OS logs every system call it makes, "
			     @"with times, then logging goes back to normal. The title bar says when it's on; untick to turn it off.";
		xl.state = rw_getenv("RUNWAY_EXTENDED_LOG") ||
				   [NSUserDefaults.standardUserDefaults boolForKey:@"ExtendedLoggingNextStart"]
				   ? NSControlStateValueOn
				   : NSControlStateValueOff;
		helpItem.submenu = helpMenu;
		[bar addItem:viewItem];
		[bar addItem:setItem];
		[bar addItem:helpItem];
		NSApp.helpMenu = helpMenu;
		NSApp.mainMenu = bar;
		/* no App Nap: RISC OS's 100 Hz ticker must keep time, window
		   visible or not */
		static id activity;
		activity = [[NSProcessInfo processInfo]
		    beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
				      reason:@"RISC OS is running"];
		(void)activity;
		delegate = [AppDelegate new];
		NSApp.delegate = delegate;
		watch_stop_signals();
		rw_log("RoMac %s (commit %s) starting, Tarmac %s", display_version(), display_commit(), display_tarmac());
		/* RISC3D's player and the libraries PackMan installed in HardDisc4 */
		for (const char *l = display_libraries(), *e; *l; l = e + 1) {
			if (!(e = strchr(l, '\n')))
				break;
			rw_log("%.*s", (int)(e - l), l);
		}
		rw_log("%s", gpu_text());
		[NSApp run];
	}
	exit(0);
}
