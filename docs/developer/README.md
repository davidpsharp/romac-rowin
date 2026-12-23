# RoMac and RoWin developer documentation

For people building, changing or studying RoMac and RoWin. Using the apps is covered in the
[user guide](../user/README.md).

| Page | What's in it |
|---|---|
| [How it works](how-it-works.md) | The parts, how RISC OS on Linux runs without Linux, what each app does in place of Linux's helpers, the clean-room approach, naming |
| [Building](building.md) | Building and packaging RoMac and RoWin, running development builds, tests, signing |
| [Inside the apps](app-internals.md) | Settings and where they're kept, the screen, pointer capture, the file tree, the About box, problem reports and the log |
| [RISC3D](risc3d.md) | 3D on the Mac's and the PC's GPU: Andy Youll's player and each app's changes to it |
| [Tested releases](tested-releases.md) | How RISC OS on Linux updates are limited to tested releases, and moving to a new one |
| [App updates](app-updates.md) | How the apps update themselves: the manifest, the checks, publishing a release |
| [Prebuilt Tarmac](prebuilt-tarmac.md) | Building against Tarmac as a binary library |

## The source

| Folder | What |
|---|---|
| `engine/` | The shared engine (Runway): the Linux system calls, signals, threads, memory, and the parts both apps share |
| `engine/mac/` | The macOS side of the engine |
| `engine/win/` | The Windows side, including RoWin's window and launcher |
| `engine/linux/` | A Linux host, for testing the engine against RISC OS on Linux on real Linux |
| `apps/romac/` | RoMac's window (`macwin.m`), launcher (`romac`), packaging (`make-app.sh`), RISC3D changes and HardDisc4 overlay |
| `apps/rowin/` | RoWin's resources, RISC3D changes and HardDisc4 overlay |
| `prebuilt/` | Tarmac as a binary library, for macOS and Windows |
| `third_party/riscos-risc3d/` | The part of Andrew Youll's RISC3D the 3D players are built from (see its `ORIGIN`) |
| `tests/` | Scripted tests for both apps |
| `tools/` | Packaging and maintenance scripts |
