# RoMac's changes to HardDisc4

`assets/hd4` is RISC OS on Linux's HardDisc4 exactly as released (the
riscos-harddisc package). RoMac's changes to it live here instead, so a newer
disc can be dropped in, by us or by a user's Configure → Updates, and the
changes still apply. `apps/romac/romac` lays them over the user's disc at each
start; `make-app.sh` also lays them over the app's own copy, for a first run.

Each folder mirrors the disc: `always/!Boot/Resources/!RoMac` becomes
`HardDisc4.!Boot.Resources.!RoMac`. Use RISC OS names as IXFS stores them
(`,xxx` for the file type, `/` in a RISC OS name as `.` here); copy files with
`ditto` or the Finder so extended attributes are kept. Names starting with `.`
are ignored.

- `always/`: RoMac's own files (the `!RoMac` task and its boot task). `!RoMac`'s `!Run` and `!RunImage`
  are host-neutral: RoWin's copy (`!RoWin`) differs only in `!Boot`, which sets the task's name
  (`HostIntegration$Name`) and the host command's aliases (`*macOS`, `*Windows`). RoWin
  shares them: its overlay (`apps/rowin/hd4-overlay`) has only `!RoWin`'s `!Boot`, and
  takes `!Run` and `!RunImage` from here, so a change to them reaches both apps.
  Replaced at every start, so fixes reach existing users. An application
  (a `!` folder other than `!Boot`) is replaced whole; other folders, `!Boot`
  included, are merged.
- `once/`: defaults a user may change (a Choices file, an extra application).
  Each is copied once, where the disc has nothing of that name, and noted in
  the data folder's `hd4-overlay-done`; after that it's left alone, so a
  user's changes are kept and what they delete stays deleted. A new item added
  here in a later RoMac reaches existing users at their next start.
  - `!Boot.Choices.Boot.PreDesk.NoBanner`: a module (made by
    `tools/make-nobanner.py`) that claims Service_DesktopWelcome, so the desktop
    starts without RISC OS 5's welcome banner. Deleting it brings the banner
    back. RoWin's package takes it from here too.

Anything in `always/` must still work under RISC OS on Linux, or do nothing
there: the `!RoMac` task does nothing unless RoMac made `IXFS:$.riscos.host`.

PackMan's sources (`!Boot.Choices.PackMan.Sources`) are merged, not replaced:
`apps/romac/romac` (RoWin: `packman_source` in `engine/win/app.c`) adds
`pkg https://davidsharp.com/riscos/pkg` to the user's own list once, noted in
`hd4-overlay-done` as `packman-source ...`, so a source the user removes stays
removed.
