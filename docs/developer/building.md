# Building RoMac and RoWin

Both apps build from this repository with CMake and Ninja. Tarmac comes as a prebuilt library
in `prebuilt/` for each platform ([prebuilt-tarmac.md](prebuilt-tarmac.md)), so no Tarmac
source is needed.

The RISC OS image and hard disc aren't in this repository. Put RISC OS on Linux's
`RISCOS.IMG`, `hd4/` (with RISC OS file types as `,xxx` names), `native/NativeSupport,ffa`,
`native/NativeBoot,feb`, `nv.bin` and `versions` in `assets/`, and RISC OS on Linux's
`LICENSE` and `LICENCES.md` (from github.com/adyoull/riscos-linux) in
`third_party/riscos-linux/`: both apps ship them with RISC OS.

## RoMac (on an Apple Silicon Mac)

Needs Xcode's command-line tools, CMake, Ninja and Python 3 (for RISC3D's generator).

```
cmake -S . -B build-prebuilt -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-prebuilt
apps/romac/make-app.sh
```

This makes `build-mac/RoMac.app` and `build-mac/RoMac-<version>-mac-arm64.zip`.

## RoWin (on a Windows PC)

Needs MSYS2 with its MINGW64 environment: `mingw-w64-x86_64-gcc`, `-cmake`, `-ninja` and
Python 3. Run these in the MINGW64 shell:

```
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build-win
tools/package-rowin.sh
```

This makes `dist/RoWin` (`RoWin.exe`, `resources\` with `rowin-3d.exe` in it, and `Licences\`) and
`dist/RoWin.zip`. A PC without Python can be given RISC3D's generated command tables, made
elsewhere by `proto/gen.py`, with `-DROWIN_R3D_GEN=DIR`.

## RoWin for Windows on Arm (cross-built on a Mac)

Needs [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (RoWin 0.2.1 used release 20261202,
the `ucrt-macos-universal` download), CMake, Ninja, Python 3 and `zip`. Set `LLVM_MINGW` to
llvm-mingw's folder, then:

```
cmake -S . -B build-winarm64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/windows-arm64.cmake -DLLVM_MINGW="$LLVM_MINGW"
cmake --build build-winarm64
B=build-winarm64 ARCH=arm64 STRIP="$LLVM_MINGW/bin/llvm-strip" tools/package-rowin.sh
```

This uses `prebuilt/tarmac-windows-arm64` and makes the same `dist/RoWin` and `dist/RoWin.zip`
as above, for ARM64 Windows.

## What each package holds

| | RoMac.app | RoWin folder |
|---|---|---|
| The program (the engine, with Tarmac linked in, stripped) | `Contents/MacOS/RoMac`, signed with the hardened runtime and the JIT entitlement | `RoWin.exe` |
| The launcher | `Contents/MacOS/launch` and `Contents/Resources/romac` (a shell script) | Inside `RoWin.exe` (`engine/win/app.c`) |
| RISC3D's player | `Contents/Resources/romac-3d` | `resources\rowin-3d.exe` |
| RISC OS, its hard disc, NativeSupport, the starting CMOS | `Contents/Resources/` | `resources\` |
| The changes laid over HardDisc4 (the integration task, boot files) | `Contents/Resources/hd4-overlay`, from `apps/romac/hd4-overlay` | `resources\hd4-overlay`, from `apps/rowin/hd4-overlay` |
| The tested RISC OS on Linux releases | `Contents/Resources/tested-releases` | `resources\tested-releases` |
| The licences | `Contents/Resources/Licences/` | `Licences\` |

RISC OS can't use the app's own folder (RoMac's path has a `.` and a space, and neither may be
written to), so the first start copies the hard disc to the user's data folder
(`~/Library/RoMac`, `%LOCALAPPDATA%\RoWin`). Later starts refresh the image and NativeSupport
there whenever the app's copies differ, and lay the overlay over HardDisc4: `always/` at every
start, `once/` the first time.

## Running a development build

**RoMac.** Each macOS build also makes `dev/RoMac.app` in its build folder
(`cmake/dev-app.cmake`), so a development build shows as RoMac in the Dock, Activity Monitor and
crash reports. Its `Contents/MacOS/RoMac` is a hard link to the build's `runway`. With
`-DROMAC_DEV_DSYM=ON` the debug symbols go to `dev/RoMac.app.dSYM`, where lldb and crash
reports find them. A build run outside the app is still called RoMac in the menu bar and
shares the app's settings (`apps/romac/Info-unbundled.plist`). Run it with the launcher,
pointing at a data folder:

```
ROMAC_DATA=$HOME/Library/RoMac-dev ROMAC_RESOURCES=$PWD/build-mac/RoMac.app/Contents/Resources \
ROMAC_BIN=$PWD/build-prebuilt/dev/RoMac.app/Contents/MacOS/RoMac apps/romac/romac
```

**RoWin.** `build-win/RoWin.exe` runs from the build folder, finding `assets/` and
`apps/rowin/hd4-overlay` beside it; `RUNWAY_DATA` chooses another data folder. `build-win/runway.exe`
is the same program with a console, for tests.

## Tests

`tests/` holds scripted tests for both apps (`*-mac.sh`, `*-win.sh`). They run the app with a
throwaway data folder and a script of events (`RUNWAY_EVENTS`: clicks, keys, screenshots), and
compare screenshots or logs. `tests/robench.sh` and `tests/robench-win.sh` run ROBench.

## Signing

Releases are unsigned for now: RoMac is signed ad hoc and RoWin isn't signed, and the README
tells users how to open them the first time.

To sign RoMac with a Developer ID and notarize it:

```
SIGN_ID="Developer ID Application: NAME (TEAM)" apps/romac/make-app.sh
xcrun notarytool submit build-mac/RoMac-*.zip --keychain-profile PROFILE --wait
xcrun stapler staple "build-mac/RoMac.app"
ZIP_ONLY=1 apps/romac/make-app.sh                  # zip the stapled app again
```
