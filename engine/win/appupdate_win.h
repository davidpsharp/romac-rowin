/*
 * appupdate_win.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of RoWin itself (win/appupdate.c): the threads post msg to
 * the window with a malloc'd struct au_result in lParam (the window frees
 * it).
 */
#ifndef APPUPDATE_WIN_H
#define APPUPDATE_WIN_H

#include <windows.h>
#include <stdbool.h>
#include "appupdate.h"

enum { AU_FOUND, AU_ERROR, AU_PROGRESS, AU_READY, AU_FAILED };

struct au_result {
	int kind;
	int percent;	/* AU_PROGRESS; for AU_FOUND and AU_ERROR, 1 if the user asked */
	struct appupdate u;
	char why[256];
};

/* read the manifest (false if one is on its way already) */
bool appupdate_win_check(HWND h, UINT msg, bool user);
/* download u's file, check it and unpack it next to RoWin */
bool appupdate_win_download(HWND h, UINT msg, const struct appupdate *u);
/* why RoWin can't be replaced where it is, or NULL */
const char *appupdate_win_cant_replace(void);
bool appupdate_win_ready(void);
bool appupdate_win_busy(void);
/* the new copy in place of this one (at the quit, or before a restart) */
bool appupdate_win_install(void);
/* at the start: the last version's files deleted */
void appupdate_win_cleanup(void);

#endif
