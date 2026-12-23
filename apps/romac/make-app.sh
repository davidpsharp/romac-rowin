#!/bin/sh
# make-app.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Make "build-mac/RoMac.app" (RoMac: RISC OS on Mac, the macOS app of the
# Runway engine), a self-contained macOS app, and
# "build-mac/RoMac-<version>-mac-arm64.zip" to give to other Mac users.
#
#   tools/make-app.sh
#
# Inputs: ROMAC_BIN (default build-prebuilt/runway, built with
# -DTARMAC_PREBUILT from tools/package-tarmac.sh, so no Tarmac internals are
# in the app; build-mac/runway works but keeps C++ type names), assets/ (RISCOS.IMG, hd4, native/NativeSupport,ffa,
# nv.bin) and the licences. The app's executable is stripped.
#
# The app runs tools/romac from its Resources, with ~/Library/RoMac as the
# writable copy RISC OS uses (the hard disc is copied there on first run) and
# output in ~/Library/Logs/RoMac.log.
#
# Signing: ad-hoc by default, with the hardened runtime and the JIT entitlement
# (Tarmac writes code at run time). Others' Macs then need right-click > Open
# the first time. With SIGN_ID="Developer ID Application: ..." the app is
# signed for distribution; notarize the zip afterwards:
#   xcrun notarytool submit build-mac/RoMac-*.zip --keychain-profile NAME --wait
#   xcrun stapler staple "build-mac/RoMac.app"   (then make the zip again: ZIP_ONLY=1)
set -e
repo=$(cd "$(dirname "$0")/../.." && pwd)
bin=${ROMAC_BIN:-$repo/build-prebuilt/runway}
a=$repo/assets
app="$repo/build-mac/RoMac.app"
version=$(sed -n 1p "$repo/VERSION")	# set by hand for each release
zip="$repo/build-mac/RoMac-$version-mac-arm64.zip"

if [ -z "$ZIP_ONLY" ]; then
for f in "$bin" "$a/RISCOS.IMG" "$a/native/NativeSupport,ffa" "$a/nv.bin"; do
	[ -f "$f" ] || { echo "make-app: missing $f" >&2; exit 1; }
done
[ -d "$a/hd4/!Boot" ] || { echo "make-app: missing $a/hd4" >&2; exit 1; }

rm -rf "$app"
c="$app/Contents"
mkdir -p "$c/MacOS" "$c/Resources/native" "$c/Resources/Licences"

cat > "$c/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key><string>RoMac</string>
	<key>CFBundleDisplayName</key><string>RoMac</string>
	<key>CFBundleIdentifier</key><string>com.davidsharp.romac</string>
	<key>CFBundleExecutable</key><string>launch</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleIconFile</key><string>RoMac</string>
	<key>CFBundleShortVersionString</key><string>$version</string>
	<key>CFBundleVersion</key><string>$version</string>
	<key>LSMinimumSystemVersion</key><string>13.0</string>
	<key>LSArchitecturePriority</key><array><string>arm64</string></array>
	<key>NSHighResolutionCapable</key><true/>
	<key>NSNetworkVolumesUsageDescription</key><string>RISC OS shows the network drives your Mac has connected (NAS shares and other servers) on its icon bar, so you can open and save files on them.</string>
	<key>NSLocalNetworkUsageDescription</key><string>RISC OS uses your local network for file shares (LanMan98, ShareFS), printers and other computers at home.</string>
	<key>NSHumanReadableCopyright</key><string>RoMac: Copyright (c) 2026 David Sharp (davidsharp.com/romac-rowin). Tarmac: Copyright (c) 2001-2026 David Sharp. BSD-2-Clause; see Contents/Resources/Licences.</string>
</dict>
</plist>
PLIST

cat > "$c/MacOS/launch" <<'SH'
#!/bin/sh
# RoMac.app: run romac with the app's files, keeping RISC OS's writable
# copy in ~/Library/RoMac
c=$(cd "$(dirname "$0")/.." && pwd)
log="$HOME/Library/Logs/RoMac.log"
mkdir -p "$HOME/Library/Logs"
# the last run's log is kept, so starting again after a problem keeps it
[ -s "$log" ] && mv -f "$log" "$HOME/Library/Logs/RoMac.previous.log"
export ROMAC_RESOURCES="$c/Resources" ROMAC_DATA="$HOME/Library/RoMac" ROMAC_BIN="$c/MacOS/RoMac"
"$c/Resources/romac" "$@" >"$log" 2>&1
rc=$?
# (143, 130: stopped from outside, at logout or by kill: no alert)
if [ $rc -ne 0 ] && [ $rc -ne 143 ] && [ $rc -ne 130 ]; then
	msg=$(tail -n 4 "$log" | tr '"\\' "'/")
	osascript -e "display alert \"RoMac stopped (exit $rc)\" message \"$msg

The full log is in ~/Library/Logs/RoMac.log.\" as critical" >/dev/null 2>&1
fi
exit $rc
SH
chmod +x "$c/MacOS/launch"

cp "$bin" "$c/MacOS/RoMac"
strip "$c/MacOS/RoMac"
# RISC3D's player (apps/romac/risc3d), built beside runway, when there is one
r3d="$(dirname "$bin")/romac-3d"
if [ -x "$r3d" ]; then cp "$r3d" "$c/Resources/romac-3d"; strip "$c/Resources/romac-3d"; fi
n=$(strings -a "$c/MacOS/RoMac" | grep -c tarmac_core || true)
[ "$n" -eq 0 ] || echo "make-app: warning: $n Tarmac type names in the executable (not built with TARMAC_PREBUILT)" >&2
cp "$repo/apps/romac/romac" "$repo/tools/runway-update" "$repo/apps/romac/tested-releases" "$c/Resources/"
cp "$a/RISCOS.IMG" "$a/nv.bin" "$c/Resources/"
# the app's icon (apps/romac/icons: RoMac.icns, and the PNGs it was made from)
cp "$repo/apps/romac/icons/RoMac.icns" "$c/Resources/"
chmod 644 "$c/Resources/RoMac.icns"
cp "$a/native/NativeSupport,ffa" "$c/Resources/native/"
# the versions of RISC OS on Linux's packages these files are (Updates
# carries on from them); NativeBoot, from which romac makes its boot file
[ -f "$a/versions" ] && cp "$a/versions" "$c/Resources/"
[ -f "$a/native/NativeBoot,feb" ] && cp "$a/native/NativeBoot,feb" "$c/Resources/native/"
# ditto keeps the extended attributes IXFS holds file types in
ditto "$a/hd4" "$c/Resources/hd4"
# RoMac's changes to the disc (apps/romac/hd4-overlay: the !RoMac task and
# its boot task, defaults): laid over the app's disc for a first run, and kept
# for romac to lay over the user's disc at each start
ov="$repo/apps/romac/hd4-overlay"
rm -rf "$c/Resources/hd4-overlay"
ditto "$ov" "$c/Resources/hd4-overlay"
rm -f "$c/Resources/hd4-overlay/README.md"
find "$c/Resources/hd4-overlay" -name '.*' -prune -exec rm -rf {} +	# (.gitkeep: git's placeholder)
for m in always once; do [ -d "$c/Resources/hd4-overlay/$m" ] && ditto "$c/Resources/hd4-overlay/$m" "$c/Resources/hd4"; done

l="$c/Resources/Licences"
cp "$repo/LICENSE" "$l/romac-license.txt"
t=$(sed -n "s/^TARMAC_PREBUILT:PATH=//p" "$(dirname "$bin")/CMakeCache.txt" 2>/dev/null)
[ -n "$t" ] || t=$repo/third_party/tarmac
cp "$t/LICENSE" "$l/Tarmac-LICENSE.txt"
cp "$repo/third_party/riscos-linux/LICENSE" "$l/RISC-OS-on-Linux-LICENSE.txt"
cp "$repo/third_party/riscos-linux/LICENCES.md" "$l/RISC-OS-on-Linux-LICENCES.md"
r3=
[ -f "$c/Resources/romac-3d" ] && { cp "$repo/third_party/riscos-risc3d/LICENSE" "$l/RISC3D-LICENSE.txt"; r3=1; }
cat > "$l/README.txt" <<TXT
RoMac.app $version

RoMac (RISC OS on Mac) runs RISC OS on Linux's RISCOS.IMG on Apple
Silicon (BSD-2-Clause, David Sharp; see romac-license.txt), with the Tarmac ARM processor (BSD-2-Clause, David Sharp).

RISCOS.IMG, the hard disc (hd4) and NativeSupport are from RISC OS on Linux
(Andrew Youll; MIT for that project's own files) and RISC OS Open's sources
(mostly Apache-2.0); see RISC-OS-on-Linux-LICENCES.md and the hard disc's
Documents.Licences for each component's terms.
${r3:+
romac-3d, which draws RISC OS's 3D (RISC3D) with the Mac's GPU, is Andrew
Youll's rol-3d from riscos-risc3d (MIT, see RISC3D-LICENSE.txt) with
RoMac's changes for macOS.
}
Your RISC OS hard disc and CMOS settings are kept in ~/Library/RoMac;
delete that folder to start again from the app's copy. The log of the last
run is ~/Library/Logs/RoMac.log.
TXT

ent=$(mktemp /tmp/romac-ent-XXXXXX)
cat > "$ent" <<'XML'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.security.cs.allow-jit</key><true/>
</dict>
</plist>
XML
id=${SIGN_ID:--}
ts=""; [ "$id" != - ] && ts=--timestamp
codesign --force --options runtime --entitlements "$ent" $ts -s "$id" "$c/MacOS/RoMac"
[ -f "$c/Resources/romac-3d" ] && codesign --force --options runtime $ts -s "$id" "$c/Resources/romac-3d"
codesign --force --options runtime $ts -s "$id" "$app"
rm -f "$ent"
codesign --verify --strict "$app"
fi

rm -f "$zip"
ditto -c -k --keepParent "$app" "$zip"
echo "made $app ($(du -sh "$app" | cut -f1))"
echo "made $zip ($(du -h "$zip" | cut -f1))"
