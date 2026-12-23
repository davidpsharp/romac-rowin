# dev-app.cmake
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Wraps a macOS build's runway in BUILD/dev/RoMac.app (run after each link), so
# a development build shows as RoMac in the Dock, Activity Monitor and crash
# reports, as the release does. Contents/MacOS/RoMac is a hard link to the
# program just linked: the same file, so lldb, Instruments and the build's
# own runway all see one binary. With DSYM=ON the debug symbols go beside the
# bundle as RoMac.app.dSYM, where lldb and crash reports look for them.
# Inputs: BIN (the linked runway), APP (the bundle to make), PLIST (the
# unbundled Info.plist), ICNS (the app's icon), DSYM (ON to run dsymutil).
file(MAKE_DIRECTORY "${APP}/Contents/MacOS")
file(READ "${PLIST}" p)
string(REPLACE "<string>runway</string>" "<string>RoMac</string>" p "${p}")
# the app's icon, as the release has it (make-app.sh)
if(ICNS AND EXISTS "${ICNS}")
  file(MAKE_DIRECTORY "${APP}/Contents/Resources")
  file(COPY_FILE "${ICNS}" "${APP}/Contents/Resources/RoMac.icns" ONLY_IF_DIFFERENT)
  file(CHMOD "${APP}/Contents/Resources/RoMac.icns" PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
  string(REPLACE "<key>CFBundlePackageType</key>" "<key>CFBundleIconFile</key><string>RoMac</string>\n\t<key>CFBundlePackageType</key>" p "${p}")
endif()
string(REGEX REPLACE "<!--.*-->\n" "<!-- Made by cmake/dev-app.cmake: a development build's wrapper. -->\n" p "${p}")
file(WRITE "${APP}/Contents/Info.plist.new" "${p}")
file(RENAME "${APP}/Contents/Info.plist.new" "${APP}/Contents/Info.plist")
file(REMOVE "${APP}/Contents/MacOS/RoMac")
file(CREATE_LINK "${BIN}" "${APP}/Contents/MacOS/RoMac" RESULT r)
if(NOT r EQUAL 0)
  file(COPY_FILE "${BIN}" "${APP}/Contents/MacOS/RoMac")
endif()
if(DSYM)
  execute_process(COMMAND dsymutil "${APP}/Contents/MacOS/RoMac" -o "${APP}.dSYM" RESULT_VARIABLE d)
  if(NOT d EQUAL 0)
    message(WARNING "dsymutil failed: no RoMac.app.dSYM")
  endif()
endif()
