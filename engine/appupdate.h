/*
 * appupdate.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of the app itself (RoMac, RoWin): the manifest and its rules,
 * shared by both. The app's own side (asking, downloading, putting the new
 * copy in place, restarting) is apps/romac/appupdate.m and
 * engine/win/appupdate.c. docs/developer/app-updates.md has the whole design.
 */
#ifndef APPUPDATE_H
#define APPUPDATE_H

#include <stdbool.h>
#include <stddef.h>

#define APPUPDATE_URLS 8

struct appupdate {
	char version[32];	/* "0.1.340" */
	char date[32];		/* "2026-11-30", as written */
	char sha256[65];	/* the download's, lower case hex */
	long long size;		/* its bytes, or 0 if not given */
	char notes[2048];	/* what's new, lines joined with \n */
	char page[512];		/* a page about it (optional) */
	char urls[APPUPDATE_URLS][512];	/* where to download it, in order */
	int nurls;
};

/* the manifest's text read into *u: false, with why, if it isn't usable */
bool appupdate_parse(const char *text, struct appupdate *u, char *why, size_t whyn);

/* <0, 0, >0 as version a is before, the same as, or after b ("0.1.9" <
   "0.1.10"; a missing part counts as 0) */
int appupdate_vcmp(const char *a, const char *b);

/* the manifest's address: RUNWAY_UPDATE_MANIFEST (tests), else
   https://davidsharp.com/romac-rowin/<app in lower case>-manifest.txt */
const char *appupdate_manifest_url(const char *app);

/* may the manifest or a download come from url: https only, unless
   RUNWAY_UPDATE_MANIFEST is set (then file: and http: too, for tests) */
bool appupdate_url_ok(const char *url);

#endif
