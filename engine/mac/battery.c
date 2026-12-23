/*
 * battery.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * The Mac's battery for RISC OS's icon bar (macOS).
 *
 * On Linux, RISC OS on Linux's init writes /riscos/battery/status every 10
 * seconds from the machine's battery, as name=value lines, and HardDisc4's
 * !Battery shows it (images 1.0.0058 on):
 *   percent=  how full, 0 to 100
 *   state=    charging, discharging, full, or idle (on the mains, not
 *             charging)
 *   minutes=  to empty when discharging, to full when charging; -1 when
 *             not known
 *   mains=    1 with a mains or USB supply connected, 0 without, -1 when
 *             there is none to ask
 *   name=     the battery's name
 * With no battery there is no file (and no icon). Here the same file is
 * written from macOS's power sources (IOKit): its internal battery.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runway.h"

static char dir[1024];

static int num(CFDictionaryRef d, CFStringRef key, int dflt)
{
	CFNumberRef n = CFDictionaryGetValue(d, key);
	int v;
	if (n && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue(n, kCFNumberIntType, &v))
		return v;
	return dflt;
}

static bool flag(CFDictionaryRef d, CFStringRef key)
{
	CFBooleanRef b = CFDictionaryGetValue(d, key);
	return b && CFGetTypeID(b) == CFBooleanGetTypeID() && CFBooleanGetValue(b);
}

static bool str_is(CFDictionaryRef d, CFStringRef key, CFStringRef want)
{
	CFStringRef s = CFDictionaryGetValue(d, key);
	return s && CFGetTypeID(s) == CFStringGetTypeID() && CFStringCompare(s, want, 0) == kCFCompareEqualTo;
}

/* the status text for the internal battery; false with none */
static bool battery(char *out, size_t n)
{
	bool found = false;
	CFTypeRef info = IOPSCopyPowerSourcesInfo();
	CFArrayRef list = info ? IOPSCopyPowerSourcesList(info) : NULL;
	for (CFIndex i = 0; list && i < CFArrayGetCount(list) && !found; i++) {
		CFDictionaryRef d = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
		if (!d || !str_is(d, CFSTR(kIOPSTypeKey), CFSTR(kIOPSInternalBatteryType)) ||
		    !flag(d, CFSTR(kIOPSIsPresentKey)))
			continue;
		int cur = num(d, CFSTR(kIOPSCurrentCapacityKey), -1);
		int max = num(d, CFSTR(kIOPSMaxCapacityKey), 100);
		int pc = cur < 0 || max <= 0 ? 0 : cur * 100 / max;
		if (pc > 100)
			pc = 100;
		bool mains = str_is(d, CFSTR(kIOPSPowerSourceStateKey), CFSTR(kIOPSACPowerValue));
		bool charging = flag(d, CFSTR(kIOPSIsChargingKey));
		const char *state;
		int mins = -1;
		if (charging) {
			state = "charging";
			mins = num(d, CFSTR(kIOPSTimeToFullChargeKey), -1);
		} else if (!mains) {
			state = "discharging";
			mins = num(d, CFSTR(kIOPSTimeToEmptyKey), -1);
		} else if (flag(d, CFSTR(kIOPSIsChargedKey)) || pc >= 100)
			state = "full";
		else
			state = "idle";
		if (mins < 0)
			mins = -1;	/* macOS says -1 while it works it out */
		char name[128] = "Battery";
		CFStringRef nm = CFDictionaryGetValue(d, CFSTR(kIOPSNameKey));
		if (nm && CFGetTypeID(nm) == CFStringGetTypeID())
			CFStringGetCString(nm, name, sizeof name, kCFStringEncodingUTF8);
		name[strcspn(name, "\n")] = 0;
		snprintf(out, n, "percent=%d\nstate=%s\nminutes=%d\nmains=%d\nname=%s\n", pc, state, mins, mains,
			 name);
		found = true;
	}
	if (list)
		CFRelease(list);
	if (info)
		CFRelease(info);
	return found;
}

static void *watch(void *arg)
{
	(void)arg;
	pthread_setname_np("runway battery");
	char p[1100], tmp[1100], text[512];
	snprintf(p, sizeof p, "%s/status", dir);
	snprintf(tmp, sizeof tmp, "%s/.status", dir);
	for (;;) {
		if (battery(text, sizeof text)) {
			FILE *f = fopen(tmp, "w");
			if (f) {
				fputs(text, f);
				fclose(f);
				rename(tmp, p);
			}
		} else
			unlink(p);
		sleep(10);
	}
	return NULL;
}

void battery_init(const char *riscos_dir)
{
	if (rw_getenv("RUNWAY_NO_BATTERY"))
		return;
	snprintf(dir, sizeof dir, "%s/battery", riscos_dir);
	mkdir(dir, 0755);
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}
