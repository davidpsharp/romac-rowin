# Inside the apps

How RoMac and RoWin's features work, for developers. What users see is in the
[user guide](../user/README.md). The engine shares as much as it can between the two: the rules
behind a feature live in `engine/` (for example `engine/display.c` for the credits, the problem
report and old modes' pixel shapes), and each app's window code (`apps/romac/macwin.m`,
`engine/win/kvm.c`) only shows them.

## Settings: where they're kept

| Setting | RoMac (`com.davidsharp.romac` defaults) | RoWin (`HKCU\Software\RoWin`, DWORD) | Environment, for one run |
|---|---|---|---|
| RISC OS Mouse Button Order | `RISCOSButtonOrder` | `RISCOSButtonOrder` | |
| Confirm Before Quitting | `ConfirmQuit` | `ConfirmQuit` | |
| Show Status Bar | `ShowStatusBar` | `StatusBar` | |
| Show Hidden Files | `ShowHiddenMacFiles` | `ShowHiddenFiles` | `RUNWAY_HIDDEN_FILES=1` |
| Show Network Shares | `ShowNetworkShares` | `ShowNetworkShares` | |
| Show Local Drives | | `ShowLocalDrives` | |
| Drives on the Icon Bar (those hidden) | `HiddenDrives` | `HiddenDrives` | |
| Hide New Drives | `HideNewDrives` (with `KnownDrives`) | `HideNewDrives` (with `KnownDrives`) | |
| Auto-Hide the Menu Bar | | `HideMenuBar` | |
| Screen Scale | | `ScreenScale` (0 as Windows, 1, 2) | |
| RiSH Shell | | `RiSHShell` | |
| Check for New Versions at Start | `CheckForNewVersions` | `CheckForNewVersions` | |
| Allow Untested RISC OS Updates | `AllowUntestedUpdates` | `AllowUntestedUpdates` | `RUNWAY_ALLOW_UNTESTED=1` |
| Strict Hardware Mode | `StrictHardwareMode` | `StrictHardwareMode` | `RUNWAY_STRICT_HARDWARE=1` or `0` |
| Exact Instruction Counting | `ExactInstructionCounting` | `ExactInstructionCounting` | `RUNWAY_EXACT_COUNT=1` or `0` |
| Extended Logging (next start) | `ExtendedLoggingNextStart` | `ExtendedLoggingNextStart` | `RUNWAY_EXTENDED_LOG=1` |
| Classic screen updates | `ClassicScreenUpdates` | `ClassicScreenUpdates` | `RUNWAY_CLASSIC_SCREEN=1` |
| The whole host disc as `IXFS:$` (developers) | `ProtectFiles` = NO | | `RUNWAY_PROTECT=off` |

- **Drives on the Icon Bar** (`engine/discs.h`): `HiddenDrives` and `KnownDrives` are lists of the
  discs' keys (macOS: `uuid:` the volume UUID, `net://server/share`, else `name:`; Windows:
  `vol:{GUID}`, `srv:server`, else `name:`), REG_MULTI_SZ on Windows. For a test copy, kept
  apart from your own: `RUNWAY_SETTINGS_DOMAIN` (RoMac, a defaults domain) or
  `RUNWAY_SETTINGS_KEY` (RoWin, a key under `HKCU\Software`). Those two cover only these
  disc settings.

- **Strict Hardware Mode** (`engine/stricthw.c`): the launcher reads it at each start and
  exports `RUNWAY_STRICT_HARDWARE`; the engine reads it once, so a change offers to restart
  RISC OS.
- **Exact Instruction Counting:** off, Tarmac's loops in native code look only at the interrupt
  lines and `tarmac_stop()` rather than counting every pass, which is all the engine needs (it
  uses the count only for statistics), and loops run much faster (ROBench on an M3 Pro:
  mem.copy 6,650 to 12,900 MB/s, coremark 11,500 to 16,500, the rest level). With
  `RUNWAY_EXACT_COUNT` unset (tests, `runway` run by hand) the engine counts exactly unless
  given `--inexact`. Read once (`exactcount_on`, `engine/thread.c`).

## The screen

- **Only what changed is redrawn.** Each frame, the window compares RISC OS's screen with its
  copy row by row, narrowing each changed row to its changed bytes, copies only that rectangle,
  and converts only it. RoMac draws it into one of three rotating IOSurfaces that Core
  Animation shows; RoWin blits only the changed band with GDI when the scale is a whole number.
  A window drag at 1920×1080 costs RoMac about 0.8 ms a frame instead of 5.
- **Classic screen updates** (the table above) compare and convert the whole screen whenever
  anything changed, as before 0.2. The log says `classic screen updates` when it's on. If it
  cures a display problem, the fault is in the changed-area code. `RUNWAY_FULL_FRAMES=1`
  converts the whole screen every frame, for comparing.
- **Modes.** Resizing the window asks RISC OS for a mode of the window's size (SocketKVM's
  resize report), once the drag ends; while it lasts, the old mode is scaled. Not while RISC
  OS's pointer is off (a game has the mouse): the game keeps its screen size, and the window's
  mode is asked for once the pointer has been back on for a second. A mode RISC OS chooses
  itself resizes the window; one too big for the screen is shrunk to fit. Restart RISC OS keeps
  the window's place, size and mode. Full screen uses a mode of the screen's size.

## The mouse in games (pointer capture)

Games that hide RISC OS's pointer and put it back in the middle every frame (SDL's relative
mouse, Quake 3, Doom 3) need relative movement: absolute positions undo the re-centring, so
turning stops at the window's edge.

- The apps report SocketKVM protocol version 3 (ROMs from 5.31-29). RISC OS then says when its
  pointer goes off or on (`c_pointer`) and where it is (`c_pointer_pos`), and the apps send
  `ev_mouse_rel` relative moves, which the kernel scales by the mouse speed and keeps on the
  screen.
- The mouse is captured while RISC OS's pointer is off, the window has the keyboard and the
  pointer is over RISC OS's screen. RoMac hides the Mac pointer and holds it still
  (`CGAssociateMouseAndMouseCursorPosition(false)`), sending a mouse's own counts
  (GameController's `GCMouse`, one RISC OS pixel each, with no macOS acceleration) or, for a
  trackpad, the pointer's moves. RoWin uses raw input in the same way.
- It's let go when RISC OS's pointer comes back on, the window loses the keyboard, or on ⌘
  (RoMac, pressed on its own) or Ctrl+Alt (RoWin). The host pointer then appears where RISC
  OS's is; a click on the screen captures it again, and that click isn't sent.
- While RISC OS's pointer is off and the mouse isn't captured, no positions are sent: a game
  re-centring each frame would count each one as a move.
- The integration task's `!Boot` sets `HostIntegration$PointerCapture` to 1, so a program can
  tell.
- Tests: the scripted event `SECS rel DX DY` sends a relative move (y up);
  `RUNWAY_POINTER_LOG` logs what RISC OS says about its pointer; `RUNWAY_TEST_CAPTURE` lets a
  scripted run capture.

## What RISC OS sees of the host's files

As on RISC OS on Linux, RISC OS sees a tree of its own, `IXFS:$`, not the host's whole disc:

- `IXFS:$` lists the host's useful places (`Home`, `Shared` or `Public`, the Mac's
  `Applications`, cloud drives found from the host's sync roots).
- `IXFS:$.riscos` holds `HardDisc4`, `media.NAME` (each disc on the icon bar), `drops.N.NAME`
  (files dropped or pasted from elsewhere) and the apps' own plumbing (`host`, `cmd`,
  `mediactl`). It isn't listed, but its paths work as on Linux.
- `opt.riscos` (NativeSupport and the boot file, read only), `tmp` (emptied at each start),
  `etc`, `dev`, `proc` and `run` are there for RISC OS's own programs.
- Nothing new can be made directly in `IXFS:$`, `riscos`, `riscos.media` or `riscos.drops`:
  they're the app's own and removed when it quits. A host symlink pointing out of the tree shows
  with a link icon but won't open.
- It's a view, not a sandbox: `*macOS` and `*Windows` commands still run as the user.

### File names

RISC OS names are one byte a character in RISC OS's own set (Latin-1 plus Acorn's characters
at &80-&9F); Linux takes any bytes; macOS and Windows want Unicode. The apps save RISC OS's
characters as their Unicode equivalents (`£` as £, Acorn's arrows as ⇦ ⇨ ⇩ ⇧) and give RISC OS
exactly its own bytes back (`mac/syscall.c`, `win/syscall.c`). Three of Acorn's characters
(&83, &84, &87) have no Unicode equivalent. Very rarely, a RISC OS name whose bytes happen to
spell a Unicode character outside RISC OS's set comes back shorter.

## The About box and problem reports

- **About** shows the version and commit (`0.N.M (commit)`, stamped by
  `cmake/build-info.cmake`, `+changes` when built from uncommitted work), the credits
  (`display_credits` in `engine/display.c`), and **This build**: the app's version, commit and
  build time (`build_time.c`, made at every build); Tarmac's version, commit and build time (the
  prebuilt package's `BUILD-INFO`); RISC OS's version and date from the ROM image; the RISC OS on
  Linux packages installed (`updates/installed`); and the host.
- **Report a Problem…** puts those details on the clipboard under `--`, with headings to fill
  in (`display_report_text` in `engine/display.c`), and opens the website's contact form
  (`display_report_url`): a GitHub issue would need an account.

## The log

- Each start moves the last run's log to the "previous" one first. The log begins with a
  header from the launcher: the start time (and whether it was a Restart RISC OS), the app's and
  Tarmac's versions (`runway --version`), the host system and machine, and the RISC OS on Linux
  packages installed.
- RISC OS's own output (its fd 1: the kernel's debug terminal, through HAL_DebugTX) goes in a
  line at a time, text lines only (`RUNWAY_GUEST_STDOUT=text`; `raw` passes it all through). In
  the desktop most of it is binary-looking characters. RoWin writes it to `rowin-console.log`.
- **Extended Logging** runs the engine with `--strace` and `RUNWAY_LOG_TIME=1` for the next start
  only, so every Linux system call RISC OS makes is logged with times. It stops after 1 GB
  (`RUNWAY_EXTENDED_LOG_MAX`, in MB).
- Every way the app ends writes a line, so a log that stops without one means a crash (on a Mac,
  look in `~/Library/Logs/DiagnosticReports`):
  - `runway: RoMac 0.N.M (commit …) starting, Tarmac …` at each start and restart;
  - `quitting cleanly: …`, with why (Quit, the window closed, logging out, shutting down, another
    program asked);
  - `stopped from outside by signal N … not a crash` (kill, Ctrl-C in a terminal);
  - `RISC OS exited, status N` when RISC OS ends itself; `restarting RISC OS` for Restart.

## Restart RISC OS

Restart runs the engine again in the same process (`host_restart_self`), so the launcher and the
log carry on, and the user's disc and CMOS are as RISC OS left them. The window's frame, full
screen and RISC OS's mode go with it.

## Updates

- RISC OS on Linux's releases: [tested-releases.md](tested-releases.md).
- The apps' own new versions: [app-updates.md](app-updates.md).
