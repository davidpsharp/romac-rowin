# CMake toolchain file: RoWin for Windows on Arm (aarch64-w64-mingw32),
# cross-built with llvm-mingw (https://github.com/mstorsjo/llvm-mingw).
#   cmake -S . -B build-winarm64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/windows-arm64.cmake -DLLVM_MINGW=/path/to/llvm-mingw
# LLVM_MINGW (or the environment variable of that name): llvm-mingw's folder,
# the one holding bin/aarch64-w64-mingw32-clang. RoWin 0.2.1 was built with
# llvm-mingw 20261202.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR ARM64)
if(NOT LLVM_MINGW)
  set(LLVM_MINGW "$ENV{LLVM_MINGW}")
endif()
if(NOT LLVM_MINGW OR NOT EXISTS "${LLVM_MINGW}/bin/aarch64-w64-mingw32-clang")
  message(FATAL_ERROR "windows-arm64.cmake: set LLVM_MINGW to llvm-mingw's folder (with bin/aarch64-w64-mingw32-clang)")
endif()
set(LLVM_MINGW "${LLVM_MINGW}" CACHE PATH "llvm-mingw's folder")
# (for CMake's test builds, which read this file again)
set(ENV{LLVM_MINGW} "${LLVM_MINGW}")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES LLVM_MINGW)
set(CMAKE_C_COMPILER   ${LLVM_MINGW}/bin/aarch64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER ${LLVM_MINGW}/bin/aarch64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER  ${LLVM_MINGW}/bin/aarch64-w64-mingw32-windres)
set(CMAKE_AR           ${LLVM_MINGW}/bin/llvm-ar)
set(CMAKE_RANLIB       ${LLVM_MINGW}/bin/llvm-ranlib)
set(CMAKE_FIND_ROOT_PATH ${LLVM_MINGW}/aarch64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
