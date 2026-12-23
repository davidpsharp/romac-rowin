# RoWin's changes to HardDisc4

As RoMac's (`apps/romac/hd4-overlay/README.md`): laid over the user's HardDisc4 at each
start, by `engine/win/app.c`. `always/` is replaced or merged at every start (an
application whole); `once/` items are placed once.

`!RoWin` is RoMac's `!RoMac` with its own `!Boot` (the task's name, RoWin, and the
`*Windows` command aliases). Its `!Run` and `!RunImage` are RoMac's, not kept here:
`tools/package-rowin.sh` copies them into the package's overlay, and a RoWin run from a
build folder takes them from `apps/romac/hd4-overlay`.

RoWin doesn't set `HostIntegration$PointerCapture` yet: it doesn't capture the mouse for
games, so programs keep their own workaround.
