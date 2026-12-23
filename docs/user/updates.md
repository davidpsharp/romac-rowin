# Updates

There are two kinds of update, and they're separate: RISC OS itself, and the app.

## Updating RISC OS

RISC OS on Linux publishes new releases of RISC OS's ROM, its support files and HardDisc4.
Install them from inside RISC OS, as on RISC OS on Linux: open **!Configure** and choose
**Updates**.

RoMac and RoWin offer only the releases that this version of the app has been **tested with**,
never one in between or newer, and check that each download is exactly the tested one. When a
newer release has been tested, it's offered without needing a new app.

**Settings → Allow Untested RISC OS Updates** lifts that limit, for people who want to try
a newer release before it's been tested. It takes effect at once. If something then goes
wrong, please say so when you [report it](troubleshooting.md).

Programs you install with !PackMan aren't limited: they update through !PackMan as usual.

## New versions of the app

RoMac and RoWin check for a new version of themselves a few seconds after they start (turn
this off with **Settings → Check for New Versions at Start**), and when you choose **Check for
a New Version…** (RoMac menu in RoMac, Help menu in RoWin).

When there's one, the app shows what's new and offers:
- **Download and Restart**: it downloads the new version and checks it is genuine, then offers
  to **Restart Now** or to put it in place **When I Quit**;
- **Not Now**;
- **Skip This Version**: not offered again at the start (a manual check still shows it).

Your RISC OS folder, its files and your settings are kept.

If the app can't replace itself, the button opens the download page instead. That happens when:
- RoMac was opened straight from Downloads without being moved to Applications;
- RoWin is in a folder it can't write to, such as Program Files.

You can always download the new version yourself and put it in place of the old one.
