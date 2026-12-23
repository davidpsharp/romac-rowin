# RISC OS on Linux updates: tested releases only

!Configure's Updates (through `tools/runway-update`) offers only the RISC OS on Linux releases
the apps have been tested with, as agreed with Andrew Youll: the ROM, riscos-support
(NativeSupport) and HardDisc4. RoMac and RoWin share the list.

- The list is `apps/romac/tested-releases`: `PACKAGE VERSION SHA256 URL` lines. Each app
  carries a copy, and each check also fetches the latest from the public packages repository
  (`tested-releases` on the main branch of github.com/davidpsharp/romac-packages), so a newly
  tested release needs no new app. A package is offered only at its tested version, never one
  in between or newer, and what's downloaded must have the tested SHA-256.
- Andy's repository keeps only the newest two builds of each package, and its published branch
  keeps no history, so older .debs are gone for good. Each tested build is therefore kept as a
  download from a release of romac-packages (the URL), used once Andy's repository has moved on.
  The URL can name the .deb, or only the part the apps use (`NAME.IMG`, a zip of `native/`, a
  zip of `hd4/`), as the `baseline-2026-11-16` release does.
- Archive at the moment of testing: a package can vanish from Andy's repository within days.
  `tools/keep-rol-packages` copies each new build to romac-packages as soon as it's published.
- Testers can lift the limit with **Settings → Allow Untested RISC OS Updates**
  (`AllowUntestedUpdates`), or `RUNWAY_ALLOW_UNTESTED=1` for one run.

## Moving to a new release

1. In a test data folder, allow untested updates, update, and test both apps.
2. `tools/runway-update DATA pin https://github.com/davidpsharp/romac-packages/releases/download/TAG`
   writes the new lines.
3. Upload the three .debs (from the folder's `updates/cache` or Andy's pool) to a new release
   TAG of romac-packages, and keep a local copy.
4. Put the new lines in both `apps/romac/tested-releases` and romac-packages' `tested-releases`.
