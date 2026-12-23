#!/bin/sh
# make-manifest.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# A manifest for a new version of RoMac or RoWin (docs/developer/app-updates.md), to
# put at https://davidsharp.com/romac-rowin/romac-manifest.txt or rowin-manifest.txt:
#
#   tools/make-manifest.sh ZIP VERSION [-d DATE] [-p PAGE] -u URL [-u URL...] [-n NOTE...]
#
#   ZIP      the release's zip (build-mac/RoMac-<version>-mac-arm64.zip,
#            dist/RoWin.zip): its SHA-256 and size go in
#   VERSION  as the app's About box shows it (the repository's VERSION file)
#   -u URL   where the zip can be downloaded, best first (GitHub's release
#            asset, then davidsharp.com as the fall-back); each must be https
#   -n NOTE  a line of what's new (as many as you like)
#   -d DATE  default today; -p PAGE a page about the release
#
# The manifest goes to standard output. The app checks the SHA-256 against
# what it downloads, so make the manifest from the very zip you upload.
set -e
[ $# -ge 2 ] || { sed -n '2,17p' "$0" >&2; exit 2; }
zip=$1 version=$2
shift 2
[ -f "$zip" ] || { echo "make-manifest: no $zip" >&2; exit 1; }
case "$version" in *[!0-9.]*|'') echo "make-manifest: the version is digits and dots" >&2; exit 1 ;; esac
date=$(date +%Y-%m-%d) page= urls= notes=
nl='
'
while [ $# -gt 0 ]; do
	case "$1" in
	-u) case "$2" in https://?*) ;; *) echo "make-manifest: $2 isn't https" >&2; exit 1 ;; esac
	    urls="$urls$2$nl"; shift 2 ;;
	-n) notes="$notes$2$nl"; shift 2 ;;
	-d) date=$2; shift 2 ;;
	-p) page=$2; shift 2 ;;
	*) echo "make-manifest: what's $1?" >&2; exit 2 ;;
	esac
done
[ -n "$urls" ] || { echo "make-manifest: give at least one -u URL" >&2; exit 1; }
sum=$(shasum -a 256 "$zip" 2>/dev/null || sha256sum "$zip")
sum=${sum%% *}
size=$(wc -c < "$zip" | tr -d ' ')
echo "# $(basename "$zip"), made by tools/make-manifest.sh"
echo "version: $version"
echo "date: $date"
echo "sha256: $sum"
echo "size: $size"
printf '%s' "$notes" | while IFS= read -r l; do echo "notes: $l"; done
[ -n "$page" ] && echo "page: $page"
printf '%s' "$urls" | while IFS= read -r l; do echo "url: $l"; done
