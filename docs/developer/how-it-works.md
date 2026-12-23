# How RoMac and RoWin work

## The parts

```
 ┌──────────────────────────────────────────────────────────────┐
 │ RISC OS on Linux (Andrew Youll; RISC OS Open's sources)      │
 │   RISCOS.IMG, HardDisc4, NativeSupport, IXFS, SCSILinux,     │  unchanged
 │   LinuxAudio, !DiscIcon, !Updates, Linux3D ...               │
 │   a 32-bit ARM Linux program                                 │
 ├──────────────────────────────────────────────────────────────┤
 │ Tarmac (David Sharp): runs the 32-bit ARM code               │
 │   translated to AArch64 or x86-64 code                       │
 ├──────────────────────────────────────────────────────────────┤
 │ The engine, Runway (David Sharp): stands in for the Linux    │
 │   kernel: the 32-bit ARM Linux system calls, signals,        │
 │   threads, memory, seccomp, /proc                            │
 ├───────────────────┬────────────────────┬─────────────────────┤
 │ On Linux:         │ On macOS (RoMac):  │ On Windows (RoWin): │
 │ the calls go to   │ the calls are done │ the calls are done  │
 │ the real kernel;  │ with macOS's; the  │ with Windows's; the │
 │ RISC OS on        │ app also does the  │ app also does the   │
 │ Linux's helpers   │ helpers' jobs, and │ helpers' jobs, and  │
 │ do the rest       │ the Mac            │ the Windows         │
 │                   │ integration        │ integration         │
 └───────────────────┴────────────────────┴─────────────────────┘
```

RoMac and RoWin are one engine with two front ends. The engine, in `engine/`, is shared;
`engine/*_darwin.c` and `apps/romac/` are the Mac's side, `engine/win/` and `apps/rowin/`
Windows's.

## What it does

RISC OS on Linux runs RISC OS as a normal user program. On a machine whose processor can run
32-bit ARM code it runs directly; NativeSupport handles the few things that need help. On
machines without AArch32 (Apple Silicon, newer Arm cores) or with no ARM at all (x86-64 PCs),
something has to run the ARM code.

The answer here is user-mode only:

- **Tarmac** translates the image's ARM code to native code (AArch64 on a Mac, x86-64 on a
  PC) as it runs, block by block, and keeps it cached.
- **The engine** loads `RISCOS.IMG` as Linux would, and answers each Linux system call it makes:
  memory mapping, files, sockets, timers, signals, threads, futexes, epoll and so on, with the
  32-bit ARM layouts. RISC OS's own SWIs stay inside RISC OS.
- So nothing below RISC OS is emulated: no Linux kernel, no hardware model, no virtual machine.

### On Linux

On an AArch64 Linux machine, the engine passes nearly every system call straight to the real
kernel, and RISC OS on Linux's own helpers (rol-fb, sound, discs) run as they normally would.
It's a thin layer. Tested on a Raspberry Pi 5 with Raspberry Pi OS's standard 16 KB page
kernel, where the image can't run natively: it boots to the desktop. This build is for
development and testing.

### On macOS and Windows

There is no Linux underneath, so the apps do more:

- **The kernel's part.** Each Linux call is carried out with the host's own: errno values,
  flags and structure layouts converted; on the Mac, epoll from kqueue, memfd from temporary
  files and futexes from condition variables, and 4 KB guest pages packed onto macOS's 16 KB
  pages; on Windows, the same calls built on Win32 (memory sections, events, waits).
- **The helpers' parts.** RISC OS on Linux's helpers talk to RISC OS through files, FIFOs and
  sockets, so the apps serve the same ones and RISC OS's side needs no change:

| On Linux (RISC OS on Linux) | RoMac | RoWin |
|---|---|---|
| rol-fb's SocketKVM display, keyboard and mouse | A native Mac window speaking the same protocol: Retina full screen, window resizing as mode changes, trackpad scrolling, keyboard LEDs | A Win32 window speaking the same protocol, with DPI scaling, full screen and keyboard LEDs |
| rol-snd playing LinuxAudio's FIFO | The same FIFO, played through CoreAudio | The same FIFO, played through WASAPI |
| rol-usbd and rol-discd: USB discs, SD cards, FileCore discs for SCSILinux | Volumes the Finder mounts on the icon bar through !DiscIcon; FileCore discs, images and RISC OS Pi cards given to SCSILinux | Windows's drives and network shares on the icon bar; FileCore discs and images given to SCSILinux |
| LinuxNet's status file | Filled in from macOS's network settings | Filled in from Windows's network settings |
| rol-cmd (`*Linux`, terminals) | Commands run on macOS as the user, with a pty for terminal jobs (`*macOS`) | Commands run on Windows, in PowerShell or Command Prompt (`*Windows`) |
| rol-3d (RISC3D's player) | Andy's player, built for macOS, drawing with Apple's OpenGL | Andy's player, built for Windows, drawing with the PC's OpenGL |
| !Updates through apt | !Updates against the riscos-rolpkg repository, limited to tested releases; the app takes the ROM, NativeSupport and HardDisc4 parts of each package | The same |

- **Host integration**, a small BASIC task on the hard disc (`!Boot.Resources.!RoMac` or
  `!RoWin`, shown as "RoMac" or "RoWin" in the Task Manager): files dragged in from the
  Finder or Explorer; Filer objects and save boxes dragged out; RISC OS file types kept as
  `,xxx` names; the clipboard both ways; `*macOS` or `*Windows` as another name for `*Linux`.
  It does nothing when the disc is used under RISC OS on Linux.

## Speed

On an M3 Pro MacBook, RoMac runs !ROBench at about 16,000 CoreMark-style iterations a second,
4,250 MWIPS Whetstone, 16 GB/s memory copy and 5 million SWIs a second, and the desktop feels
like a native app. Tarmac's work is ongoing.

## How it was written

The engine is clean-room code. It was written from the Linux ABI documentation, the guest-side
sources of RISC OS on Linux and RISC OS Open (NativeSupport, the init program, the helpers, the
HAL), macOS's and Windows's documentation, and by watching the image run. It contains no code
from any other emulator, which keeps it BSD-licensed.

## Relationship to RISC OS on Linux

- RoMac and RoWin depend entirely on RISC OS on Linux: they are that release, running on
  another host. Every RISC OS on Linux name is kept on what came from it (`RISC_OS_ROL_*`,
  NativeBoot, `*Linux`, the licences), and each app's About box and licence files credit it.
- They use only the published release and packages, and need nothing changed on RISC OS on
  Linux's side.
- **RISC3D:** both apps answer Linux3D's `rol-3d` socket with Andrew Youll's own player from
  riscos-risc3d, built for the host, so RISC3D programs draw on its GPU. Andrew agreed to
  the apps building on his player code. Each app's changes are kept as one patch: see
  [risc3d.md](risc3d.md).

## Naming

- **RoMac** and **RoWin** are the apps' names, chosen as a nod to RISC OS on Linux, with
  Andrew's blessing.
- **Tarmac** is the ARM emulator both are powered by: a separate project, for running ARM code
  of every era fast.
- RISC OS on Linux's Linux-side programs keep their `rol-` names (`rol-fb`, `rol-usbd`,
  `rol-3d`).
- In the source, the shared engine (`engine/`) is called **Runway**: the program a build makes,
  its log lines (`runway: ...`) and its settings (`RUNWAY_*` environment variables; the older
  `ROMAC_*` names still work). Users never need the name.

## Where it stands

- **Works:** boot to the desktop, the applications on the disc, everything in the table above,
  updates, and 3D on the GPU. RoMac is tested on an M3 Pro MacBook Pro, RoWin on PCs with a
  Ryzen 7 9800X3D and a Core i7-9700K, and the engine on a Pi 5 under Linux.
- **Not done:** USB devices with no Mac or Windows driver (phones, cameras); signing with an
  Apple Developer ID and notarization, and code signing on Windows; Intel Macs and Windows on
  Arm.
- **Possible next steps:** x86-64 Linux hosts using Tarmac's x86-64 back end; a Linux package
  of the engine for AArch64 machines without AArch32.
