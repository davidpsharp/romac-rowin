/*
 * discs.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Which discs RISC OS's icon bar shows (mac/media.c, win/media.c), for the
 * apps' "Drives on the Icon Bar" menu.
 *
 * A disc the user hides stays hidden, at later starts too, until shown
 * again: it is remembered by its volume's ID (macOS's volume UUID, Windows's
 * volume GUID; a network share or server by its address; else its name) in
 * RoMac's or RoWin's settings (HiddenDrives). A hidden disc is left off the
 * list !DiscIcon reads (/riscos/mediactl/discs), so it has no icon; its
 * files still work, for Filer windows already open. With "Hide New Drives"
 * (HideNewDrives) a disc never seen before starts hidden.
 *
 * RISC OS can do the same through files in /riscos/mediactl
 * (IXFS:$.riscos.mediactl), as !DiscIcon asks for an eject with eject-NAME:
 *   all          every disc known now, a line each:
 *                NAME <tab> shown|hidden <tab> kind <tab> its Mac or PC name
 *                (kind: hard, removable, cd, image, network)
 *   hide-NAME    made by RISC OS: hide disc NAME (the file is then deleted)
 *   show-NAME    made by RISC OS: show it again
 */
#ifndef DISCS_H
#define DISCS_H

#include <stdbool.h>

struct media_disc {
	char name[32];		/* RISC OS's name for it (its icon's) */
	char label[80];		/* the Mac's or PC's name for it, UTF-8 */
	char kind[12];		/* hard, removable, cd, image, network */
	bool hidden;		/* hidden by the user */
	bool off;		/* left off by another setting (Show Local Drives,
				   Show Network Shares): can't be shown from here */
};

/* the discs known now, up to max; how many */
int media_discs(struct media_disc *d, int max);
/* hide disc NAME (RISC OS's name), or show it again; remembered */
void media_hide(const char *name, bool hide);
/* Hide New Drives: set (0, 1) or ask (-1); gives the setting */
bool media_hide_new(int set);

#endif
