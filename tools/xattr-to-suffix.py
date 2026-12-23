#!/usr/bin/env python3
# xattr-to-suffix.py
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
"""Copy a RISC OS tree from a Mac disc (file types in the user.RISC_OS.LoadExec
extended attribute, as RoMac's IXFS keeps them) to one with ,xxx name suffixes
(as IXFS keeps them where there are no extended attributes: RoWin on Windows).

    tools/xattr-to-suffix.py FROM TO

Files whose load address isn't a file type (0xFFFtttdd) keep their names
(as data). Folders are copied as they are."""
import ctypes, ctypes.util, os, shutil, struct, sys

libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
libc.getxattr.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_int]
libc.getxattr.restype = ctypes.c_ssize_t

def loadexec(path):
    buf = ctypes.create_string_buffer(16)
    n = libc.getxattr(os.fsencode(path), b"user.RISC_OS.LoadExec", buf, 16, 0, 0x0001)  # XATTR_NOFOLLOW
    return struct.unpack("<II", buf.raw[:8]) if n >= 8 else None

def main(src, dst):
    count = typed = 0
    for root, dirs, files in os.walk(src):
        rel = os.path.relpath(root, src)
        out = os.path.join(dst, rel) if rel != "." else dst
        os.makedirs(out, exist_ok=True)
        for f in files:
            if f.startswith("._") or f == ".DS_Store":
                continue
            p = os.path.join(root, f)
            name = f
            le = loadexec(p)
            if le and "," not in f and (le[0] & 0xFFF00000) == 0xFFF00000:
                name = "%s,%03x" % (f, (le[0] >> 8) & 0xFFF)
                typed += 1
            shutil.copyfile(p, os.path.join(out, name))
            count += 1
    print("%d files, %d given a type suffix" % (count, typed))

if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
