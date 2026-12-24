# New versions of RoMac and RoWin

RoMac and RoWin can update themselves. This is separate from Configure's Updates, which installs
RISC OS on Linux's own packages.

## What the user sees

- **At the start.** About four seconds after starting, the app reads its manifest:
  - RoMac: `https://davidsharp.com/romac-rowin/romac-manifest.txt`
  - RoWin: `https://davidsharp.com/romac-rowin/rowin-manifest.txt`
  - RoWin for Windows on Arm: `https://davidsharp.com/romac-rowin/rowin-arm64-manifest.txt` (its
    own, so it's never offered the x64 zip)

  It does this only while the setting is on, which it is unless the user turns it off.
- **The setting.** It's called *Check for New Versions at Start* and can be changed in either of
  two places, which stay in step:
  - the Settings menu;
  - the About box's check box, *Check for new versions when RoMac starts* (or RoWin).
- **Any time.** RoMac > *Check for a New Version…* (RoWin: Help > *Check for a New Version…*)
  checks straight away. A manual check also says when the app is up to date or the check
  failed. A check at the start says nothing unless there's something new.
- **The offer.** When the manifest's version is newer than the running one, the app shows the
  version, its date and the notes. It offers:
  - *Download and Restart*;
  - *Not Now*;
  - *Skip This Version*: that version isn't offered again at the start, but a manual check
    still shows it.

  The same message has the start setting's check box.
- **The download.** Progress shows in the window's subtitle (RoWin: the title). The download is
  then checked as described below.
- **Ready.** Two choices:
  - *Restart Now*: RoMac and RISC OS start again in the new version, as Restart RISC OS does.
    The window keeps its place.
  - *When I Quit*: the new copy goes in place when the app quits, or at the next restart of
    RISC OS.
- **Can't update in place.** The offer's button becomes *Open Download Page* (the manifest's
  `page`, else the first `url`) when the app can't replace itself:
  - RoMac running outside its app, from a folder it can't write, or translocated by macOS
    (opened straight from Downloads without being moved);
  - RoWin in a folder it can't write, such as Program Files.

## The manifest

The manifest is plain UTF-8 text, one `key: value` per line. Lines starting `#` and keys the app
doesn't know are skipped, so later versions can add keys without breaking older apps.

```
version: 0.1.340
date: 2026-11-30
sha256: 3f5c…e1
size: 210411520
notes: Screenshots with Command-S, saved in HardDisc4.Screenshots.
notes: The mouse in games follows the mouse itself.
page: https://davidsharp.com/romac-rowin
url: https://github.com/davidpsharp/romac-rowin/releases/download/v0.1.340/RoMac-0.1.340-mac-arm64.zip
url: https://davidsharp.com/romac-rowin/RoMac-0.1.340-mac-arm64.zip
```

| Key | |
|---|---|
| `version` | Needed. Digits and dots, compared part by part (0.1.9 < 0.1.10). |
| `sha256` | Needed. The zip's SHA-256, 64 hex digits. |
| `url` | At least one is needed, and up to eight. They're tried in order: put GitHub first and davidsharp.com after it as the fall-back. A url that isn't https is skipped. |
| `size` | Bytes, for the progress figure. |
| `date`, `notes` | Shown in the offer. Each `notes` line is a line of the text. |
| `page` | Opened when the app can't update in place. |

`tools/make-manifest.sh ZIP VERSION -n NOTE… -u URL…` writes a manifest from the zip itself.

## Publishing a release

1. Make the zip.
   - RoMac: `apps/romac/make-app.sh` gives `build-mac/RoMac-<version>-mac-arm64.zip`. Sign it
     with the same identity as the copies already out: RoMac checks that the new app has the
     same signer.
   - RoWin: `tools/package-rowin.sh` gives `dist/RoWin.zip`. Rename it with its version so
     each release's URL differs.
2. Upload the zip to the GitHub release and to davidsharp.com/romac-rowin.
3. Run `tools/make-manifest.sh` on that same zip and upload the manifest, last of all.

**GitHub is a problem while davidpsharp/RoMac is private.** Release downloads from a private
repository need a login, so the app's download from GitHub fails and it falls back to
davidsharp.com, which works. To download from GitHub, the releases have to be in a public
repository; a releases-only one would do.

## The checks

- **The manifest** comes over https only, and so do the downloads.
- **The download** must have the manifest's SHA-256. If a URL fails or gives a different file,
  the next URL is tried.
- **RoMac** unpacks the zip with `ditto` into a folder on the same disc as the app. The new app
  must:
  - have this copy's bundle id;
  - have the manifest's version as its `CFBundleShortVersionString`;
  - have a valid code signature (strict, nested code included);
  - meet this copy's designated requirement (same signer), unless this copy is signed ad hoc.

  For a Developer ID build, that means a compromised website can't install anything not signed
  by the same developer.
- **RoWin** unpacks with Windows's `tar.exe` into `RoWin-update` inside its own folder. The zip
  must hold `RoWin.exe`, at the top or one folder down. RoWin isn't code-signed, so the https
  manifest and its SHA-256 are the only checks.

## Putting it in place

- **RoMac:** one `replaceItemAtURL` of the app bundle, as it quits. A restart then runs the
  launcher, which is now the new app's.
- **RoWin:** each thing at the top of the new copy (`RoWin.exe`, `resources`, `Licences`)
  replaces the old one, once RoWin has ended its 3D players (they run from `resources`, which
  Windows can't rename while they do):
  - The old one is first renamed `NAME.rowin-old`. Windows can rename a running `.exe` but not
    replace it.
  - If any step fails, everything goes back as it was.
  - The next start deletes the `.rowin-old` files and `RoWin-update`.

## The same version twice

An update is only right if the new copy really is the version the manifest offered. Otherwise
the next start is offered it again, updates again, and so on for ever.
- **RoMac** checks this before anything goes in place: the downloaded app's
  `CFBundleShortVersionString` must be the manifest's version.
- **RoWin.exe** carries no version to check. RoWin keeps the version it put in place
  (`PutInPlace` in `HKEY_CURRENT_USER\Software\RoWin`). A start that is still older than that
  version isn't offered it again; Check for a New Version still offers it.

## Testing before a release

Two settings let a test copy update itself from local files with no questions asked:

- `RUNWAY_UPDATE_MANIFEST=file:///path/manifest.txt` replaces the manifest's address. It also
  allows `file:` and `http:` URLs, and makes the check run in scripted (`RUNWAY_EVENTS`) runs.
- `RUNWAY_UPDATE_AUTO=1` answers every question with its first button and logs it.

The log lines all start `update:`.

