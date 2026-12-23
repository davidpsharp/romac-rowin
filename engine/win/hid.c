/*
 * hid.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway on Windows: the PC's USB game controllers, from Windows's HID API,
 * as USB devices in Linux's usbfs (usbfs.c), for RISC OS on Linux's
 * USBDriver and RISC OS's own USB joystick drivers, as mac/hid.c does on
 * the Mac.
 *
 * Windows doesn't give a device's report descriptor, only what its parser
 * made of it. So each pad is given to RISC OS as a plain HID game pad of
 * its own shape: its axes (Generic Desktop X to Wheel, in usage order) as
 * a byte each from 0 to 255 (as most USB pads give them; USBJoystick read
 * 16-bit axes from an Xbox pad as still), its hat (0-7, 8 centred) and its buttons
 * (1 to 32). Windows's parser reads each of the pad's reports
 * (HidP_GetUsageValue, HidP_GetUsages) and RoWin sends the same state in
 * that shape. The vendor, product and strings are the pad's own. No output
 * reports yet (no rumble).
 *
 * USB pads only, as RISC OS on Linux gives RISC OS (a USB HID device's
 * path is "\\?\hid#vid_..."; Bluetooth's are by service GUID), Xbox pads
 * (XInput: "&ig_" in the path) included: they're the PC's usual pad, and
 * one works end to end. RUNWAY_HID_ALL=1 lets others through, for trying
 * them.
 *
 * Xbox pads are read through XInput instead: Windows's HID view of one
 * has both triggers on one axis (so a game can't tell them apart) and a
 * D-pad that came out wrong. RISC OS gets them in DirectInput's usual
 * shape, which games' mappings for an unknown pad expect: X Y the left
 * stick, Rx Ry the right, Z Rz the triggers, the D-pad as a hat, and
 * buttons A B X Y LB RB LT RT Back Start LS RS (1 to 12). The XInput slot
 * is the first connected one no other pad here has.
 *
 * Pads are found when RoWin starts and every two seconds after, so one
 * plugged in later appears and one unplugged goes.
 *
 * On, as in RoMac; RUNWAY_HID=0 turns pads off for a run (RUNWAY_HID_FAKE=1
 * adds a made-up one, hid_fake.c).
 */
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runway.h"
#include "usbfs.h"

#define NDEV 8
#define NAX 9			/* Generic Desktop X (0x30) to Wheel (0x38) */
#define NBUT 32
#define NREJ 64

struct axis { USAGE usage; LONG lmin, lmax; USHORT bits; };

struct pad {
	bool used;
	volatile LONG stop;
	wchar_t path[512];
	HANDLE h;
	PHIDP_PREPARSED_DATA pp;
	HIDP_CAPS caps;
	int usb;			/* usbfs's number */
	struct axis ax[NAX];
	int nax;
	bool hat;
	LONG hmin, hmax;
	int nbut;
	int replen;			/* our report: a byte an axis, the hat's byte, the buttons' */
	uint8_t state[2 * NAX + 1 + NBUT / 8];
	CRITICAL_SECTION cs;
	pthread_t reader;
	bool xin;			/* an Xbox pad, read through XInput */
	int slot;			/* its XInput slot */
};

/* XInput, from Windows's DLL (xinput1_4 on Windows 8 on, 9_1_0 before) */
typedef struct {
	WORD wButtons;
	BYTE bLeftTrigger, bRightTrigger;
	SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
} xi_pad;
typedef struct {
	DWORD dwPacketNumber;
	xi_pad Gamepad;
} xi_state;
static DWORD (WINAPI *xi_get)(DWORD, xi_state *);

static bool xinput(void)
{
	static bool tried;
	if (!tried) {
		tried = true;
		HMODULE m = LoadLibraryW(L"xinput1_4.dll");
		if (!m)
			m = LoadLibraryW(L"xinput9_1_0.dll");
		if (m)
			xi_get = (DWORD (WINAPI *)(DWORD, xi_state *))(void *)GetProcAddress(m, "XInputGetState");
		if (!xi_get)
			rw_log("hid: no XInput: Xbox pads are read as Windows's HID gives them");
	}
	return xi_get != NULL;
}

static struct pad pads[NDEV];
static wchar_t rejected[NREJ][512];
static int nrej;
static bool logging, all;

/* our descriptor for the pad's shape */
static int describe(const struct pad *p, uint8_t *d)
{
	int n = 0;
#define B(...) do { const uint8_t b_[] = { __VA_ARGS__ }; memcpy(d + n, b_, sizeof b_); n += (int)sizeof b_; } while (0)
	B(0x05, 0x01, 0x09, (uint8_t)(p->caps.Usage == 4 ? 4 : 5), 0xA1, 0x01);	/* Generic Desktop, Joystick or Game Pad */
	if (p->nax) {
		for (int i = 0; i < p->nax; i++)
			B(0x09, (uint8_t)p->ax[i].usage);
		B(0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, (uint8_t)p->nax, 0x81, 0x02);
	}
	if (p->hat)	/* 0-7 round from up, 8 centred (null); four bits and four spare */
		B(0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14, 0x75, 0x04, 0x95, 0x01, 0x81,
		  0x42, 0x65, 0x00, 0x75, 0x04, 0x95, 0x01, 0x81, 0x03);
	if (p->nbut) {
		B(0x05, 0x09, 0x19, 0x01, 0x29, (uint8_t)p->nbut, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, (uint8_t)p->nbut, 0x81,
		  0x02);
		if (p->nbut % 8)
			B(0x75, (uint8_t)(8 - p->nbut % 8), 0x95, 0x01, 0x81, 0x03);
	}
	B(0xC0);
#undef B
	return n;
}

/* the pad's shape, from Windows's parse of its descriptor; false if it
   has nothing a game would read */
static bool shape(struct pad *p)
{
	USHORT n = p->caps.NumberInputValueCaps;
	HIDP_VALUE_CAPS *vc = calloc(n ? n : 1, sizeof *vc);
	if (n && HidP_GetValueCaps(HidP_Input, vc, &n, p->pp) != HIDP_STATUS_SUCCESS)
		n = 0;
	bool have[NAX] = { 0 };
	struct axis found[NAX];
	for (USHORT i = 0; i < n; i++) {
		if (vc[i].UsagePage != 1)
			continue;
		USAGE lo = vc[i].IsRange ? vc[i].Range.UsageMin : vc[i].NotRange.Usage;
		USAGE hi = vc[i].IsRange ? vc[i].Range.UsageMax : lo;
		for (USAGE u = lo; u <= hi && u >= lo; u++) {
			LONG lmin = vc[i].LogicalMin, lmax = vc[i].LogicalMax;
			if (lmax <= lmin && vc[i].BitSize < 32) {	/* (no range given: the bits' own) */
				lmin = 0;
				lmax = (LONG)((1u << vc[i].BitSize) - 1);
			}
			if (u >= 0x30 && u <= 0x38 && !have[u - 0x30]) {
				have[u - 0x30] = true;
				found[u - 0x30] = (struct axis){ u, lmin, lmax, vc[i].BitSize };
			} else if (u == 0x39 && !p->hat) {
				p->hat = true;
				p->hmin = lmin;
				p->hmax = lmax;
			}
		}
	}
	free(vc);
	p->nax = 0;
	for (int u = 0; u < NAX; u++)
		if (have[u])
			p->ax[p->nax++] = found[u];
	n = p->caps.NumberInputButtonCaps;
	HIDP_BUTTON_CAPS *bc = calloc(n ? n : 1, sizeof *bc);
	if (n && HidP_GetButtonCaps(HidP_Input, bc, &n, p->pp) != HIDP_STATUS_SUCCESS)
		n = 0;
	p->nbut = 0;
	for (USHORT i = 0; i < n; i++)
		if (bc[i].UsagePage == 9) {
			int top = bc[i].IsRange ? bc[i].Range.UsageMax : bc[i].NotRange.Usage;
			if (top > p->nbut)
				p->nbut = top > NBUT ? NBUT : top;
		}
	free(bc);
	p->replen = p->nax + (p->hat ? 1 : 0) + (p->nbut + 7) / 8;
	memset(p->state, 0, sizeof p->state);
	for (int i = 0; i < p->nax; i++)
		p->state[i] = 0x80;	/* (centred until the first report) */
	if (p->hat)
		p->state[p->nax] = 8;
	return p->nax || p->hat || p->nbut;
}

/* an Xbox pad's shape (above) */
static void xin_shape(struct pad *p)
{
	p->nax = 6;
	for (int i = 0; i < 6; i++)
		p->ax[i] = (struct axis){ (USAGE)(0x30 + i), 0, 255, 8 };
	p->hat = true;
	p->nbut = 12;
	p->replen = 6 + 1 + 2;
	memset(p->state, 0, sizeof p->state);
	p->state[0] = p->state[1] = p->state[3] = p->state[4] = 0x80;	/* sticks centred, triggers (Z, Rz) up */
	p->state[6] = 8;
}

/* XInput's state into ours: sticks from -32768..32767 to a byte (Y down,
   as HID has it), triggers as they are, the D-pad as a hat */
static void xin_take(struct pad *p, const xi_pad *g)
{
	static const signed char hat[16] = { 8, 0, 4, 8, 6, 7, 5, 6, 2, 1, 3, 2, 8, 0, 4, 8 };	/* by up 1 down 2 left 4 right 8 */
	static const WORD bit[12] = { 0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0, 0, 0x0020, 0x0010, 0x0040, 0x0080 };
	uint8_t s[9];
	s[0] = (uint8_t)((g->sThumbLX + 32768) >> 8);
	s[1] = (uint8_t)(255 - ((g->sThumbLY + 32768) >> 8));
	s[2] = g->bLeftTrigger;
	s[3] = (uint8_t)((g->sThumbRX + 32768) >> 8);
	s[4] = (uint8_t)(255 - ((g->sThumbRY + 32768) >> 8));
	s[5] = g->bRightTrigger;
	s[6] = (uint8_t)hat[g->wButtons & 15];
	unsigned b = 0;
	for (int i = 0; i < 12; i++)
		if (bit[i] ? (g->wButtons & bit[i]) != 0 : (i == 6 ? g->bLeftTrigger : g->bRightTrigger) > 30)
			b |= 1u << i;
	s[7] = (uint8_t)b;
	s[8] = (uint8_t)(b >> 8);
	EnterCriticalSection(&p->cs);
	memcpy(p->state, s, sizeof s);
	LeaveCriticalSection(&p->cs);
	usbfs_input(p->usb, s, (int)sizeof s);
}

/* an Xbox pad: polled through XInput every 4 ms, sent when it changes */
static void *xin_reader(void *arg)
{
	struct pad *p = arg;
	DWORD last = ~0u;
	int seen = 0;
	while (!p->stop) {
		xi_state st;
		if (xi_get((DWORD)p->slot, &st) == 0 && st.dwPacketNumber != last) {
			last = st.dwPacketNumber;
			if (logging && seen++ < 4)
				rw_log("hid: XInput slot %d: buttons %04x, triggers %u %u", p->slot, st.Gamepad.wButtons,
				       st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger);
			xin_take(p, &st.Gamepad);
		}
		Sleep(4);
	}
	return NULL;
}

/* one of the pad's reports into our state */
static void take(struct pad *p, uint8_t *r, ULONG len)
{
	EnterCriticalSection(&p->cs);
	for (int i = 0; i < p->nax; i++) {
		ULONG raw;
		if (HidP_GetUsageValue(HidP_Input, 1, 0, p->ax[i].usage, &raw, p->pp, (PCHAR)r, len) != HIDP_STATUS_SUCCESS)
			continue;	/* (not in this report: as it was) */
		const struct axis *a = &p->ax[i];
		long long v = raw;
		if (a->lmin < 0 && a->bits && a->bits < 32 && (raw >> (a->bits - 1)) & 1)
			v -= 1LL << a->bits;	/* (signed) */
		long long span = (long long)a->lmax - a->lmin;
		long long o = span > 0 ? ((v - a->lmin) * 255 + span / 2) / span : 128;
		o = o < 0 ? 0 : o > 255 ? 255 : o;
		p->state[i] = (uint8_t)o;
	}
	if (p->hat) {
		ULONG raw;
		if (HidP_GetUsageValue(HidP_Input, 1, 0, 0x39, &raw, p->pp, (PCHAR)r, len) == HIDP_STATUS_SUCCESS) {
			long v = (long)raw - p->hmin, range = p->hmax - p->hmin + 1;
			int h = 8;
			if (v >= 0 && v < range)
				h = range == 4 ? (int)v * 2 : range == 8 ? (int)v : (int)(v * 8 / range);
			p->state[p->nax] = (uint8_t)h;
		}
	}
	if (p->nbut) {
		USAGE u[128];
		ULONG n = 128;
		if (HidP_GetUsages(HidP_Input, 9, 0, u, &n, p->pp, (PCHAR)r, len) == HIDP_STATUS_SUCCESS) {
			uint8_t *b = p->state + p->nax + (p->hat ? 1 : 0);
			memset(b, 0, (size_t)(p->nbut + 7) / 8);
			for (ULONG i = 0; i < n; i++)
				if (u[i] >= 1 && u[i] <= p->nbut)
					b[(u[i] - 1) / 8] |= (uint8_t)(1 << ((u[i] - 1) % 8));
		}
	}
	uint8_t out[sizeof p->state];
	memcpy(out, p->state, (size_t)p->replen);
	LeaveCriticalSection(&p->cs);
	usbfs_input(p->usb, out, p->replen);
}

static void *reader(void *arg)
{
	struct pad *p = arg;
	ULONG len = p->caps.InputReportByteLength;
	uint8_t *r = malloc(len ? len : 1);
	OVERLAPPED ov = { 0 };
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	int seen = 0;
	while (!p->stop) {
		DWORD got = 0;
		ResetEvent(ov.hEvent);
		if (!ReadFile(p->h, r, len, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
			break;	/* (unplugged) */
		while (!p->stop && WaitForSingleObject(ov.hEvent, 250) == WAIT_TIMEOUT)
			;
		if (p->stop) {
			CancelIo(p->h);
			GetOverlappedResult(p->h, &ov, &got, TRUE);
			break;
		}
		if (!GetOverlappedResult(p->h, &ov, &got, FALSE))
			break;
		if (logging && seen++ < 4)
			rw_log("hid: report %u (%lu bytes) from Windows", r[0], got);
		take(p, r, got);
	}
	CloseHandle(ov.hEvent);
	free(r);
	return NULL;
}

/* usbfs's requests: the input report is our current state; output and
   feature reports aren't given (none in our descriptor) */
static int get_report(void *h, int type, int id, uint8_t *buf, int len)
{
	struct pad *p = h;
	if (type != 1 || len < p->replen)
		return -EPIPE;
	EnterCriticalSection(&p->cs);
	memcpy(buf, p->state, (size_t)p->replen);
	LeaveCriticalSection(&p->cs);
	return p->replen;
}

static int set_report(void *h, int type, int id, const uint8_t *buf, int len)
{
	return -EPIPE;
}

static const struct usbfs_ops ops = { get_report, set_report };

static void u8(const wchar_t *w, char *out, size_t n)
{
	if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL))
		out[0] = 0;
}

static bool is_rejected(const wchar_t *path)
{
	for (int i = 0; i < nrej; i++)
		if (!wcscmp(rejected[i], path))
			return true;
	return false;
}

static void reject(const wchar_t *path)
{
	if (nrej < NREJ)
		wcsncpy(rejected[nrej++], path, 511);
}

static void drop(struct pad *p, const char *why)
{
	InterlockedExchange(&p->stop, 1);
	pthread_join(p->reader, NULL);
	usbfs_remove(p->usb);
	HidD_FreePreparsedData(p->pp);
	CloseHandle(p->h);
	DeleteCriticalSection(&p->cs);
	rw_log("hid: a pad %s", why);
	p->used = false;
}

/* a HID device Windows has: given to RISC OS if it's a USB game controller */
static void consider(const wchar_t *path)
{
	for (int i = 0; i < NDEV; i++)
		if (pads[i].used && !_wcsicmp(pads[i].path, path))
			return;
	if (is_rejected(path))
		return;
	wchar_t lower[512];
	wcsncpy(lower, path, 511);
	lower[511] = 0;
	_wcslwr(lower);
	bool usb = wcsstr(lower, L"hid#vid_") != NULL, xbox = wcsstr(lower, L"&ig_") != NULL;
	/* (just the parse first: keyboards and mice can't be opened to read) */
	HANDLE q = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (q == INVALID_HANDLE_VALUE) {
		reject(path);
		return;
	}
	PHIDP_PREPARSED_DATA pp = NULL;
	HIDP_CAPS caps;
	bool pad = HidD_GetPreparsedData(q, &pp) && HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 1 &&
		   (caps.Usage == 4 || caps.Usage == 5 || caps.Usage == 8);
	if (pp)
		HidD_FreePreparsedData(pp);
	if (!pad) {
		CloseHandle(q);
		reject(path);
		return;
	}
	wchar_t wname[128] = L"";
	char name[64];
	HidD_GetProductString(q, wname, sizeof wname);
	u8(wname, name, sizeof name);
	CloseHandle(q);
	if (!usb && !all) {
		rw_log("hid: %s (not USB) left out: only USB pads are given to RISC OS", name[0] ? name : "a game controller");
		reject(path);
		return;
	}
	int i;
	for (i = 0; i < NDEV && pads[i].used; i++)
		;
	if (i == NDEV)
		return;
	struct pad *p = &pads[i];
	memset(p, 0, sizeof *p);
	wcsncpy(p->path, path, 511);
	p->h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			   FILE_FLAG_OVERLAPPED, NULL);
	if (p->h == INVALID_HANDLE_VALUE)
		p->h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
				   FILE_FLAG_OVERLAPPED, NULL);
	if (p->h == INVALID_HANDLE_VALUE) {
		rw_log("hid: %s can't be read (%lu)", name, GetLastError());
		reject(path);
		return;
	}
	p->slot = -1;
	if (xbox && xinput()) {	/* the first connected slot no other pad has */
		for (int k = 0; k < 4 && p->slot < 0; k++) {
			xi_state st;
			bool taken = false;
			for (int j = 0; j < NDEV; j++)
				taken |= pads[j].used && pads[j].xin && pads[j].slot == k;
			if (!taken && xi_get((DWORD)k, &st) == 0)
				p->slot = k;
		}
		if (p->slot < 0) {	/* (XInput may not have it yet: tried again next time) */
			CloseHandle(p->h);
			return;
		}
	}
	p->xin = p->slot >= 0;
	if (!HidD_GetPreparsedData(p->h, &p->pp) || HidP_GetCaps(p->pp, &p->caps) != HIDP_STATUS_SUCCESS ||
	    !(p->xin ? (xin_shape(p), true) : shape(p))) {
		if (p->pp)
			HidD_FreePreparsedData(p->pp);
		CloseHandle(p->h);
		reject(path);
		return;
	}
	uint8_t desc[128];
	struct usbfs_info in;
	memset(&in, 0, sizeof in);
	HIDD_ATTRIBUTES at = { .Size = sizeof at };
	if (HidD_GetAttributes(p->h, &at)) {
		in.vendor = at.VendorID;
		in.product = at.ProductID;
		in.release = at.VersionNumber;
	}
	wchar_t w[128];
	if (HidD_GetManufacturerString(p->h, w, sizeof w))
		u8(w, in.manufacturer, sizeof in.manufacturer);
	snprintf(in.product_name, sizeof in.product_name, "%s", name);
	if (HidD_GetSerialNumberString(p->h, w, sizeof w))
		u8(w, in.serial, sizeof in.serial);
	in.report_desc = desc;
	in.report_len = (uint32_t)describe(p, desc);
	in.max_in = p->replen;
	p->usb = usbfs_add(&in, &ops, p);
	if (p->usb < 0) {	/* (RISC OS's root not there yet: tried again next time) */
		HidD_FreePreparsedData(p->pp);
		CloseHandle(p->h);
		return;
	}
	InitializeCriticalSection(&p->cs);
	p->used = true;
	pthread_create(&p->reader, NULL, p->xin ? xin_reader : reader, p);
	rw_log("hid: %s (%04x:%04x; %d axes%s, %d buttons%s) given to RISC OS", name[0] ? name : "a game controller", in.vendor,
	       in.product, p->nax, p->hat ? ", a hat" : "", p->nbut, p->xin ? "; read through XInput" : "");
}

static void *watch(void *arg)
{
	GUID g;
	HidD_GetHidGuid(&g);
	for (;;) {
		bool present[NDEV] = { 0 };
		HDEVINFO set = SetupDiGetClassDevsW(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
		if (set != INVALID_HANDLE_VALUE) {
			SP_DEVICE_INTERFACE_DATA di = { .cbSize = sizeof di };
			for (DWORD k = 0; SetupDiEnumDeviceInterfaces(set, NULL, &g, k, &di); k++) {
				union {
					SP_DEVICE_INTERFACE_DETAIL_DATA_W d;
					char space[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 1024];
				} u;
				u.d.cbSize = sizeof u.d;
				if (!SetupDiGetDeviceInterfaceDetailW(set, &di, &u.d, sizeof u, NULL, NULL))
					continue;
				consider(u.d.DevicePath);
				for (int i = 0; i < NDEV; i++)
					if (pads[i].used && !_wcsicmp(pads[i].path, u.d.DevicePath))
						present[i] = true;
			}
			SetupDiDestroyDeviceInfoList(set);
		}
		for (int i = 0; i < NDEV; i++)
			if (pads[i].used && !present[i])
				drop(&pads[i], "was unplugged");
		Sleep(2000);
	}
	return NULL;
}

void hid_start(void)
{
	static bool started;
	const char *on = rw_getenv("RUNWAY_HID"), *fake = rw_getenv("RUNWAY_HID_FAKE"), *a = rw_getenv("RUNWAY_HID_ALL");
	bool real = !on || strcmp(on, "0");	/* (on unless RUNWAY_HID=0) */
	bool made = fake && *fake && strcmp(fake, "0");
	if (started || (!real && !made))
		return;
	started = true;
	logging = rw_getenv("RUNWAY_HID_LOG") != NULL;
	all = a && *a && strcmp(a, "0");
	if (real) {
		pthread_t t;
		pthread_create(&t, NULL, watch, NULL);
		pthread_detach(t);
	}
	if (made)
		hid_fake_start();
}
