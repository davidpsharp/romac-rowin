/*
 * display.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Shared window decisions (display.h).
 */
#include "display.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runway.h"
#include <sys/stat.h>
#include <time.h>

#include "build_info.h"

/* where problems are reported: the website's contact form (README's "Problems?") */
#define CONTACT "https://davidsharp.com/contact/"

void display_pixel_shape(int w, int h, int asked_w, int asked_h, int *pw, int *ph)
{
	*pw = *ph = 1;
	if (w == asked_w && h == asked_h)
		return;
	if (w <= 400 && h >= 400)
		*pw = 2;
	else if (h <= 288 && w >= 512)
		*ph = 2;
}

/* the About window's credits (David's wording, 2026-11-22; RISC OS 5's added
   2026-12-20); RoWin's name
   its own system and processors */
const char *display_credits(const char *app)
{
	static char text[2000];
	bool mac = !strcmp(app, "RoMac");
#ifdef _WIN32
	const char *cpu = "x86-64 processors";
#else
	const char *cpu = mac ? "Apple Silicon" : "64-bit ARM processors";
#endif
	snprintf(text, sizeof text,
		 "%s provides %s integrations for RISC OS on Linux: Andrew Youll, with Timothy Baldwin's "
		 "RISC OS Linux port, built on RISC OS Open's sources.\n\n"
		 "Powered by Tarmac, David Sharp's ARM emulator, which runs 32-bit ARM code in a "
		 "highly optimised JIT emulation layer targeting %s.\n\n"
		 "RISC OS was originally developed by Acorn Computers. RISC OS 5 belongs to RISC OS "
		 "Developments Ltd. RISC OS Open Ltd looks after its source "
		 "under the Apache 2.0 licence, with thanks to the many people who have contributed to "
		 "RISC OS over the years.\n\n"
		 "%s: Copyright \u00a9 2026 David Sharp.\n"
		 "Tarmac: Copyright \u00a9 2001-2026 David Sharp.\n"
		 "RISC OS 5: Copyright \u00a9 RISC OS Developments Ltd, 2018.\n"
		 "RISC OS on Linux: Copyright \u00a9 2026 Andrew Youll.\n"
		 "RISC OS Linux port: Copyright \u00a9 2013-2019 Timothy Baldwin.\n"
		 "%s and Tarmac are BSD-2-Clause; their licences and RISC OS on Linux's are in the app's "
		 "Licences folder.\n\n%s",
		 app, mac ? "macOS" : "Windows", cpu, app, app,
		 mac ? "Apple, macOS and Apple Silicon are trademarks of Apple Inc., registered in the U.S. and other "
		       "countries and regions."
		     : "Windows is a trademark of the Microsoft group of companies.");
	return text;
}

const char *display_version(void)
{
	return RUNWAY_VERSION;
}

const char *display_commit(void)
{
	return RUNWAY_COMMIT;
}

const char *display_report_url(void)
{
	return CONTACT;
}

const char *display_report_text(const char *app, const char *host)
{
	static char text[4096];
	snprintf(text, sizeof text, "%s problem report\n\nWhat I did:\n\nWhat happened:\n\n--\n%s\n", app,
		 display_details(app, host));
	return text;
}

const char *display_tarmac(void)
{
	return TARMAC_BUILD;
}

extern const long long rw_build_time, rw_tarmac_build_time;	/* build_time.c */

/* RISC OS's own version and date, from the ROM image's "RISC OS 5.31-29
   (13 Nov 2026)" */
static void rom_version(char *out, size_t n)
{
	out[0] = 0;
	FILE *f = image_path_abs ? fopen(image_path_abs, "rb") : NULL;
	if (!f)
		return;
	static char buf[1 << 16];
	const char *key = "RISC OS ";
	size_t got, keep = 0;
	while ((got = fread(buf + keep, 1, sizeof buf - keep - 1, f)) > 0) {
		size_t len = keep + got;
		for (size_t i = 0; i + 40 < len; i++)
			if (!memcmp(buf + i, key, 8) && buf[i + 8] >= '3' && buf[i + 8] <= '9' && buf[i + 9] == '.') {
				const char *e = memchr(buf + i, ')', 40);
				const char *o = memchr(buf + i, '(', 40);
				if (e && o && o < e) {
					snprintf(out, n, "%.*s", (int)(e + 1 - (buf + i) - 8), buf + i + 8);
					fclose(f);
					return;
				}
			}
		keep = len < 48 ? len : 48;
		memmove(buf, buf + len - keep, keep);
	}
	fclose(f);
}

/* "2026-11-18T10:45Z" (UTC, as tools/runway-update records it) in local
   time; false if it isn't one */
static bool local_time(const char *utc, char *out, size_t n)
{
	struct tm tm = { 0 };
	if (sscanf(utc, "%d-%d-%dT%d:%dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min) != 5)
		return false;
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	time_t t = timegm(&tm);
	strftime(out, n, "%Y-%m-%d %H:%M %Z", localtime(&t));
	return true;
}

/* RISC3D and the libraries programs share, as PackMan installed them in
   HardDisc4 (its !Packages.Status: NAME VERSION installed [auto] ...):
   RISC3D, MesaLibs and the shared libraries first if they're there, then
   any other library (Lib, SDL, Support or Shared in its name; PackMan's
   "auto", installed for another, takes in game data too); and the RISC3D
   player the app runs. One per line. */
static const char *const libs_first[] = { "RISC3D", "MesaLibs", "SharedLibs", "SharedUnixLibrary", "ARMEABISupport" };

const char *display_libraries(void)
{
	static char out[1024];
	out[0] = 0;
	if (ROL3D_BUILD[0])
		snprintf(out, sizeof out, "RISC3D player rol-3d %s\n", ROL3D_BUILD);
	const char *d = getenv("RUNWAY_DATA");
	if (!d)
		d = getenv("ROMAC_DATA");
	if (!d)
		return out;
	/* (HardDisc4: the data folder's hd4 on the Mac, riscos/HardDisc4 on
	   Windows, where the file keeps its type as ",fff") */
	static const char *const hd4[] = { "hd4", "riscos/HardDisc4" };
	FILE *f = NULL;
	for (int i = 0; i < 4 && !f; i++) {
		char p[1100];
		snprintf(p, sizeof p, "%s/%s/!Boot/Resources/!Packages/Status%s", d, hd4[i / 2], i & 1 ? ",fff" : "");
		f = fopen(p, "r");
	}
	if (!f)
		return out;
	static char names[256][64], vers[256][64];
	static bool lib[256];
	int n = 0;
	char line[512];
	while (n < 256 && fgets(line, sizeof line, f)) {
		/* (tab-separated; an empty field between installed and the source) */
		char *fld[5] = { 0 };
		int k = 0;
		for (char *s = line, *t; k < 5 && s; s = t) {
			t = strpbrk(s, "\t\r\n");
			if (t)
				*t++ = 0;
			fld[k++] = s;
		}
		if (k < 3 || strcmp(fld[2], "installed"))
			continue;
		snprintf(names[n], sizeof names[n], "%s", fld[0]);
		snprintf(vers[n], sizeof vers[n], "%s", fld[1]);
		lib[n] = strstr(fld[0], "Lib") || strstr(fld[0], "lib") || strstr(fld[0], "SDL") ||
			 strstr(fld[0], "Support") || strstr(fld[0], "Shared");
		n++;
	}
	fclose(f);
	static bool done[256];
	memset(done, 0, sizeof done);
	size_t nf = sizeof libs_first / sizeof libs_first[0];
	for (size_t j = 0; j <= nf; j++)
		for (int i = 0; i < n; i++) {
			if (done[i] || (j < nf ? strcmp(names[i], libs_first[j]) : !lib[i]))
				continue;
			done[i] = true;
			size_t l = strlen(out);
			snprintf(out + l, sizeof out - l, "PackMan %s %s\n", names[i], vers[i]);
		}
	return out;
}

/* a path as the details show it: the user's home folder as "~" (a report
   carries no user name), with / between folders */
static void home_path(const char *path, char *out, size_t n)
{
	char p[1100], hm[1100] = "";
	snprintf(p, sizeof p, "%s", path);
	const char *h = getenv("HOME");
#ifdef _WIN32
	if (getenv("USERPROFILE"))
		h = getenv("USERPROFILE");
#endif
	if (h)
		snprintf(hm, sizeof hm, "%s", h);
	for (char *c = p; *c; c++)
		if (*c == '\\')
			*c = '/';
	for (char *c = hm; *c; c++)
		if (*c == '\\')
			*c = '/';
	size_t hl = strlen(hm);
#ifdef _WIN32
	bool at = hl && !_strnicmp(p, hm, hl);
#else
	bool at = hl && !strncmp(p, hm, hl);
#endif
	if (at && (p[hl] == '/' || !p[hl]))
		snprintf(out, n, "~%s", p + hl);
	else
		snprintf(out, n, "%s", p);
}

/* where RISC OS is running from: its image and HardDisc4 */
static void places(char *out, size_t n)
{
	char img[1100] = "(not known)", hd[1100] = "(not known)";
	if (image_path_abs)
		home_path(image_path_abs, img, sizeof img);
	const char *d = getenv("RUNWAY_DATA");
	if (!d)
		d = getenv("ROMAC_DATA");
	static const char *const hd4[] = { "hd4", "riscos/HardDisc4" };
	for (int i = 0; d && i < 2; i++) {
		char p[1100];
		struct stat st;
		snprintf(p, sizeof p, "%s/%s", d, hd4[i]);
		if (!stat(p, &st)) {
			home_path(p, hd, sizeof hd);
			break;
		}
	}
	snprintf(out, n, "RISC OS image: %s\nHardDisc4: %s\n", img, hd);
}

const char *display_build_date(void)
{
	static char d[16];
	time_t bt = (time_t)rw_build_time;
	strftime(d, sizeof d, "%Y-%m-%d", localtime(&bt));
	return d;
}

const char *display_details(const char *app, const char *host)
{
	static char text[6144];
	char where[2400];
	places(where, sizeof where);
	char built[64], pk[2048] = "", rom[64], tb[80];
	time_t bt = (time_t)rw_build_time;
	strftime(built, sizeof built, "%Y-%m-%d %H:%M %Z", localtime(&bt));
	/* the packages: updates/installed's PACKAGE VERSION [WHEN] lines (WHEN
	   since 2026-11-18; older lines have none) */
	const char *d = getenv("RUNWAY_DATA");
	if (!d)
		d = getenv("ROMAC_DATA");
	if (d) {
		char p[1024], line[256];
		snprintf(p, sizeof p, "%s/updates/installed", d);
		FILE *f = fopen(p, "r");
		while (f && fgets(line, sizeof line, f)) {
			char name[64], ver[64], when[64] = "", lt[64], one[256];
			if (sscanf(line, "%63s %63s %63s", name, ver, when) < 2)
				continue;
			if (when[0] && local_time(when, lt, sizeof lt))
				snprintf(one, sizeof one, "RISC OS on Linux %s %s, installed %s\n", name, ver, lt);
			else
				snprintf(one, sizeof one, "RISC OS on Linux %s %s\n", name, ver);
			if (strlen(pk) + strlen(one) < sizeof pk)
				strcat(pk, one);
		}
		if (f)
			fclose(f);
	}
	if (!pk[0])
		snprintf(pk, sizeof pk, "RISC OS on Linux packages: as shipped with %s\n", app);
	rom_version(rom, sizeof rom);
	/* Tarmac: its prebuilt package's BUILD-INFO time, or when the library
	   was built from source (in this build, or an earlier one if it hadn't
	   changed) */
	if (TARMAC_BUILT[0])
		snprintf(tb, sizeof tb, "%s", TARMAC_BUILT);
	else if (rw_tarmac_build_time) {
		time_t tt = (time_t)rw_tarmac_build_time;
		strftime(tb, sizeof tb, "%Y-%m-%d %H:%M %Z", localtime(&tt));
	} else
		snprintf(tb, sizeof tb, "with %s", app);
	snprintf(text, sizeof text,
		 "%s %s (commit %s), built %s\n"
		 "Tarmac %s, built %s\n"
		 "RISC OS %s\n"
		 "%s"
		 "%s"
		 "%s"
		 "%s",
		 app, RUNWAY_VERSION, RUNWAY_COMMIT, built, TARMAC_BUILD, tb, rom[0] ? rom : "(version not found)", where,
		 pk, display_libraries(), host ? host : "");
	return text;
}
