/*
 * appupdate-test.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* engine/appupdate.c's manifest rules:
 *   cc -I engine tests/appupdate-test.c engine/appupdate.c -o /tmp/aut && /tmp/aut */
#include "appupdate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rw_getenv(const char *name) { return getenv(name); }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
	CHECK(appupdate_vcmp("0.1.9", "0.1.10") < 0);
	CHECK(appupdate_vcmp("0.1.10", "0.1.9") > 0);
	CHECK(appupdate_vcmp("0.1.327", "0.1.327") == 0);
	CHECK(appupdate_vcmp("0.2", "0.1.999") > 0);
	CHECK(appupdate_vcmp("0.1", "0.1.0") == 0);
	CHECK(appupdate_vcmp("1.0.0", "0.9.9") > 0);

	const char *m =
		"# RoMac\r\n"
		"Version: 0.1.340\r\n"
		"date: 2026-11-30\n"
		"sha256: 3F5C000000000000000000000000000000000000000000000000000000000AE1\n"
		"size: 210411520\n"
		"notes: Screenshots with Command-S.\n"
		"notes:   The mouse follows the mouse.  \n"
		"future-key: ignored\n"
		"url: http://example.com/not-https.zip\n"
		"url: https://github.com/x/y/releases/download/v0.1.340/RoMac.zip\n"
		"url: https://davidsharp.com/romac-rowin/RoMac.zip\n";
	struct appupdate u;
	char why[128] = "";
	unsetenv("RUNWAY_UPDATE_MANIFEST");
	CHECK(appupdate_parse(m, &u, why, sizeof why));
	CHECK(!strcmp(u.version, "0.1.340"));
	CHECK(!strcmp(u.date, "2026-11-30"));
	CHECK(!strcmp(u.sha256, "3f5c000000000000000000000000000000000000000000000000000000000ae1"));
	CHECK(u.size == 210411520);
	CHECK(!strcmp(u.notes, "Screenshots with Command-S.\nThe mouse follows the mouse."));
	CHECK(u.nurls == 2);
	CHECK(!strcmp(u.urls[0], "https://github.com/x/y/releases/download/v0.1.340/RoMac.zip"));
	CHECK(!strcmp(appupdate_manifest_url("RoWin"), "https://davidsharp.com/romac-rowin/rowin-manifest.txt"));

	CHECK(!appupdate_parse("version: 0.1.2\nurl: https://a/b\n", &u, why, sizeof why));
	CHECK(strstr(why, "sha256"));
	CHECK(!appupdate_parse("version: x\n", &u, why, sizeof why));
	CHECK(!appupdate_parse("version: 0.1.2\nsha256: 3f5c000000000000000000000000000000000000000000000000000000000ae1\n"
			       "url: http://a/b\n", &u, why, sizeof why));
	setenv("RUNWAY_UPDATE_MANIFEST", "file:///tmp/m.txt", 1);
	CHECK(appupdate_url_ok("file:///tmp/x.zip"));
	CHECK(!strcmp(appupdate_manifest_url("RoMac"), "file:///tmp/m.txt"));
	printf(fails ? "%d failed\n" : "all passed\n", fails);
	return fails != 0;
}
