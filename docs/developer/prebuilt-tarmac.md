# Building Runway against a binary Tarmac

Runway uses Tarmac only through its C API, `tarmac.h`. So Runway's source can be shared
on its own, with Tarmac supplied as a stripped binary library.

## Making the package (whoever has Tarmac's source)

```
tools/package-tarmac.sh [TARMAC_SOURCE] [OUT_DIR]
```

This builds Tarmac in Release with no run-time type information, then makes
`prebuilt/tarmac-<os>-<arch>/` holding:

- `include/tarmac.h`;
- `lib/libtarmac.a`, a single object file. Only the `tarmac_*` API functions are global.
  Every other name is localised and stripped, or renamed to something meaningless (`t123`).
  Debug information is removed, and on Linux the per-function sections are merged;
- `LICENSE`, Tarmac's licence, which must go with the binary;
- `BUILD-INFO`: Tarmac's version, branch and commit, for matching bug reports.

The package is kept in git under `prebuilt/` (Tarmac's source isn't: `third_party/` is
ignored). After packaging a new Tarmac, commit `prebuilt/` with the Tarmac commit in the
message. A clone of Runway alone, with no `third_party/tarmac`, builds against the
package for its host automatically (cross-compiling, for the target). There are three:
`darwin-arm64` (RoMac), `windows-x86_64` (RoWin, made in MSYS2's MINGW64 shell) and
`windows-arm64` (RoWin for Windows on Arm, cross-built with llvm-mingw). A Linux `linux-aarch64`
package would be made on the Pi the same way.

Run the script once on each platform you ship for. On Windows the objects are PE, where
`ld -r` keeps references between Tarmac's own objects as references, so its internal
names can't be made local as on macOS and Linux: they stay global, each renamed to a
meaningless `__tm_N`, and the COMDAT sections named after functions are renamed too.
For a source copied to the PC without git, give its details:
`TARMAC_DESCRIBE=v0.3.0-243-g5989208 TARMAC_COMMIT=<full hash> TARMAC_BRANCH=HEAD`.

## Building Runway with it

```
cmake -S . -B build-prebuilt -DTARMAC_PREBUILT=/path/to/prebuilt/tarmac-darwin-arm64
cmake --build build-prebuilt
```

Without `TARMAC_PREBUILT`, Runway builds Tarmac from `third_party/tarmac`, as before.

At startup, Runway checks that the library's `tarmac_version()` matches the `tarmac.h` it
was compiled with, and stops if not. The two must come from the same package, because
structures such as `tarmac_user_state` take their layout from the header.

## Debugging

People with only the binary can debug Runway fully, but Tarmac shows as unnamed code.
Profiles and crash reports from them show only Tarmac's API functions, so ask for a
reproduction (the image, the command line, `--strace` output) rather than a stack trace.
Anyone who has Tarmac's source builds without `TARMAC_PREBUILT` and keeps full symbols.

The stripped package runs ROBench at the same speed as the source
build, within ROBench's run-to-run spread, on macOS and Linux.
