# SPDX-License-Identifier: GPL-3.0-or-later
# llvm-mingw cross build of nxrt (cmake/mingw-w64-x86_64.toolchain.cmake selects the toolchain; this file is included from
# CMakeLists.txt once MINGW is known). The same source tree builds for MSVC, llvm-mingw and Linux; nothing here applies to the others.
#
# What this file does, and why each item is needed:
#
#  1. `#pragma comment(lib, "x.lib")` -- clang emits a .drectve section for the MSVC target only.
#     For x86_64-w64-windows-gnu the directive is parsed and dropped, so nothing tells the linker
#     about dbghelp/dxgi/mfplat/... and the final link fails with undefined __imp_* symbols.
#     NXRT_MINGW_SYSTEM_LIBS lists them all.
#
#  2. MSVC-style driver flags (/W3, /MAP, /STACK:n, /DEBUG, /HIGHENTROPYVA:NO, /MANIFEST:NO) are
#     not understood by the mingw driver; the call sites are switched on MINGW in CMakeLists.txt /
#     gfx.cmake / launcher.cmake to their -Wl,--stack / LINKER:-Map equivalents.
#
#  3. __try / __except (src/diag/stackwalk.cpp, src/gfx/nvn/nvn_tex_edit.cpp, nvn_texprep.cpp, src/testtools/tt_game.cpp) needs
#     -fms-extensions; CMakeLists.txt adds it for MINGW.
#
#  4. The static MSVC CRT (/MT) has no mingw counterpart: there is no vcruntime at all, and the
#     build links libc++/libunwind statically (see the toolchain file). CMAKE_MSVC_RUNTIME_LIBRARY
#     is cleared by the toolchain file so CMake adds nothing.

# --- system import libraries ------------------------------------------------------------------
set(NXRT_MINGW_SYSTEM_LIBS
    psapi          # GetProcessMemoryInfo and friends (os_win.cpp, overlay.cpp, testtools)
    dbghelp        # #pragma comment(lib, "dbghelp.lib") and src/os/win
    wintrust       # #pragma comment(lib, "wintrust.lib")
    crypt32        # #pragma comment(lib, "crypt32.lib")
    dxgi           # #pragma comment(lib, "dxgi.lib")
    user32         # #pragma comment(lib, "user32.lib")
    mfplat         # #pragma comment(lib, "mfplat.lib")
    mfreadwrite    # #pragma comment(lib, "mfreadwrite.lib")
    mfuuid         # #pragma comment(lib, "mfuuid.lib")
    shlwapi        # #pragma comment(lib, "shlwapi.lib")
    ole32          # #pragma comment(lib, "ole32.lib") and one bare "ole32"
    windowscodecs  # #pragma comment(lib, "windowscodecs")
    hid            # #pragma comment(lib, "hid")
    setupapi       # #pragma comment(lib, "setupapi")
    uuid           # #pragma comment(lib, "uuid.lib")
    avrt           # #pragma comment(lib, "avrt.lib")
    winmm          # #pragma comment(lib, "winmm.lib")
    bcrypt         # #pragma comment(lib, "bcrypt")
    dinput8        # XInput/DirectInput fallbacks in the input code
    # always-needed mingw baseline
    advapi32 shell32 gdi32 oleaut32 imm32 ws2_32 version
)

# --- xaudio2: the pragma asks for xaudio2.lib, llvm-mingw ships libxaudio2_9.a / libxaudio2_8.a ---------------------
# Unlike the other pragmas this one is *not* silently dropped: clang emits a .drectve section with
# /DEFAULTLIB:xaudio2.lib even for the mingw target (verified: objdump -s -j .drectve on
# audio_xaudio2.cpp.obj). lld then looks for libxaudio2.a, which llvm-mingw does not have.
# build.sh copies libxaudio2_9.a to a cache folder as libxaudio2.a and passes its folder as NXRT_MINGW_XAUDIO2_DIR; without it the
# directory of the earlier mingw port (port/deps/xaudio2, same alias archive) is used when it is there.
set(NXRT_MINGW_XAUDIO2_DIR "" CACHE PATH "folder holding libxaudio2.a, an alias archive of llvm-mingw's libxaudio2_9.a")
if(NOT NXRT_MINGW_XAUDIO2_DIR AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/../../../../port/deps/xaudio2/libxaudio2.a")
    # relative to this file: <project>/repo/third_party/fefw-recomp/runtime/cmake -> <project>/port/deps/xaudio2
    get_filename_component(_nxrt_xa "${CMAKE_CURRENT_LIST_DIR}/../../../../port/deps/xaudio2" ABSOLUTE)
    set(NXRT_MINGW_XAUDIO2_DIR "${_nxrt_xa}")
endif()
if(EXISTS "${NXRT_MINGW_XAUDIO2_DIR}/libxaudio2.a")
    # The .drectve /DEFAULTLIB:xaudio2.lib is resolved by name through the linker's *search paths*,
    # so passing the archive by absolute path is not enough: the directory has to be on -L as well.
    link_directories("${NXRT_MINGW_XAUDIO2_DIR}")
    list(APPEND NXRT_MINGW_SYSTEM_LIBS "${NXRT_MINGW_XAUDIO2_DIR}/libxaudio2.a")
    message(STATUS "nxrt(mingw): xaudio2 from ${NXRT_MINGW_XAUDIO2_DIR}/libxaudio2.a (alias of libxaudio2_9.a)")
else()
    message(WARNING "nxrt(mingw): no libxaudio2.a in ${NXRT_MINGW_XAUDIO2_DIR}; the .drectve of audio_xaudio2.cpp will fail to link "
                    "(copy llvm-mingw's x86_64-w64-mingw32/lib/libxaudio2_9.a to <dir>/libxaudio2.a and pass -DNXRT_MINGW_XAUDIO2_DIR=<dir>)")
endif()

# --- vulkan-1: NO import library needed ------------------------------------------------------------
# volk (nxrt_volk) declares every vkXxx entry point as a global function-pointer *variable*
# (volk.c: "PFN_vkCreateInstance vkCreateInstance;") and fills them from vulkan-1.dll itself through
# LoadLibraryA/GetProcAddress in volkInitialize(). Linking an import library for vulkan-1 therefore
# produces "duplicate symbol: vkCreateInstance" against libnxrt_volk.a. Wine's own
# /usr/lib/wine/x86_64-windows/libvulkan-1.a is a Wine-internal stub and is not usable either.
# Nothing to add here; the loader resolves vulkan-1.dll at run time.

# --- static C++ runtime ----------------------------------------------------------------------------
# By default llvm-mingw links libc++ and libunwind as DLLs (libc++.dll, libunwind.dll), which then have
# to sit next to every executable. The project asks for a static CRT (/MT) so that players need no
# redistributable, so link the C++ runtime statically here as well: -static pulls in libc++.a,
# libc++abi.a, libunwind.a and the mingw static CRT, leaving only Windows API DLLs as imports.
# Exported through NXRT_MINGW_EXE_LINK_OPTIONS for the executables' link-option sites.
set(NXRT_MINGW_EXE_LINK_OPTIONS -static "LINKER:--disable-high-entropy-va")
# Why --disable-high-entropy-va: the project asks for /HIGHENTROPYVA:NO so that host allocations stay
# below 2^39 and the guest ranges at 0x71_0000_0000 are free. src/ipc/hipc.cpp rejects any X / A / B / W
# address above 39 bits ("A/B/W address above 39 bits"), and lld enables HIGH_ENTROPY_VA by default,
# which makes host buffers land above 39 bits and fails the ipc / svc_acc / svc_am / ... groups.

# --- extra libs for executables -----------------------------------------------------------------
# Nothing beyond the list above today; kept as a hook so the link-option sites stay uniform.
set(NXRT_MINGW_EXTRA_LIBS "")

# --- case-sensitive include shims --------------------------------------------------------------
# third_party/nvidia_streamline/include/sl_security.h includes <Softpub.h>; mingw-w64 ships only
# <softpub.h> and the Linux file system is case sensitive.
set(NXRT_MINGW_SHIM_DIR "${CMAKE_CURRENT_LIST_DIR}/mingw-shim")

message(STATUS "nxrt(mingw): system import libraries: ${NXRT_MINGW_SYSTEM_LIBS}")

set(NXRT_MINGW_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}")   # this file's directory (CMAKE_CURRENT_LIST_DIR is
                                                        # re-evaluated per including file inside a function body)

# --- linker map: MSVC format vs lld format -------------------------------------------------------
# src/diag/symbols.cpp only accepts a map that carries "Timestamp is <8 hex digits>" (map_matches_module),
# otherwise it treats the map as belonging to another build and drops it, and tests/test_crash.cpp fails
# with "nxrt_tests.map not loaded". lld's /MAP output has no such line. nxrt_mingw_stamp_map(<target>)
# prepends it in a POST_BUILD step, reading the timestamp from the linked image.
#
# NOTE: this only satisfies the timestamp gate. symbols.cpp's parse_line() expects the MSVC map layout
# ("<seg>:<off> <len>H <section> <class>" plus 16-digit absolute addresses) and lld writes a different
# table ("Address Size Align Out In Symbol"), so the symbol table itself still does not parse. See
# port/PORT_REPORT.md, "known gaps".
function(nxrt_mingw_stamp_map target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNXRT_MAP=$<TARGET_FILE:${target}>.map -DNXRT_EXE=$<TARGET_FILE:${target}> -P "${NXRT_MINGW_CMAKE_DIR}/mingw_stamp_map.cmake"
        VERBATIM)
endfunction()
