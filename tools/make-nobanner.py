#!/usr/bin/env python3
# make-nobanner.py
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
"""Make NoBanner, the module that stops the desktop's start-up banner.

RISC OS 5's Desktop module shows its welcome banner (the RISC OS Developments
one) as the desktop starts, unless a module claims Service_DesktopWelcome
(&7C). NoBanner claims it and does nothing else. Loaded from
!Boot.Choices.Boot.PreDesk, RoMac and RoWin start straight to the desktop.

    tools/make-nobanner.py OUT     (e.g. apps/romac/hd4-overlay/once/.../NoBanner,ffa)
"""
import struct
import sys

TITLE = b"NoBanner"
HELP = b"NoBanner\t0.01 (10 Dec 2026) hides the desktop's start-up banner"

# header words: start, init, final, service, title, help, command table,
# SWI chunk, SWI handler, SWI table, SWI decoder, messages, flags
HDR = 13 * 4
code = [
    0xE331007C,  # TEQ   R1, #&7C        ; Service_DesktopWelcome?
    0x03A01000,  # MOVEQ R1, #0          ; claim it: no banner
    0xE1A0F00E,  # MOV   PC, R14
]
flags_off = HDR + 4 * len(code)
title_off = flags_off + 4
help_off = (title_off + len(TITLE) + 1 + 3) & ~3

hdr = [0] * 13
hdr[3] = HDR          # service call handler
hdr[4] = title_off
hdr[5] = help_off
hdr[12] = flags_off   # flags word: bit 0, 32-bit compatible

out = struct.pack("<13I", *hdr) + struct.pack("<%dI" % len(code), *code)
out += struct.pack("<I", 1)
out += TITLE + b"\0"
out += b"\0" * (help_off - len(out))
out += HELP + b"\0"
open(sys.argv[1], "wb").write(out)
