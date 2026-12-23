# RISC3D on the GPU, in RoMac and RoWin

RISC OS programs that draw with OpenGL through Andy Youll's RISC3D (TORCS, ClassiCube, the
riscos-mesa examples) draw with the Mac's GPU in RoMac and the PC's graphics card in RoWin, as
they do with a Linux GPU in RISC OS on Linux. Without it they draw in software. Both apps carry
Andy's player, each with one patch for its host: RoMac's part comes first below, then RoWin's.

# RoMac: RISC3D on the Mac's GPU

## How it fits together

    RISC OS program -> !MesaLibs (Mesa, EGL) -> RISC3D module -> Linux3D (!RISC3D.GPU)
        -> socket "rol-3d" -> romac-3d (Andy's rol-3d player, built for macOS) -> the Mac's OpenGL

- **romac-3d** is Andy's `linux/rol-3d.c` (`third_party/riscos-risc3d`, MIT, unchanged) with
  `apps/romac/risc3d/rol-3d-mac.diff` applied at build time. Every change is inside
  `#ifdef __APPLE__`:
  - EGL comes from `egl_cgl.c`, which works with CGL: an OpenGL 2.1 context, or 4.1 core for GL 3.
  - GLSL ES shaders are rewritten for desktop GLSL 1.20.
  - The sockets are files in a folder, since macOS has no abstract sockets.
  - Each context runs in a fresh process (posix_spawn), because Metal's shader compiler can't
    be used after fork.
- `compat/mac_compat.h` stands in for the Linux calls the player uses:
  - `memfd_create` makes an ordinary file whose name is removed at once. It's not POSIX shared
    memory, because macOS won't map that past its end, and RoMac maps shared files through
    larger windows.
  - `accept4` and `MSG_NOSIGNAL` have stand-ins too.
- **Runway** (`engine/mac/risc3d.c`): when the guest connects to the abstract names `rol-3d`
  or `rol-3d-info`, Runway does these steps:
  1. starts the player the first time (from the app's Resources, or from `RUNWAY_3D_PLAYER`);
  2. gives it a clean start: only standard input, output and error, with default signals;
  3. connects the guest's socket to the player's.

  Runway then passes descriptors (SCM_RIGHTS) and maps the shared area (mmap2 MAP_SHARED) as it
  does for any program. Runway stops the player whenever it exits: on quit, on a restart from
  RISC OS, and when a signal stops it.
- **The launcher** (`apps/romac/romac`) writes the stand-in `native/rol-3d`, a script that does
  nothing, whenever the app has a player. Linux3D starts only where `/opt/riscos/rol-3d` exists.
  A RoMac without the player removes the stand-in, so Linux3D stays out of the way and Mesa draws
  in software.

## What a user needs on the disc

These are all in `!Boot.Resources`:
- **!RISC3D**, 0.05 or later (Andy's riscos-risc3d release). It is in HardDisc4 1.0.0072, but not
  in 1.0.0054, which the app bundles.
- **!MesaLibs**, riscos-mesa 20.3.5-22 or later.
- **!SharedLibs**, with `ld-riscos/so/2` (the one in Iris).

TORCS's and ClassiCube's releases include !MesaLibs and say where to put the other two.

The HardDisc4 RoMac pins (1.0.0072) has !RISC3D 0.04, and riscos-mesa 20.3.5-22 uses RISC3D's
SWIs from 0.05 on: with 0.04 programs draw in software (tested: TORCS 8.5 fps, then on the GPU
once 0.05 was in). RoMac doesn't bundle !RISC3D (its GPU folder includes GPL-2 V3DRender); users
update it with PackMan, and the README says so, until a HardDisc4 with 0.05 can be pinned.

Andy's test programs (`r3dinfo`, `r3dtest`, `gl1test`, `estest`, `gl3test`, `targettest`),
TORCS and ClassiCube run on the Mac's GPU.

## Not done / known limits

- Contexts are OpenGL 2.1 (compatibility) or 4.1 (core), so OpenGL ES 3 programs get "no
  context". Andy's own players on Linux GPUs offer more.
- Frames are read back into RISC OS's screen (as the RISC OS on Linux player does), not shown
  through an overlay. Fine at TORCS's window size; full-screen at Retina sizes not measured.
- Not tested: several displays.
- When Andy restructures rol-3d (platform code split from the player), the diff should shrink
  to a platform file.

# RoWin: RISC3D on the PC's GPU

RoWin does what RoMac does, with Windows's OpenGL: the same player (Andy's rol-3d, MIT), built
for Windows as `rowin-3d.exe` in `resources\` beside `RoWin.exe` (or beside `RoWin.exe` in a build
folder), a process per context.

    RISC OS program -> !MesaLibs -> RISC3D -> Linux3D -> socket "rol-3d"
        -> Runway (engine/win/net.c, win/risc3d.c) -> socket file -> rowin-3d.exe -> WGL

## What's different on Windows, and what RoWin does about it

- **Runway owns the guest's descriptors** (`win/syscall.c`), and there's no fork, no abstract
  socket names and no descriptor passing (SCM_RIGHTS) between processes.
- **The guest's socket is a Windows AF_UNIX socket** (Windows 10 1803 on). `win/net.c` makes
  `socket(AF_UNIX, SOCK_STREAM)` one, and a connect to the abstract names `rol-3d` or
  `rol-3d-info` goes to a socket file in `%TEMP%\rowin-3d-PID` instead
  (`risc3d_win_connect`). Other AF_UNIX names are refused, as before (nothing listens), and
  bind isn't offered. The connect is made blocking and at once, as on Linux: a wait for
  FD_CONNECT could end in EINTR (RISC OS's timer), and Linux3D doesn't try again.
- **A player per context, started by Runway** (`win/risc3d.c`). For `rol-3d` Runway starts
  `rowin-3d.exe --serve FILE EVENT PID`: the player listens at its own socket file, sets a
  named event, takes the one connection and serves it with rol-3d's own `serve()`, ending when
  RISC OS closes the socket. For `rol-3d-info` one `--info` player, started at the first ask,
  finds what draws and tells each connection. A process per context keeps rol-3d's per-process
  state as it is (the Mac's reason too), and a fault in 3D can't stop RISC OS. The players are
  in a job object that ends them when RoWin ends, however it ends; `risc3d_stop` ends them
  before a restart (`host_restart_self`, whose process waits on). Only standard error is passed
  to them, so their lines go in `rowin.log`. RoWin mostly ends with `_exit`, which runs no
  atexit handlers, so its socket folder (with the info player's socket file) usually stays: the
  next RoWin to start a player removes those whose process has ended.
- **The shared area instead of SCM_RIGHTS.** The player's `memfd_create` makes a paging-file
  section as Runway's own memfds are (reserved 1 GB, committed as `ftruncate` grows it), and its
  `sendmsg` with SCM_RIGHTS duplicates the section's handle into Runway's process and sends it
  in a 16-byte header ahead of its first message (`struct r3dw_head`: "R3DW", the length, the
  handle). `win/net.c` reads the header before anything else on that connection, and the
  guest's `recvmsg` gets the section as a memfd (`win_memfd_adopt` in `win/syscall.c`), in an
  SCM_RIGHTS control message, as on Linux. `mmap2` of it then works as for any memfd.
- **The player's Linux calls** are stood in for by `apps/rowin/risc3d/compat/win_compat.h` and
  `win_compat.c` (included before rol-3d.c, as RoMac's `mac_compat.h` is), with stand-in
  headers for the Linux ones MinGW lacks. Sockets and memfds are numbered from 4096 so `read`,
  `write` and `close` can tell them from the C library's files; fork, the DRM ioctls, users and
  groups fail (none is used on Windows).
- **`rol-3d-win.diff`**: Andy's `linux/rol-3d.c` is unchanged apart from this patch, every change
  inside `#ifdef _WIN32`: EGL from `egl_wgl.c`, GLSL ES 1.00 shaders rewritten for desktop GLSL
  (RoMac's rewriting, now `apps/romac/risc3d/es_shader.c`, shared), and a `main` for `--serve`
  and `--info`.
- **EGL on WGL** (`egl_wgl.c`): a hidden window gives WGL a pixel format; rol-3d draws into
  its own framebuffer object and reads frames back, as on the Mac. `wglCreateContext` gives the
  driver's compatibility profile, on a GPU its newest OpenGL (4.6 on NVIDIA and AMD), which
  covers OpenGL 1.x/2.x and RISC3D's 3.x. A program asking for a version the default lacks gets
  one through `wglCreateContextAttribsARB` (compatibility profile, else core). GLSL ES 3
  shaders go to the driver as they are. `rowin-3d.exe` exports `NvOptimusEnablement` and
  `AmdPowerXpressRequestHighPerformance`, so a PC with two GPUs gives it the faster one (on
  the Ryzen PC this moved it from the Ryzen's Radeon to the RTX 5070 Ti).
- **Waking.** RISC3D's waits are round trips on the socket (a byte down, a byte back). Runway's
  socket watcher now wakes the guest thread blocked on a socket at the socket's event, instead
  of the thread seeing it at its next look a millisecond on (`win/net.c`, for every socket):
  r3dtest went from about 730 to 1,875 frames a second on the Ryzen PC, an empty frame from
  1.2 ms to 0.17 ms, TORCS on the i7 PC from 32 to 41 fps.
- **The stand-in.** `win/app.c` writes `opt\riscos\rol-3d` in the data folder when
  there's a `rowin-3d.exe` (Linux3D starts only where it exists), and removes it
  when it isn't. `tools/package-rowin.sh` puts the player and RISC3D's MIT licence in the
  package. !RISC3D isn't bundled, as for RoMac.

Building: CMake builds `rowin-3d.exe` with RoWin. Andy's `proto/gen.py` makes the command tables
and needs Python; a PC without it (the Ryzen PC has none) can be given gen.py's output made
elsewhere with `-DROWIN_R3D_GEN=DIR`.

`tests/risc3d-win.sh` runs Andy's test programs headless on a PC; they, TORCS and ClassiCube
run on the PC's GPU.

## Not done / known limits (RoWin)

- Not tested: a restart from RISC OS with contexts open (the code ends the players first), more
  than one display, a PC with only the Microsoft software OpenGL (contexts then fail with
  "glGenFramebuffers missing", and r3dinfo's driver says "not known", as on a Linux whose GL
  can't draw: Mesa draws in software).
- The player's socket files are in the user's temp folder, under 108 characters; a temp path
  longer than 60, or with characters Windows's ANSI can't spell, uses `C:\Windows\Temp`.
- If RISC OS closed a context's socket before reading its first message, the duplicated section
  stays until the socket is closed (then it goes with it).
- OpenGL ES 3 programs get "no context", as on RoMac.
