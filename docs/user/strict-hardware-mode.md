# Strict Hardware Mode: testing programs for a Raspberry Pi

**Settings → Strict Hardware Mode**, in both RoMac and RoWin, is for people writing or porting
RISC OS programs. It's off unless you turn it on, and takes effect when RISC OS restarts; the
title bar says "Strict Hardware" while it's on.

With it on, the app stops a program wherever RISC OS 5 on a real ARM board would, whether a
Raspberry Pi or another:

- **Unaligned loads and stores.** RISC OS 5 has the processor fault a word or halfword read or
  written at an address that isn't a multiple of its size. A program can turn this off for
  itself with `OS_MMUControl`, as on a Pi.
- **Code run from memory that isn't executable.** RISC OS 5 marks some memory as data only;
  running code there stops the program.
- **Changed code run before the program says it changed it.** Real ARM processors keep
  instructions in a cache of their own, so code a program writes or changes keeps running as
  it was until the program calls `OS_SynchroniseCodeAreas`.

Each of these is a real bug in a program meant for current hardware, and finding it on your
Mac or PC is easier than having it crash someone's Pi. Ports from Linux are a common case:
Linux allows unaligned loads, so ported code often reads packed data (save games, file
headers) in a way that faults on a Pi.

## Why it's off by default

For most people, the app's job is to run software, and a lot of RISC OS software is old and no
longer maintained. Self-modifying code written for the older ARM processors of the 1990s, which
needed no cache flush, and programs that read unaligned data or run code from data memory,
often stop on a Pi but work in RoMac and RoWin. For someone who just wants an old game or
application to run, being more forgiving than real hardware is a feature: the apps run
programs a Pi can't. Turning the checks on there wouldn't find a bug anyone can fix; it would
only stop the program.

The checks cost almost nothing, so speed is no reason to leave the mode off while you test.

## What it doesn't promise

A program that runs cleanly in Strict Hardware Mode can still fail on a Pi for reasons this
doesn't cover: timing, memory layout, the graphics hardware, or bugs that only show at a Pi's
speed. Test on the real hardware before a release.
