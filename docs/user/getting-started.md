# Getting started

## What you need

| | RoMac | RoWin |
|---|---|---|
| Computer | A Mac with Apple Silicon (M1 or later) | An x86-64 PC (Intel or AMD; not an Arm-based PC) |
| System | macOS 13 or later | Windows 10 (version 1803 or later) or Windows 11 |
| Download | `RoMac-<version>-mac-arm64.zip` | `RoWin-<version>-windows-x86_64.zip` |

Intel Macs aren't supported.

There's an experimental RoWin for Windows 11 on Arm PCs, `RoWin-<version>-windows-arm64.zip`. It has been
tested only in a virtual machine so far, not on a real Arm PC. It installs the same way as RoWin.

## Installing

**RoMac:** unzip the download and drag **RoMac** to your Applications folder.

**RoWin:** unzip the download somewhere you can write to, such as your Documents folder. Not
Program Files: RoWin updates itself in place, which it can't do there. The folder holds
`RoWin.exe` and its `resources` folder (RISC OS, its hard disc and the 3D player); keep them
together.

## Opening it the first time

Neither app is signed with a paid certificate yet, so your system checks with you once.

**RoMac:**
1. Open RoMac. macOS says it can't check RoMac for malicious software: click **Done** (or
   **OK**).
2. Open **System Settings → Privacy & Security**, scroll down to the message about RoMac, and
   click **Open Anyway**. Confirm with your password or Touch ID.

On macOS 14 and earlier: right-click RoMac, choose **Open**, then **Open** in the dialog.

**RoWin:** if Windows SmartScreen says "Windows protected your PC", click **More info**, then
**Run anyway**.

After that, the app opens normally.

## Where your RISC OS files are kept

The first start copies RISC OS's hard disc, HardDisc4, out of the app into a folder of your
own. Everything you save on HardDisc4, and RISC OS's settings, stay there from then on, and
a new version of the app keeps them.

| | RoMac | RoWin |
|---|---|---|
| Your RISC OS folder | `~/Library/RoMac` | `%LOCALAPPDATA%\RoWin` |
| HardDisc4 | `~/Library/RoMac/hd4` | `%LOCALAPPDATA%\RoWin\riscos\HardDisc4` |
| The log | `~/Library/Logs/RoMac.log` | `%LOCALAPPDATA%\RoWin\rowin.log` |

## Starting again from scratch

Quit the app, then move the folder above to the Trash or Recycle Bin (keep a copy of
anything of yours on HardDisc4 first). The next start copies a fresh hard disc out of the app.

## Next

- [Using RISC OS in RoMac and RoWin](using.md)
- New to RISC OS? The Select (left), Menu (middle) and Adjust (right) mouse buttons are the
  first thing to know: see [The mouse](using.md#the-mouse).
