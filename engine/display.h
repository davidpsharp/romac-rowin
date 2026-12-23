/*
 * display.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * What a Runway app's window decides the same way on every host: the shape
 * of RISC OS's pixels, when RISC OS looks stuck, and the credits. The
 * window itself (Cocoa, Win32) only draws and asks.
 */
#ifndef DISPLAY_H
#define DISPLAY_H

#include <stdbool.h>

/* The shape of a RISC OS pixel on the host's screen, as a monitor showed the
   mode: *pw x *ph (1 x 1, 2 x 1 or 1 x 2). A mode change gives no eigen
   factors, so the old low-resolution modes are known by their size: up to
   400 across with 400 lines or more (320 x 480, 320 x 400: a VGA-timed mode
   at half the pixel rate) is twice as wide; up to 288 lines with 512 across
   or more (640 x 256, 640 x 200: TV-timed) twice as tall. Every other mode
   has square pixels, as does asked_w x asked_h, the desktop the window last
   asked RISC OS for (its own size). */
void display_pixel_shape(int w, int h, int asked_w, int asked_h, int *pw, int *ph);

/* For an About box: lines crediting what the app (its name) is built on,
   RISC OS on Linux, then Tarmac, then the copyrights; plain text, \n between
   lines. */
const char *display_credits(const char *app);
/* Tarmac's page, which the About boxes link "Tarmac" in "Powered by Tarmac" to */
#define DISPLAY_TARMAC_URL "https://davidsharp.com/tarmac"

/* This build: its version (the VERSION file's, "0.2.0") and its commit ("unknown" outside git). */
const char *display_version(void);
const char *display_commit(void);
/* The day this build was made, "2026-11-26" (local time), for the About box. */
const char *display_build_date(void);
/* The Tarmac linked in: its version and commit, as in BUILD-INFO. */
const char *display_tarmac(void);
/* This build and what it runs, one per line, with build and install times:
   the app (version, commit, built), Tarmac, RISC OS's ROM, RISC OS on
   Linux's packages, RISC3D and the libraries (display_libraries), then host (the computer, from the app). For the About
   box and the end of a problem report. */
const char *display_details(const char *app, const char *host);
/* RISC3D's player (rol-3d's version and level) and the RISC3D and library
   packages PackMan installed in HardDisc4, one per line (part of
   display_details; the log's header has them too). */
const char *display_libraries(void);

/* Report a Problem: the page problems go to (the website's contact form),
   and the text the app puts on the clipboard for pasting there: headings to
   fill in, then under "--" this build's details (display_details). */
const char *display_report_url(void);
const char *display_report_text(const char *app, const char *host);

#endif
