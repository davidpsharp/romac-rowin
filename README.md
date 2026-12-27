# RoMac and RoWin: RISC OS on your Mac or Windows PC

**RoMac** and **RoWin** make RISC OS 5 a native app on the computer you already use. They run
Andrew Youll's **[RISC OS on Linux](https://github.com/adyoull/riscos-linux)**, unchanged: the
complete operating system, its desktop, applications and hard disc, running fast on the
Tarmac ARM emulator. RISC OS comes inside the download: no ROMs, no disc images, nothing to
set up, and it's online straight away.

**[Download](https://github.com/davidpsharp/romac-rowin/releases/latest)** ·
[Home page](https://davidsharp.com/romac-rowin) · [User guide](docs/user/README.md)

![RoWin on Windows 11: Quake III, the Iris browser, RiSH running PowerShell and RISC3D](docs/images/rowin-desktop.jpg)

## A native app, not an emulated machine

There's no Risc PC or Raspberry Pi emulated inside. Tarmac runs RISC OS's ARM code, and
RoMac and RoWin use RISC OS on Linux to hand RISC OS's requests straight to macOS or Windows.
So RISC OS uses your computer's own storage, network, cloud drives and graphics card.

## Deep integration

- **Drag and drop, copy and paste**, both ways, with RISC OS file types kept.
- **Retina resolution:** RISC OS uses every pixel of a high-DPI screen, for an incredibly sharp
  desktop.
- **Your files and drives:** home folder, iCloud, OneDrive, Google Drive and Dropbox in the
  Filer; USB sticks, SD cards and network shares on the icon bar.
- **Networking that just works:** your Wi-Fi or Ethernet, exactly as it is.
- **3D on your GPU** through RISC3D, for programs that use OpenGL.
- **RiSH:** your Mac's or PC's terminal in a RISC OS window, and `*macOS` / `*Windows` to run
  a host command from RISC OS.
- **A first-class window:** resize it and the desktop resizes to match; full screen; sharp
  on Retina and high-DPI displays.
- **Your peripherals:** keyboard, mouse, trackpad, speakers, external drives and USB game
  pads, with no drivers to find.

![RoMac: Ovation Pro, !Reel, RiSH and the Mac's cloud drives in the Filer](docs/images/romac-desktop.webp)

## Get started

| | RoMac | RoWin |
|---|---|---|
| Needs | Apple Silicon Mac, macOS 13 or later | x86-64 PC (Intel or AMD), Windows 10 (1803+) or 11 |
| Install | Unzip, drag to Applications | Unzip somewhere you can write to (not Program Files), run `RoWin.exe` |
| First open | System Settings → Privacy & Security → **Open Anyway** | SmartScreen: **More info** → **Run anyway** |

There's also an experimental RoWin for Windows 11 on Arm PCs, tested so far only in a virtual machine.

Neither app is signed with a paid certificate yet, hence the one-time check. Problems?
**Help → Report a Problem…** in either app.

## Built on RISC OS on Linux

RoMac and RoWin run RISC OS on Linux unchanged and with Andrew Youll's blessing: the same ROM
image, hard disc, updates and 3D, on macOS and Windows. It builds on Timothy Baldwin's port of
RISC OS to Linux.

**A separate product:** RoMac and RoWin are made by David Sharp and aren't supported by
Andrew Youll or the RISC OS on Linux project. Please send problems to David, through
**Help → Report a Problem…**, the [contact form](https://davidsharp.com/contact/) or GitHub
issues.

| Part | By | Licence |
|---|---|---|
| RISC OS 5 | Acorn; RISC OS Developments; RISC OS Open and contributors | Apache-2.0 |
| RISC OS on Linux, RISC3D | Andrew Youll | MIT (components' own licences) |
| Tarmac | David Sharp | BSD-2-Clause |
| RoMac and RoWin | David Sharp | BSD-2-Clause ([LICENSE](LICENSE)) |

**Developers:** how it works and how to build it: [developer docs](docs/developer/README.md).
