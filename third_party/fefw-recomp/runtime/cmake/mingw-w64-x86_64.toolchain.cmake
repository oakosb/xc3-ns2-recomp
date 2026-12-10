# SPDX-License-Identifier: GPL-3.0-or-later
# mingw-w64 x86_64 toolchain for cross-compiling nxrt / nxrt_gfx from Linux to Windows PE (build.sh mingw).
#
# Why not --target=x86_64-pc-windows-msvc: the runtime is built against the mingw-w64 headers, and the MSVC
# target makes clang's <intrin.h> / <xmmintrin.h> path pick up the MSVC intrinsic declarations, which the
# mingw headers do not satisfy. The mingw-native driver (x86_64-w64-mingw32-clang++) keeps both halves
# consistent: mingw headers + clang's own resource-dir intrinsics.
#
# Usage: cmake -DCMAKE_TOOLCHAIN_FILE=<runtime>/cmake/mingw-w64-x86_64.toolchain.cmake -DNXRT_MINGW_BIN=<llvm-mingw>/bin ...
# NXRT_MINGW_BIN defaults to /opt/llvm-mingw/bin; the sysroot is derived from it (../x86_64-w64-mingw32).

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

# --- compilers ---------------------------------------------------------------------------
set(NXRT_MINGW_BIN "/opt/llvm-mingw/bin" CACHE PATH "llvm-mingw bin directory")
if(NOT EXISTS "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-clang++")
    # Windows hosts: the executable carries the .exe suffix, which the extension-less probe above misses.
    if(NOT EXISTS "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-clang++.exe")
        message(FATAL_ERROR "llvm-mingw not found at ${NXRT_MINGW_BIN} (x86_64-w64-mingw32-clang++ missing): install llvm-mingw or pass -DNXRT_MINGW_BIN=<dir>")
    endif()
    set(NXRT_MINGW_EXE ".exe")
else()
    set(NXRT_MINGW_EXE "")
endif()
set(CMAKE_C_COMPILER   "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-clang${NXRT_MINGW_EXE}"   CACHE FILEPATH "" FORCE)
set(CMAKE_CXX_COMPILER "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-clang++${NXRT_MINGW_EXE}" CACHE FILEPATH "" FORCE)
# try_compile() runs a nested configure that does not re-read this file: hand it the compiler paths too.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES NXRT_MINGW_BIN NXRT_MINGW_EXE)
set(CMAKE_AR      "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-llvm-ar${NXRT_MINGW_EXE}"     CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB  "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-llvm-ranlib${NXRT_MINGW_EXE}" CACHE FILEPATH "" FORCE)
set(CMAKE_NM      "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-nm${NXRT_MINGW_EXE}"          CACHE FILEPATH "" FORCE)
set(CMAKE_OBJDUMP "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-objdump${NXRT_MINGW_EXE}"     CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP   "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-strip${NXRT_MINGW_EXE}"       CACHE FILEPATH "" FORCE)
set(CMAKE_DLLTOOL "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-dlltool${NXRT_MINGW_EXE}"     CACHE FILEPATH "" FORCE)
# Resource compiler (a game module's launcher.rc); the wrapper is what llvm-mingw ships for this triple.
set(CMAKE_RC_COMPILER "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-windres${NXRT_MINGW_EXE}" CACHE FILEPATH "" FORCE)
set(CMAKE_MC_COMPILER "${NXRT_MINGW_BIN}/x86_64-w64-mingw32-windmc${NXRT_MINGW_EXE}"  CACHE FILEPATH "" FORCE)

# The CMake "Windows" platform with a GNU/Clang compiler: CMake selects the GNU-style flag and
# suffix rules, which is what the mingw driver wants.
set(CMAKE_C_COMPILER_TARGET   "x86_64-w64-windows-gnu")
set(CMAKE_CXX_COMPILER_TARGET "x86_64-w64-windows-gnu")

# --- resource / find behaviour ------------------------------------------------------------
get_filename_component(NXRT_MINGW_SYSROOT "${NXRT_MINGW_BIN}/../x86_64-w64-mingw32" ABSOLUTE)
set(CMAKE_FIND_ROOT_PATH "${NXRT_MINGW_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# --- static CRT ----------------------------------------------------------------------------
# The project asks for the static MSVC runtime (/MT). With mingw the equivalent is linking
# libc++/libunwind statically and not depending on a vcruntime DLL. There is no vcruntime at all here,
# so CMAKE_MSVC_RUNTIME_LIBRARY is simply unused; it is kept unset so CMake does not add /MT /Zi and
# friends (CMakeLists.txt sets it for MSVC only).
set(CMAKE_MSVC_RUNTIME_LIBRARY "")

# Warnings: CMakeLists.txt selects the compile options per toolchain (MSVC: /W3 ...; MINGW: -Wall ...),
# so no flag has to be stripped here.
