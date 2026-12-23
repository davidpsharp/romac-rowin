/*
 * appupdate_mac.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * New versions of RoMac itself (appupdate.m; the manifest is
 * engine/appupdate.c, the design docs/developer/app-updates.md).
 */
#import <Cocoa/Cocoa.h>

/* the menu items: Check for a New Version… in the app menu (after About),
   Check for New Versions at Start in Settings */
void appupdate_menus(NSMenu *appMenu, NSInteger at, NSMenu *settings);
/* at the start: a check, if the setting is on (not in scripted runs, unless
   RUNWAY_UPDATE_MANIFEST is set); restart quits RoMac and starts it again */
void appupdate_start(NSWindow *win, bool scripted, void (^restart)(void));
/* About's check box, the same setting */
NSButton *appupdate_about_checkbox(void);
/* as RoMac quits (applicationWillTerminate), before a restart: a new
   version downloaded is put in place of this copy */
void appupdate_at_quit(void);
