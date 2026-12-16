# SPDX-License-Identifier: GPL-3.0-or-later
# nxrt: game-independent runtime skeleton (OS/HLE layer) for the Metroid Prime Remastered static recompilation.
# Build: scripts\build.ps1   (clang-cl + Ninja, Release)   Test: ctest --test-dir build\release
# Linux and llvm-mingw cross builds: build.sh / run.sh in the project directory that holds this checkout.
cmake_minimum_required(VERSION 3.25)
# Static MSVC runtime (/MT): players need no Visual C++ Redistributable. Set before project() so every target below, third-party code
# included, uses it; the libraries this one links must agree (a mismatch is a link error). MSVC only: llvm-mingw has no vcruntime (its
# C++ runtime is linked statically, cmake/mingw_compat.cmake) and Linux uses the system runtime.
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
project(nxrt C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

option(NXRT_BUILD_TESTS "Build the nxrt_tests executable and register its CTest entries" ON)

# The generated-code ABI header (Ctx, call_indirect, ...) lives in the recompiler (recomp/include/nxrecomp/).
# Found next to the checkout (../recomp) or, for a git worktree under runtime-wt/<name>, two levels up (../../recomp).
set(NXRT_RECOMP_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../recomp/include" CACHE PATH "Directory that holds nxrecomp/")
if(NOT EXISTS "${NXRT_RECOMP_INCLUDE}/nxrecomp/ctx.h" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include/nxrecomp/ctx.h")
    get_filename_component(_nxrt_ri "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include" ABSOLUTE)
    set(NXRT_RECOMP_INCLUDE "${_nxrt_ri}" CACHE PATH "Directory that holds nxrecomp/" FORCE)
endif()

# ---- compiler flags, per toolchain --------------------------------------------------------------------------------
# MSVC / clang-cl keep the MSVC driver's options. clang with a GNU-style driver (llvm-mingw, Linux) takes the -W options the native
# port was built and run with; -fms-extensions only on mingw, where __try/__except is real (src/diag/stackwalk.cpp,
# src/gfx/nvn/nvn_tex_edit.cpp, nvn_texprep.cpp, src/testtools/tt_game.cpp). NOMINMAX / WIN32_LEAN_AND_MEAN only on Windows.
if(MSVC)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(/W3 -Wno-unused-parameter -Wno-missing-field-initializers -Wno-cast-function-type-mismatch
                            -Wno-cast-function-type-strict -Wno-language-extension-token)
    endif()
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
elseif(MINGW)
    add_compile_options(-Wall -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unknown-pragmas -Wno-cast-function-type
                        -Wno-deprecated-declarations -Wno-invalid-offsetof -fno-strict-aliasing -fms-extensions)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
else()
    add_compile_options(-Wall -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unknown-pragmas -Wno-cast-function-type
                        -Wno-deprecated-declarations -Wno-invalid-offsetof -fno-strict-aliasing)
    add_compile_definitions(_GNU_SOURCE)
    if(ANDROID)
        # The NDK adds -Werror=format-security on top of the project's warning flags; the generic tracing lambda in
        # tt_core.cpp forwards a runtime format string (safe: its arguments are the matching variadic pack).
        add_compile_options(-Wno-error=format-security)
    endif()
endif()

option(NXRT_BUILD_GFX "Build the graphics shell (SDL3 + Vulkan + NVN front end, src/gfx, cmake/gfx.cmake)" ON)
# Game modules (games/<id>/, docs/GAME_BOUNDARY.md): the title-specific code a game exe links. The test executables register one of them, so
# the tests of the base run against that game's tables (title facts, sites, probes, hooks) as the game exe does.
option(NXRT_BUILD_GAMES "Build the game modules in games/" ON)
set(NXRT_GAMES "fefw" CACHE STRING "ids of the game modules to build (games/<id>/), a list")
set(NXRT_TEST_GAME "fefw" CACHE STRING "id of the game module the test executables register (empty: none)")
if(NOT NXRT_BUILD_GAMES OR NOT NXRT_TEST_GAME IN_LIST NXRT_GAMES)
    set(NXRT_TEST_GAME "")      # the test game must be one of the modules built
endif()

# ---- the platform layer (cmake/os.cmake: the static library nxrt_os) -----------------------------------------------
# src/os/win on Windows, src/os/posix elsewhere. Every runtime source is written against include/nxrt/os.h and links this.
set(NXRT_OS_BACKEND "win")
if(NOT WIN32)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(NXRT_OS_BACKEND "posix")
    elseif(UNIX)
        set(NXRT_OS_BACKEND "posix")
    else()
        message(FATAL_ERROR "nxrt: no platform backend for system '${CMAKE_SYSTEM_NAME}' (src/os/win for Windows, src/os/posix for Linux)")
    endif()
endif()
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/os/${NXRT_OS_BACKEND}")
    # Not a broken build: the backend sources have not been delivered (yet). Named so that it cannot be mistaken for a source error.
    message(FATAL_ERROR "nxrt: platform backend sources missing: ${CMAKE_CURRENT_SOURCE_DIR}/src/os/${NXRT_OS_BACKEND} "
                        "(include/nxrt/os.h declares the API; src/os/${NXRT_OS_BACKEND}/*.cpp implements it)")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/os.cmake")
    message(FATAL_ERROR "nxrt: cmake/os.cmake is missing: it defines the static library nxrt_os from src/os/${NXRT_OS_BACKEND}/*.cpp")
endif()
include(cmake/os.cmake)

file(GLOB_RECURSE NXRT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/gfx/")   # the graphics shell is its own library (cmake/gfx.cmake)
list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/os/win/")    # the platform backends are nxrt_os (cmake/os.cmake)
list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/os/posix/")
add_library(nxrt STATIC ${NXRT_SOURCES})
target_include_directories(nxrt PUBLIC include)
if(EXISTS "${NXRT_RECOMP_INCLUDE}")
    target_include_directories(nxrt PUBLIC "${NXRT_RECOMP_INCLUDE}")
endif()
# The platform layer and the system libraries its backends and the runtime's remaining #pragma comment(lib) users need. The mingw list
# is cmake/mingw_compat.cmake (a pragma comment(lib) emits no link directive there, so every library is named explicitly).
target_link_libraries(nxrt PUBLIC nxrt_os)
if(MSVC)
    target_link_libraries(nxrt PUBLIC psapi)
elseif(MINGW)
    include(cmake/mingw_compat.cmake)
    target_link_libraries(nxrt PUBLIC ${NXRT_MINGW_SYSTEM_LIBS})
else()
    find_package(Threads REQUIRED)
    target_link_libraries(nxrt PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()
# FFmpeg as the hardware movie decoder (src/media/video_ffmpeg.cpp): the emulators do it this way - libavcodec with
# D3D11VA on NVIDIA and Vulkan elsewhere. Off unless a build of FFmpeg is pointed at.
set(NXRT_FFMPEG_DIR "" CACHE PATH "FFmpeg shared build (include/, lib/avcodec.lib) for the hardware movie decoder")
if(NXRT_FFMPEG_DIR AND EXISTS "${NXRT_FFMPEG_DIR}/include/libavcodec/avcodec.h")
    target_include_directories(nxrt PRIVATE "${NXRT_FFMPEG_DIR}/include")
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_FFMPEG=1)
    target_link_libraries(nxrt PUBLIC "${NXRT_FFMPEG_DIR}/lib/avcodec.lib" "${NXRT_FFMPEG_DIR}/lib/avutil.lib")
    message(STATUS "nxrt: hardware movie decoder from FFmpeg at ${NXRT_FFMPEG_DIR}")
endif()
include(cmake/media_deps.cmake)   # libvpx for the Switch 2 video decoders (optional)
# The third-party pins of the graphics shell. Included here, unconditionally: the core runtime itself uses SDL3 (the audio sinks of
# src/services), so nxrt needs the SDL3 targets whether or not the graphics shell is built (cmake/gfx.cmake, NXRT_BUILD_GFX).
include(cmake/gfx_deps.cmake)

# ---- executables' link options, per toolchain -----------------------------------------------------------------------
# nxrt_link_options(<target> [MAIN_STACK]) sets what every executable that hosts guest code needs: a linker map next to the exe (the crash
# handler and the watchdog name host code from it), host allocations kept low (HIGHENTROPYVA:NO / --disable-high-entropy-va) so the guest
# ranges at 0x71_0000_0000 and up stay free, and a 64 MiB main stack (the console's; lifted code runs deep). A test executable that does
# not host guest threads takes the 8 MiB one.
function(nxrt_link_options target)
    cmake_parse_arguments(O "MAIN_STACK" "" "" ${ARGN})
    if(O_MAIN_STACK)
        set(_stack 67108864)
    else()
        set(_stack 8388608)
    endif()
    if(MSVC)
        target_link_options(${target} PRIVATE "/MAP" "/STACK:${_stack}" /HIGHENTROPYVA:NO /DEBUG)
    elseif(MINGW)
        target_link_options(${target} PRIVATE "LINKER:-Map=$<TARGET_FILE_NAME:${target}>.map" "LINKER:--stack,${_stack}" -g
                             ${NXRT_MINGW_EXE_LINK_OPTIONS} ${NXRT_MINGW_EXTRA_LIBS})
        nxrt_mingw_stamp_map(${target})
    else()
        # GNU ld / lld: a map next to the exe and the PT_GNU_STACK size of the main thread. -g keeps the symbols the map and the
        # crash handler read. --export-dynamic puts the executable's symbols in .dynsym: the crash handler and the watchdog name host
        # frames through the dynamic loader (dladdr) on this host, which otherwise resolves only symbols that are referenced
        # dynamically (a static executable has none), and the symbolisation tests assert on function names of the test binary.
        target_link_options(${target} PRIVATE "-Wl,-Map=$<TARGET_FILE_NAME:${target}>.map" "-Wl,-z,stack-size=${_stack}" -g
                             -Wl,--export-dynamic)
    endif()
endfunction()

if(NXRT_BUILD_TESTS)
    enable_testing()
    file(GLOB NXRT_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    # The platform layer's own tests (tests/os/*.cpp, group os) run in the same executable.
    file(GLOB NXRT_OS_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/os/*.cpp")
    list(APPEND NXRT_TEST_SOURCES ${NXRT_OS_TEST_SOURCES})
    # The tests of the test game's own runtime-side code (games/<id>/tests/core) run in the same executable.
    if(NXRT_TEST_GAME)
        file(GLOB NXRT_GAME_CORE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/games/${NXRT_TEST_GAME}/tests/core/*.cpp")
        list(APPEND NXRT_TEST_SOURCES ${NXRT_GAME_CORE_TEST_SOURCES})
    endif()
    add_executable(nxrt_tests ${NXRT_TEST_SOURCES})
    target_include_directories(nxrt_tests PRIVATE tests)
    # nxrt calls into the graphics shell (switch2.cpp: HDR metadata, tt_core.cpp: screenshot writes), so the tests link it when it is built
    target_link_libraries(nxrt_tests PRIVATE nxrt $<TARGET_NAME_IF_EXISTS:nxrt_gfx>)
    target_compile_definitions(nxrt_tests PRIVATE NXRT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    nxrt_link_options(nxrt_tests MAIN_STACK)

    # One CTest entry per test group; the group names are listed by `nxrt_tests --list`. The list is read at configure
    # time from the NXTEST_GROUP lines of the test sources so that CMake needs no edit when a group is added.
    set(NXRT_GROUPS "")
    foreach(src ${NXRT_TEST_SOURCES})
        file(STRINGS "${src}" lines REGEX "^NXTEST_GROUP\\(")
        foreach(l ${lines})
            string(REGEX REPLACE "^NXTEST_GROUP\\(([a-z0-9_]+)\\).*$" "\\1" g "${l}")
            list(APPEND NXRT_GROUPS ${g})
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES NXRT_GROUPS)
    foreach(g ${NXRT_GROUPS})
        add_test(NAME ${g} COMMAND nxrt_tests ${g} WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(${g} PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
    endforeach()
    # RUN_SERIAL for every group of this executable: the core tests share the machine in ways a parallel ctest run breaks. Some
    # measure scheduling (kernel_threads counts the scheduler's samples per processor in a fixed time: it fails with too few samples
    # whenever other test processes run alongside, and passes every time it runs alone), some pin guest threads to fixed host
    # processors or raise their priority class (kernel_sync, kernel_busy_mutex), and several start child processes of this
    # executable. Measured: 5 of 83 groups do not pass with `ctest -j8`, 4 of 83 one after another, and the extra one is a timing
    # test (the 4 fail both ways). The whole group set takes about a minute serially. The graphics tests (cmake/gfx.cmake) stay
    # parallel except the two that already are marked.
    message(STATUS "nxrt test groups: ${NXRT_GROUPS}")

    # Lifted-code integration tests (tests/lift): need the recompiler, its Python environment and the AArch64 clang.
    option(NXRT_BUILD_LIFT_TESTS "Lift test programs with nxrecomp and run them on the runtime (CTest entries lift_*)" ON)
    set(_nxrt_lift_python "${CMAKE_CURRENT_SOURCE_DIR}/../tools/.venv/Scripts/python.exe")
    if(NOT WIN32)
        set(_nxrt_lift_python "${CMAKE_CURRENT_SOURCE_DIR}/../tools/.venv/bin/python")
    endif()
    if(NXRT_BUILD_LIFT_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../recomp/cmake/NxRecomp.cmake" AND EXISTS "${_nxrt_lift_python}")
        # the Python the lift steps run with (NxRecomp.cmake defaults to the Windows venv path)
        set(NX_PYTHON "${_nxrt_lift_python}" CACHE FILEPATH "Python with the nxrecomp requirements")
        add_subdirectory(tests/lift)
    else()
        message(STATUS "nxrt: lifted-code integration tests (tests/lift) are off: ../recomp or ../tools/.venv not found")
    endif()
endif()

if(NXRT_BUILD_GFX)
    include(cmake/gfx.cmake)
endif()

if(NXRT_BUILD_GAMES)
    foreach(_game ${NXRT_GAMES})
        if(NOT IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/games/${_game}")
            message(FATAL_ERROR "nxrt: game module '${_game}' not found (expected games/${_game}/ under ${CMAKE_CURRENT_SOURCE_DIR})")
        endif()
        add_subdirectory(games/${_game})
    endforeach()
endif()

# ---- the launcher's game module -------------------------------------------------------------------------------------
# The launcher's branding and factory settings are the data part of one game module and its launcher.rc (version info, manifest).
# NXRT_LAUNCHER_GAME defaults to the first module built. A module without a launcher.rc (xc3ns2 has none) brands the launcher with its
# data library only; the resource file is added only when it exists. Without that module the launcher builds unbranded.
if(NOT NXRT_LAUNCHER_GAME AND NXRT_GAMES)
    list(GET NXRT_GAMES 0 NXRT_LAUNCHER_GAME)
endif()
if(TARGET mpr_launcher AND NXRT_LAUNCHER_GAME AND TARGET nxrt_game_${NXRT_LAUNCHER_GAME}_data)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/games/${NXRT_LAUNCHER_GAME}/launcher.rc")
        target_sources(mpr_launcher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/games/${NXRT_LAUNCHER_GAME}/launcher.rc")
        if(MSVC)
            target_link_options(mpr_launcher PRIVATE /MANIFEST:NO)   # launcher.rc carries the manifest
        endif()
    endif()
    target_link_libraries(mpr_launcher PRIVATE nxrt_game_${NXRT_LAUNCHER_GAME}_data)
    target_compile_definitions(mpr_launcher PRIVATE NXRT_LAUNCHER_GAME_REGISTER=nxrt_register_game_${NXRT_LAUNCHER_GAME}_data)
endif()

# Each test executable registers the most of the test game it links: the data part (launcher tests), the core part (runtime tests), the whole
# module (graphics tests). tests/test_main.cpp calls NXRT_TEST_GAME_REGISTER before the first test.
if(NXRT_BUILD_TESTS AND NXRT_TEST_GAME)
    set(_g "${NXRT_TEST_GAME}")
    foreach(pair "nxrt_tests;nxrt_game_${_g}_core;nxrt_register_game_${_g}_core" "nxrt_gfx_tests;nxrt_game_${_g};nxrt_register_game_${_g}"
                 "mpr_launcher_tests;nxrt_game_${_g}_data;nxrt_register_game_${_g}_data")
        list(GET pair 0 exe)
        list(GET pair 1 lib)
        list(GET pair 2 fn)
        if(TARGET ${exe} AND TARGET ${lib})
            target_link_libraries(${exe} PRIVATE ${lib})
            target_compile_definitions(${exe} PRIVATE NXRT_TEST_GAME_REGISTER=${fn})
        endif()
    endforeach()
endif()
