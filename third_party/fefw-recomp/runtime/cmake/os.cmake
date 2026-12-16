# SPDX-License-Identifier: GPL-3.0-or-later
# The platform layer (nxrt::os, include/nxrt/os.h): one static library, the backend of the host.
#   Windows: src/os/win/*.cpp   (MSVC, clang-cl, llvm-mingw)
#   Linux:   src/os/posix/*.cpp
# The top-level CMakeLists includes this file and links nxrt against nxrt_os. src/os/sync.cpp (the runtime's own
# nxrt::sync) is not part of the platform layer and stays in the main nxrt sources.
#
# The compile definitions the Windows backend needs (NOMINMAX, WIN32_LEAN_AND_MEAN) come from the top-level file;
# _GNU_SOURCE is likewise defined project-wide on Linux.

file(GLOB NXRT_OS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/os/win/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/os/posix/*.cpp")
if(WIN32)
    list(FILTER NXRT_OS_SOURCES INCLUDE REGEX "/src/os/win/")
else()
    list(FILTER NXRT_OS_SOURCES INCLUDE REGEX "/src/os/posix/")
endif()

add_library(nxrt_os STATIC ${NXRT_OS_SOURCES})
target_include_directories(nxrt_os PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

# SEH (__try / __except) is real on the Windows targets: the backend's guarded_run uses it.
if(WIN32 AND NOT MSVC)
    target_compile_options(nxrt_os PRIVATE -fms-extensions)
endif()

if(WIN32)
    # psapi: process memory and handle counts; dbghelp: symbols; bcrypt: random bytes; winmm + avrt: the
    # multimedia class scheduling (mm_thread_boost) and the timer resolution; ole32: COM in the runtime.
    target_link_libraries(nxrt_os PUBLIC psapi dbghelp bcrypt winmm avrt ole32)
    if(MSVC)
        target_compile_definitions(nxrt_os PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
elseif(ANDROID)
    # Bionic folds librt into libc; the Android backend adds logcat and the NDK's Android API library.
    find_package(Threads REQUIRED)
    target_link_libraries(nxrt_os PUBLIC Threads::Threads ${CMAKE_DL_LIBS} log android)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(nxrt_os PUBLIC Threads::Threads ${CMAKE_DL_LIBS} rt)
endif()
