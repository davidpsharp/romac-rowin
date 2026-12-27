# CMakeLists.txt
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
cmake_minimum_required(VERSION 3.20)
project(runway C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Tarmac: by default built from our own clone of its main branch
# (cortex-a72 was merged into generator on 2026-11-16;
# generator was merged into main and deleted on 2026-11-21, and new Tarmac
# work lands on main). -DTARMAC_PREBUILT=DIR uses a binary package made by
# tools/package-tarmac.sh instead (DIR/include/tarmac.h, DIR/lib/libtarmac.a),
# so Runway builds without Tarmac's source.
# With no third_party/tarmac (a clone of Runway's repository alone), the
# package in git for this host, prebuilt/tarmac-<os>-<arch>, is used.
# (cross-compiling, as for Windows on Arm from a Mac: the target's package)
if(CMAKE_CROSSCOMPILING)
  string(TOLOWER "${CMAKE_SYSTEM_NAME}" _tm_os)
  set(_tm_arch "${CMAKE_SYSTEM_PROCESSOR}")
else()
  string(TOLOWER "${CMAKE_HOST_SYSTEM_NAME}" _tm_os)
  set(_tm_arch "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
if(_tm_arch STREQUAL "AMD64")   # Windows's name for it
  set(_tm_arch x86_64)
elseif(_tm_arch STREQUAL "ARM64" OR _tm_arch STREQUAL "aarch64")
  set(_tm_arch arm64)
endif()
set(_tm_default "")
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/third_party/tarmac/CMakeLists.txt" AND EXISTS "${CMAKE_SOURCE_DIR}/prebuilt/tarmac-${_tm_os}-${_tm_arch}")
  set(_tm_default "${CMAKE_SOURCE_DIR}/prebuilt/tarmac-${_tm_os}-${_tm_arch}")
endif()
set(TARMAC_PREBUILT "${_tm_default}" CACHE PATH "A Tarmac binary package to use instead of third_party/tarmac")
if(TARMAC_PREBUILT)
  if(NOT EXISTS "${TARMAC_PREBUILT}/include/tarmac.h" OR NOT EXISTS "${TARMAC_PREBUILT}/lib/libtarmac.a")
    message(FATAL_ERROR "TARMAC_PREBUILT=${TARMAC_PREBUILT} has no include/tarmac.h and lib/libtarmac.a")
  endif()
  add_library(tarmac::tarmac STATIC IMPORTED)
  set_target_properties(tarmac::tarmac PROPERTIES
    IMPORTED_LOCATION "${TARMAC_PREBUILT}/lib/libtarmac.a"
    INTERFACE_INCLUDE_DIRECTORIES "${TARMAC_PREBUILT}/include"
    IMPORTED_LINK_INTERFACE_LANGUAGES CXX)   # Tarmac is C++: link with its runtime
  message(STATUS "Tarmac: prebuilt, ${TARMAC_PREBUILT}")
else()
  set(TARMAC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(TARMAC_BUILD_BENCH OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/tarmac EXCLUDE_FROM_ALL)
endif()

set(RUNWAY_SHARED engine/main.c engine/display.c engine/appupdate.c engine/thread.c engine/seccomp.c engine/signal.c engine/procfs.c engine/stricthw.c engine/sharefs.c)
if(APPLE)
  add_executable(runway ${RUNWAY_SHARED}
    engine/mac/host.c engine/mem_packed.c engine/mac/syscall.c engine/mac/events.c engine/mac/sound.c engine/mac/media.c engine/mac/root.c engine/mac/battery.c engine/mac/risc3d.c engine/mac/hid.c engine/hid_fake.c engine/usbfs.c engine/mac/net.m engine/mac/cmd.c apps/romac/macwin.m apps/romac/appupdate.m)
  target_link_libraries(runway PRIVATE "-framework Cocoa" "-framework Carbon" "-framework QuartzCore" "-framework IOSurface" "-framework ImageIO" "-framework UniformTypeIdentifiers" "-framework AudioToolbox" "-framework SystemConfiguration" "-framework CoreWLAN" "-framework DiskArbitration" "-framework IOKit" "-framework Security" "-framework Metal" "-framework GameController")
  set_source_files_properties(apps/romac/macwin.m apps/romac/appupdate.m engine/mac/net.m PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  # RoMac's name and bundle id when run outside RoMac.app (the menu bar's title)
  target_link_options(runway PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/Info-unbundled.plist")
  set_property(TARGET runway APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/Info-unbundled.plist)
  # BUILD/dev/RoMac.app: the build wrapped as RoMac, for running and debugging
  # (cmake/dev-app.cmake); -DROMAC_DEV_DSYM=ON adds dev/RoMac.app.dSYM. (dev/, as make-app.sh puts
  # the release in build-mac/RoMac.app)
  option(ROMAC_DEV_APP "Wrap the build in RoMac.app" ON)
  option(ROMAC_DEV_DSYM "Write RoMac.app.dSYM after each build" OFF)
  if(ROMAC_DEV_APP)
    add_custom_command(TARGET runway POST_BUILD
      COMMAND ${CMAKE_COMMAND} -DBIN=$<TARGET_FILE:runway> -DAPP=${CMAKE_BINARY_DIR}/dev/RoMac.app
        -DPLIST=${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/Info-unbundled.plist -DDSYM=${ROMAC_DEV_DSYM}
        -DICNS=${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/icons/RoMac.icns
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dev-app.cmake
      VERBATIM)
  endif()
  # romac-3d: Andy Youll's rol-3d (third_party/riscos-risc3d, RISC3D's Linux
  # helper) with RoMac's Mac changes (apps/romac/risc3d/rol-3d-mac.diff, all
  # in __APPLE__ blocks), drawing with the Mac's OpenGL (egl_cgl.c); RISC
  # OS's Linux3D reaches it through engine/mac/risc3d.c
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(R3D ${CMAKE_CURRENT_SOURCE_DIR}/third_party/riscos-risc3d)
  set(R3D_OUT ${CMAKE_BINARY_DIR}/risc3d)
  add_custom_command(
    OUTPUT ${R3D_OUT}/gen/server_gen.c ${R3D_OUT}/gen/r3d_gl.h ${R3D_OUT}/gen/r3d_ops.h ${R3D_OUT}/rol-3d.c
    COMMAND ${CMAKE_COMMAND} -E make_directory ${R3D_OUT}/gen
    COMMAND ${Python3_EXECUTABLE} -I ${R3D}/proto/gen.py ${R3D_OUT}/gen
    COMMAND patch -s -o ${R3D_OUT}/rol-3d.c ${R3D}/linux/rol-3d.c ${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/risc3d/rol-3d-mac.diff
    DEPENDS ${R3D}/proto/gen.py ${R3D}/linux/rol-3d.c ${R3D}/linux/es1.c ${R3D}/linux/es1_conversion.c
      ${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/risc3d/rol-3d-mac.diff
    COMMENT "RISC3D: Andy's player with RoMac's changes, and its generated command tables"
    VERBATIM)
  add_executable(romac-3d ${R3D_OUT}/rol-3d.c apps/romac/risc3d/egl_cgl.c apps/romac/risc3d/es_shader.c)
  target_include_directories(romac-3d PRIVATE apps/romac/risc3d/compat ${R3D}/include ${R3D}/lib
    ${R3D_OUT}/gen ${R3D}/proto ${R3D}/linux)
  target_compile_definitions(romac-3d PRIVATE GL_SILENCE_DEPRECATION)
  target_compile_options(romac-3d PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/apps/romac/risc3d/compat/mac_compat.h -w)
  target_link_libraries(romac-3d PRIVATE "-framework OpenGL")
  add_dependencies(runway romac-3d)
elseif(WIN32)
  # RoWin (docs: the plan's "RoWin: the plan as of 22 November"): built with
  # MinGW-w64 GCC in MSYS2, as Tarmac is on Windows. procfs.c joins when
  # /proc is built on Windows.
  add_executable(runway engine/main.c engine/display.c engine/appupdate.c engine/thread.c engine/seccomp.c engine/signal.c engine/stricthw.c engine/sharefs.c
    engine/mem_packed.c engine/win/compat.c engine/win/host.c engine/win/syscall.c engine/win/events.c engine/win/kvm.c engine/win/sound.c engine/win/net.c engine/win/app.c engine/win/cmd.c engine/win/media.c engine/win/filecore.c engine/win/integ.c engine/win/update.c engine/win/appupdate.c
    engine/win/risc3d.c engine/win/hid.c engine/usbfs.c engine/hid_fake.c)
  target_include_directories(runway PRIVATE engine/win)
  target_compile_options(runway PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/engine/win/compat_win.h)
  target_link_libraries(runway PRIVATE bcrypt ws2_32 synchronization winmm user32 gdi32 ole32 dwmapi iphlpapi wlanapi shell32 uuid mpr netapi32 shlwapi hid setupapi)
  target_link_options(runway PRIVATE -static)
  # rowin-3d.exe: Andy Youll's rol-3d (third_party/riscos-risc3d) with
  # RoWin's Windows changes (apps/rowin/risc3d/rol-3d-win.diff, all in
  # _WIN32 blocks), drawing with Windows's OpenGL (egl_wgl.c); RISC OS's
  # Linux3D reaches it through engine/win/risc3d.c. The command tables
  # come from Andy's proto/gen.py, run by Python; a PC without Python can
  # be given them made elsewhere (-DROWIN_R3D_GEN=DIR, gen.py's output).
  set(R3D ${CMAKE_CURRENT_SOURCE_DIR}/third_party/riscos-risc3d)
  set(R3D_OUT ${CMAKE_BINARY_DIR}/risc3d)
  set(ROWIN_R3D_GEN "" CACHE PATH "RISC3D's generated command tables (proto/gen.py's output), for a PC without Python")
  if(ROWIN_R3D_GEN)
    set(r3d_gen_cmd ${CMAKE_COMMAND} -E copy_directory ${ROWIN_R3D_GEN} ${R3D_OUT}/gen)
  else()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(r3d_gen_cmd ${Python3_EXECUTABLE} -I ${R3D}/proto/gen.py ${R3D_OUT}/gen)
  endif()
  add_custom_command(
    OUTPUT ${R3D_OUT}/gen/server_gen.c ${R3D_OUT}/gen/r3d_gl.h ${R3D_OUT}/gen/r3d_ops.h ${R3D_OUT}/rol-3d.c
    COMMAND ${CMAKE_COMMAND} -E make_directory ${R3D_OUT}/gen
    COMMAND ${r3d_gen_cmd}
    COMMAND patch -s -o ${R3D_OUT}/rol-3d.c ${R3D}/linux/rol-3d.c ${CMAKE_CURRENT_SOURCE_DIR}/apps/rowin/risc3d/rol-3d-win.diff
    DEPENDS ${R3D}/proto/gen.py ${R3D}/linux/rol-3d.c ${R3D}/linux/es1.c ${R3D}/linux/es1_conversion.c
      ${CMAKE_CURRENT_SOURCE_DIR}/apps/rowin/risc3d/rol-3d-win.diff
    COMMENT "RISC3D: Andy's player with RoWin's changes, and its generated command tables"
    VERBATIM)
  add_executable(rowin-3d ${R3D_OUT}/rol-3d.c apps/rowin/risc3d/egl_wgl.c apps/rowin/risc3d/compat/win_compat.c
    apps/romac/risc3d/es_shader.c)
  target_include_directories(rowin-3d PRIVATE apps/rowin/risc3d/compat apps/romac/risc3d/compat ${R3D}/include ${R3D}/lib
    ${R3D_OUT}/gen ${R3D}/proto ${R3D}/linux)
  set_source_files_properties(${R3D_OUT}/rol-3d.c PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/apps/rowin/risc3d/compat/win_compat.h;-w")
  target_link_libraries(rowin-3d PRIVATE ws2_32 gdi32 user32 opengl32 pthread)
  target_link_options(rowin-3d PRIVATE -static)
  add_dependencies(runway rowin-3d)
else()
  add_executable(runway ${RUNWAY_SHARED}
    engine/linux/host.c engine/linux/mem.c engine/mem_packed.c engine/linux/syscall.c engine/linux/events.c)
endif()
# build_info.h: this build's version and commit (cmake/build-info.cmake)
add_custom_target(build_info
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR} -DOUT=${CMAKE_BINARY_DIR}/build_info.h
    "-DTARMAC_PREBUILT=${TARMAC_PREBUILT}" -DTARMAC_SRC=${CMAKE_SOURCE_DIR}/third_party/tarmac -P ${CMAKE_SOURCE_DIR}/cmake/build-info.cmake
  BYPRODUCTS ${CMAKE_BINARY_DIR}/build_info.h)
add_dependencies(runway build_info)
# build_time.c: when this binary was built, rewritten at every build (only
# it recompiles), for the About box and problem reports
# (and, for a build of Tarmac from source, when its library was last built)
set(tarmac_lib_arg "")
if(NOT TARMAC_PREBUILT)
  set(tarmac_lib_arg "-DTARMAC_LIB=$<TARGET_FILE:tarmac::tarmac>")
endif()
add_custom_target(build_time
  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/build_time.c ${tarmac_lib_arg} -P ${CMAKE_SOURCE_DIR}/cmake/build-time.cmake
  BYPRODUCTS ${CMAKE_BINARY_DIR}/build_time.c)
if(NOT TARMAC_PREBUILT)
  get_target_property(tarmac_real tarmac::tarmac ALIASED_TARGET)
  if(NOT tarmac_real)
    set(tarmac_real tarmac::tarmac)
  endif()
  add_dependencies(build_time ${tarmac_real})
endif()
target_sources(runway PRIVATE ${CMAKE_BINARY_DIR}/build_time.c)
add_dependencies(runway build_time)
target_include_directories(runway PRIVATE engine apps/romac ${CMAKE_BINARY_DIR})
target_compile_options(runway PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(runway PRIVATE tarmac::tarmac pthread)
if(WIN32)
  # RoWin.exe: the same program as a Windows app (no console window); with
  # no arguments it sets RISC OS up and opens the window (win/app.c)
  get_target_property(_rw_sources runway SOURCES)
  enable_language(RC)
  add_executable(RoWin WIN32 ${_rw_sources} apps/rowin/rowin.rc)
  add_dependencies(RoWin build_info build_time)
  target_include_directories(RoWin PRIVATE engine engine/win apps/romac ${CMAKE_BINARY_DIR})
  target_compile_options(RoWin PRIVATE -Wall -Wextra -Wno-unused-parameter
    -include ${CMAKE_CURRENT_SOURCE_DIR}/engine/win/compat_win.h)
  target_link_libraries(RoWin PRIVATE tarmac::tarmac pthread bcrypt ws2_32 synchronization winmm user32 gdi32 ole32 comctl32
    dwmapi iphlpapi wlanapi mpr netapi32 uuid shell32 shlwapi hid setupapi)
  target_link_options(RoWin PRIVATE -static -mwindows)
endif()
