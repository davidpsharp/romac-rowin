#!/bin/sh
# package-rowin.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin's package: dist/RoWin (RoWin.exe, resources\ and Licences\) and
# dist/RoWin.zip, to copy to a PC and run (RoWin keeps its own files in
# %LOCALAPPDATA%\RoWin). Run in MSYS2 MINGW64 from the repo root after
# building build-win (ninja -C build-win). A = the RISC OS files (default
# assets: RISCOS.IMG, nv.bin, hd4 with ,xxx file types, native).
# For Windows on Arm, cross-built on a Mac (docs/developer/building.md):
#   B=build-winarm64 ARCH=arm64 STRIP=$LLVM_MINGW/bin/llvm-strip tools/package-rowin.sh
# B: the build folder; ARCH: x86_64 or arm64 (which Tarmac package's
# licence); STRIP: the strip for the target. Without PowerShell (on a Mac),
# zip makes dist/RoWin.zip.
set -e
repo=$(pwd)
a=${A:-$repo/assets}
b=${B:-build-win}
arch=${ARCH:-x86_64}
strip=${STRIP:-strip}
d=$repo/dist/RoWin
if [ -d "$repo/dist" ]; then rm -r "$repo/dist"; fi
mkdir -p "$d/resources/native" "$d/Licences"
cp "$b/RoWin.exe" "$d/"
"$strip" "$d/RoWin.exe"
# RISC3D's player (Andy Youll's rol-3d for Windows, win/risc3d.c starts it),
# in resources\ so RoWin.exe is the only program at the top
cp "$b/rowin-3d.exe" "$d/resources/"
"$strip" "$d/resources/rowin-3d.exe"
cp "$a/RISCOS.IMG" "$a/nv.bin" "$d/resources/"
# what they are (RoWin's Configure's Updates installs newer ones), and the
# RISC OS on Linux releases Updates offers (shared with RoMac)
cp "$a/versions" "$d/resources/"
cp apps/romac/tested-releases "$d/resources/"
cp "$a/native/NativeSupport,ffa" "$a/native/NativeBoot,feb" "$d/resources/native/"
cp -r "$a/hd4" "$d/resources/hd4"
# RoWin's changes to HardDisc4, laid over it at each start (win/app.c):
# apps/rowin's, with !RoWin's !Run and !RunImage from RoMac's !RoMac
cp -r apps/rowin/hd4-overlay "$d/resources/hd4-overlay"
rm -f "$d/resources/hd4-overlay/README.md" "$d/resources/hd4-overlay/once/.gitkeep"
cp "apps/romac/hd4-overlay/always/!Boot/Resources/!RoMac/!Run,feb" \
   "apps/romac/hd4-overlay/always/!Boot/Resources/!RoMac/!RunImage,ffb" \
   "$d/resources/hd4-overlay/always/!Boot/Resources/!RoWin/"
# RoMac's StrictHW (strict hardware mode's RISC OS side) and ShareNote (why a second
# RoWin has no shared discs), shared the same way
mkdir -p "$d/resources/hd4-overlay/always/!Boot/Choices/Boot/PreDesk"
cp -r "apps/romac/hd4-overlay/always/!Boot/Choices/Boot/PreDesk/StrictHW" \
   "apps/romac/hd4-overlay/always/!Boot/Choices/Boot/PreDesk/ShareNote" \
   "$d/resources/hd4-overlay/always/!Boot/Choices/Boot/PreDesk/"
# and RoMac's NoBanner (no start-up banner), shared the same way
mkdir -p "$d/resources/hd4-overlay/once/!Boot/Choices/Boot/PreDesk"
cp "apps/romac/hd4-overlay/once/!Boot/Choices/Boot/PreDesk/NoBanner,ffa" \
   "$d/resources/hd4-overlay/once/!Boot/Choices/Boot/PreDesk/"
l=$d/Licences
cp LICENSE "$l/rowin-license.txt"
# (Tarmac's source, or the binary package built against without it)
if [ -f third_party/tarmac/LICENSE ]; then cp third_party/tarmac/LICENSE "$l/Tarmac-LICENSE.txt"
else cp "prebuilt/tarmac-windows-$arch/LICENSE" "$l/Tarmac-LICENSE.txt"; fi
cp third_party/riscos-risc3d/LICENSE "$l/RISC3D-LICENSE.txt"
# RISC OS on Linux's licences go with RISC OS: no package without them
cp third_party/riscos-linux/LICENSE "$l/RISC-OS-on-Linux-LICENSE.txt"
cp third_party/riscos-linux/LICENCES.md "$l/RISC-OS-on-Linux-LICENCES.md"
v=$(git describe --always --dirty 2>/dev/null || sed -n 's/.*RUNWAY_COMMIT "\(.*\)".*/\1/p' "$b/build_info.h")
cat > "$l/README.txt" <<TXT
RoWin ($v)
RoWin (RISC OS on Windows) runs RISC OS on Linux's RISCOS.IMG on Windows,
with the Tarmac ARM processor (BSD-2-Clause, David Sharp). RoWin's own
code is BSD-2-Clause, David Sharp (rowin-license.txt).

RISC OS on Linux (RISCOS.IMG, the native files and HardDisc4) is Andrew
Youll's release of RISC OS Open's sources and Timothy Baldwin's Linux port:
Apache-2.0 and each component's own licence (RISC-OS-on-Linux-LICENCES.md).

resources\rowin-3d.exe is Andrew Youll's rol-3d, RISC3D's renderer (MIT,
RISC3D-LICENSE.txt), with RoWin's changes for Windows (BSD-2-Clause).
TXT
cat > "$d/ReadMe.txt" <<TXT
RoWin: RISC OS on Windows

RoWin isn't code-signed, so the first time Windows SmartScreen may say
"Windows protected your PC": click More info, then Run anyway.

Double-click RoWin.exe. The first start copies HardDisc4 into
%LOCALAPPDATA%\\RoWin, where RISC OS keeps its files and settings; later
starts use that copy. RoWin's log is rowin.log in the same folder.

Mouse: left Select, middle (the wheel's click) Menu, right Adjust; a
back or forward button is Menu too. If a mouse's own software (such as
Evoluent's Mouse Manager) sends a button as a left click, set that button
to Middle Click there to use it as Menu. Closing the window asks
first, as RISC OS stops at once (use Shutdown from the Task Manager menu
to close applications first).

Alt+Enter, or View > Full Screen, switches between a window and the whole
screen. RoWin remembers the window's place and size. The status bar under
RISC OS's screen shows how fast it's running (View > Show Status Bar).

The clipboard is shared: text copied in Windows pastes into RISC OS with
Ctrl+V, and text copied in RISC OS pastes into Windows. An image copied in
Windows pastes as a sprite or a PNG; copied files paste into a Filer window.
Drag files, links, images or text from Windows onto RISC OS, and drag files
from RISC OS's Filer or a save box out onto the Explorer or the desktop.

The PC's drives (C:, USB sticks, cards, network drives) appear on RISC OS's
icon bar, with Open, Free and Eject in their menus.

RISC OS programs that draw with OpenGL through RISC3D (TORCS, ClassiCube)
draw with the PC's graphics card. The hard disc comes with !RISC3D and
!MesaLibs in !Boot.Resources; keep them up to date with PackMan, and add
!SharedLibs if a game's instructions ask for it.

RiSH (Apps) is a terminal for Windows commands, and *Windows (or *Linux)
runs one from RISC OS. Settings > RiSH Shell chooses PowerShell or Command
Prompt.

Settings > Strict Hardware Mode is for people writing or porting RISC OS
programs: RISC OS then stops a program wherever RISC OS 5 on a Raspberry
Pi or other ARM board would (unaligned loads and stores, code run from
memory that isn't executable, changed code run before the program says it
changed it), so those bugs are found before they crash someone's Pi. It's
off by default because RoWin's job for most people is to run software,
much of it old and unmaintained: code that a Pi stops but RoWin runs is a
bug only its author can fix, and anyone else would rather it ran. It takes
effect when RISC OS restarts; the title bar says "Strict Hardware" while
it's on. Passing in it doesn't promise a program works on a Pi (timing,
memory layout and graphics differ), so test there before a release too.
TXT
rm -f "$repo/dist/RoWin.zip"
if command -v powershell >/dev/null 2>&1; then
	(cd "$repo/dist" && powershell -NoProfile -Command "Compress-Archive -Path RoWin -DestinationPath RoWin.zip" )
else
	(cd "$repo/dist" && zip -qr -X RoWin.zip RoWin)
fi
ls -la "$repo/dist"
du -sh "$d"
