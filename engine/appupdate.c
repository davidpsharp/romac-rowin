/*
 * appupdate.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of the app itself: the manifest (see appupdate.h and
 * docs/developer/app-updates.md). Plain text, a "key: value" a line:
 *
 *   # RoMac's manifest
 *   version: 0.1.340
 *   date: 2026-11-30
 *   sha256: 3f5c...e1 (the download's, 64 hex digits)
 *   size: 210411520
 *   notes: Screenshots with Command-S.
 *   notes: The mouse in games follows the mouse itself.
 *   page: https://davidsharp.com/romac-rowin
 *   url: https://github.com/davidpsharp/romac-rowin/releases/download/v0.1.340/RoMac-0.1.340-mac-arm64.zip
 *   url: https://davidsharp.com/romac-rowin/RoMac-0.1.340-mac-arm64.zip
 *
 * version and sha256 and at least one url are needed; the urls are tried in
 * order. Lines starting # and keys not known are skipped, so later apps can
 * be given more without upsetting these.
 */
#include "appupdate.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rw_getenv(const char *name);

static void copy(char *d, size_t n, const char *s, size_t len)
{
	if (len >= n)
		len = n - 1;
	memcpy(d, s, len);
	d[len] = 0;
}

bool appupdate_url_ok(const char *url)
{
	if (!strncmp(url, "https://", 8) && url[8])
		return true;
	if (rw_getenv("RUNWAY_UPDATE_MANIFEST"))
		return !strncmp(url, "file://", 7) || !strncmp(url, "http://", 7);
	return false;
}

bool appupdate_parse(const char *text, struct appupdate *u, char *why, size_t whyn)
{
	memset(u, 0, sizeof *u);
	const char *p = text;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		const char *next = e ? e + 1 : p + len;
		/* trim, and a \r from Windows's line ends */
		while (len && isspace((unsigned char)*p))
			p++, len--;
		while (len && isspace((unsigned char)p[len - 1]))
			len--;
		const char *colon = len ? memchr(p, ':', len) : NULL;
		if (len && *p != '#' && colon) {
			size_t kl = (size_t)(colon - p);
			while (kl && isspace((unsigned char)p[kl - 1]))
				kl--;
			const char *v = colon + 1;
			size_t vl = len - (size_t)(v - p);
			while (vl && isspace((unsigned char)*v))
				v++, vl--;
			char key[16];
			copy(key, sizeof key, p, kl);
			for (char *k = key; *k; k++)
				*k = (char)tolower((unsigned char)*k);
			if (!strcmp(key, "version"))
				copy(u->version, sizeof u->version, v, vl);
			else if (!strcmp(key, "date"))
				copy(u->date, sizeof u->date, v, vl);
			else if (!strcmp(key, "sha256")) {
				copy(u->sha256, sizeof u->sha256, v, vl);
				for (char *k = u->sha256; *k; k++)
					*k = (char)tolower((unsigned char)*k);
			} else if (!strcmp(key, "size"))
				u->size = strtoll(v, NULL, 10);
			else if (!strcmp(key, "page"))
				copy(u->page, sizeof u->page, v, vl);
			else if (!strcmp(key, "notes")) {
				size_t have = strlen(u->notes);
				if (have && have + 1 < sizeof u->notes)
					u->notes[have++] = '\n';
				copy(u->notes + have, sizeof u->notes - have, v, vl);
			} else if (!strcmp(key, "url") && u->nurls < APPUPDATE_URLS) {
				char url[512];
				copy(url, sizeof url, v, vl);
				if (appupdate_url_ok(url))
					strcpy(u->urls[u->nurls++], url);
			}
		}
		p = next;
	}
	const char *bad = NULL;
	size_t vn = strlen(u->version);
	if (!vn || strspn(u->version, "0123456789.") != vn || !isdigit((unsigned char)u->version[0]))
		bad = "no version (digits and dots)";
	else if (strlen(u->sha256) != 64 || strspn(u->sha256, "0123456789abcdef") != 64)
		bad = "no sha256 (64 hex digits)";
	else if (!u->nurls)
		bad = "no url to download from (https)";
	if (bad && why)
		snprintf(why, whyn, "%s", bad);
	return !bad;
}

int appupdate_vcmp(const char *a, const char *b)
{
	while (*a || *b) {
		long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
		if (x != y)
			return x < y ? -1 : 1;
		if (*a == '.')
			a++;
		if (*b == '.')
			b++;
		if ((*a && !isdigit((unsigned char)*a)) || (*b && !isdigit((unsigned char)*b)))
			break;	/* (not a version: equal so far) */
	}
	return 0;
}

const char *appupdate_manifest_url(const char *app)
{
	const char *e = rw_getenv("RUNWAY_UPDATE_MANIFEST");
	if (e && *e)
		return e;
	static char url[128];
	char lower[32];
	size_t i = 0;
	for (; app[i] && i < sizeof lower - 1; i++)
		lower[i] = (char)tolower((unsigned char)app[i]);
	lower[i] = 0;
	/* RoWin for Windows on Arm has its own (rowin-arm64-manifest.txt), so
	   it is never offered the x64 zip, and the two can be released apart */
#if defined(_WIN32) && (defined(__aarch64__) || defined(_M_ARM64))
	snprintf(url, sizeof url, "https://davidsharp.com/romac-rowin/%s-arm64-manifest.txt", lower);
#else
	snprintf(url, sizeof url, "https://davidsharp.com/romac-rowin/%s-manifest.txt", lower);
#endif
	return url;
}
