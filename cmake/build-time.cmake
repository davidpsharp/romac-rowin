# build-time.cmake
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Writes OUT (build_time.c): the time this build was made, in seconds since
# 1970, which the About box and problem reports show in local time; and,
# given TARMAC_LIB (a build of Tarmac from source), when that library was
# last built (0 for a prebuilt package, whose BUILD-INFO says instead).
string(TIMESTAMP t "%s" UTC)
set(tl 0)
if(TARMAC_LIB AND EXISTS "${TARMAC_LIB}")
  file(TIMESTAMP "${TARMAC_LIB}" tl "%s" UTC)
endif()
file(WRITE "${OUT}" "/* made by cmake/build-time.cmake */\nconst long long rw_build_time = ${t};\nconst long long rw_tarmac_build_time = ${tl};\n")
