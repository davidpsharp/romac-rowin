# build-info.cmake
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# Writes OUT (build_info.h): the version and commit this build is from, for
# the About box and problem reports. Run at every build; the file is only
# rewritten when it changes, so nothing rebuilds needlessly.
# The version is the VERSION file's (set by hand for each release; the commit
# tells builds between releases apart), as apps/romac/make-app.sh reads it.
set(version "unknown")
if(EXISTS "${SRC}/VERSION")
  file(STRINGS "${SRC}/VERSION" version LIMIT_COUNT 1)
  string(STRIP "${version}" version)
endif()
set(commit "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(COMMAND ${GIT_EXECUTABLE} -C ${SRC} rev-parse --short=7 HEAD
    OUTPUT_VARIABLE h OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE r2 ERROR_QUIET)
  execute_process(COMMAND ${GIT_EXECUTABLE} -C ${SRC} status --porcelain --untracked-files=no
    OUTPUT_VARIABLE d OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(r2 EQUAL 0)
    set(commit "${h}")
    if(NOT d STREQUAL "")
      set(commit "${h}+changes")
    endif()
  endif()
endif()
# Tarmac: the commit this build links, and git's description of it from
# Tarmac's tags ("v0.3.0-57-g7faf105": 57 commits after v0.3.0). From
# the source (TARMAC_SRC) or, for a prebuilt package (TARMAC_PREBUILT), its
# BUILD-INFO's commit, described from the clone when there is one.
set(tcommit "")
set(tdirty "")
if(TARMAC_PREBUILT AND EXISTS "${TARMAC_PREBUILT}/BUILD-INFO")
  file(STRINGS "${TARMAC_PREBUILT}/BUILD-INFO" cl REGEX "^commit ")
  string(REGEX MATCH "[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]+" tcommit "${cl}")
  if(cl MATCHES "uncommitted")
    set(tdirty "+changes")
  endif()
elseif(GIT_FOUND AND EXISTS "${TARMAC_SRC}/.git")
  execute_process(COMMAND ${GIT_EXECUTABLE} -C ${TARMAC_SRC} rev-parse HEAD
    OUTPUT_VARIABLE tcommit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  execute_process(COMMAND ${GIT_EXECUTABLE} -C ${TARMAC_SRC} status --porcelain --untracked-files=no
    OUTPUT_VARIABLE td OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT td STREQUAL "")
    set(tdirty "+changes")
  endif()
endif()
# when the prebuilt package was built (its BUILD-INFO's "built DATE on
# OS ARCH"); empty for a source build, which builds Tarmac with Runway
set(tbuilt "")
if(TARMAC_PREBUILT AND EXISTS "${TARMAC_PREBUILT}/BUILD-INFO")
  file(STRINGS "${TARMAC_PREBUILT}/BUILD-INFO" bl REGEX "^built ")
  if(bl MATCHES "^built (.+) on ")
    set(tbuilt "${CMAKE_MATCH_1}")
  endif()
endif()
set(tarmac "unknown")
if(tcommit)
  string(SUBSTRING "${tcommit}" 0 7 tshort)
  set(tarmac "commit ${tshort}${tdirty}")
  if(GIT_FOUND AND EXISTS "${TARMAC_SRC}/.git")
    execute_process(COMMAND ${GIT_EXECUTABLE} -C ${TARMAC_SRC} describe --tags --long --abbrev=7 ${tcommit}
      OUTPUT_VARIABLE desc OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE r3 ERROR_QUIET)
    if(r3 EQUAL 0 AND desc MATCHES "^v?(.+)-([0-9]+)-g[0-9a-f]+$")
      if(CMAKE_MATCH_2 EQUAL 0)
        set(tarmac "${CMAKE_MATCH_1} (commit ${tshort}${tdirty})")
      else()
        set(tarmac "${CMAKE_MATCH_1} + ${CMAKE_MATCH_2} commits (commit ${tshort}${tdirty})")
      endif()
    endif()
  endif()
endif()

# RISC3D's player (Andy Youll's rol-3d, built as romac-3d / rowin-3d): its
# version and protocol level, from its source
set(r3d "")
set(r3dsrc "${SRC}/third_party/riscos-risc3d/linux/rol-3d.c")
if(EXISTS "${r3dsrc}")
  file(STRINGS "${r3dsrc}" vl REGEX "^#define ROL3D_(VERSION|LEVEL) ")
  foreach(l IN LISTS vl)
    if(l MATCHES "ROL3D_VERSION \"([^\"]+)\"")
      set(r3dv "${CMAKE_MATCH_1}")
    elseif(l MATCHES "ROL3D_LEVEL ([0-9]+)")
      set(r3dl "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  if(r3dv)
    set(r3d "${r3dv}")
    if(r3dl)
      set(r3d "${r3dv} (level ${r3dl})")
    endif()
  endif()
endif()

set(text "/* made by cmake/build-info.cmake */\n#define RUNWAY_VERSION \"${version}\"\n#define RUNWAY_COMMIT \"${commit}\"\n#define TARMAC_BUILD \"${tarmac}\"\n#define TARMAC_BUILT \"${tbuilt}\"\n#define ROL3D_BUILD \"${r3d}\"\n")
if(EXISTS "${OUT}")
  file(READ "${OUT}" old)
else()
  set(old "")
endif()
if(NOT old STREQUAL text)
  file(WRITE "${OUT}" "${text}")
endif()
