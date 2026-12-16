# SPDX-License-Identifier: GPL-3.0-or-later
# Pinned third-party sources for the graphics shell (S4b). Every archive is fetched by URL and checked against a
# SHA256. The archives are cached in NXRT_DEPS_DIR (shared by checkouts and worktrees, survives a clean build); the
# extracted sources and the SDL build live in the build directory. Licences and pins are listed in THIRD_PARTY_NOTICES.md and README.md.
include(FetchContent)
if(WIN32)
    set(_nxrt_deps_default "$ENV{LOCALAPPDATA}/nxrt/deps")
else()
    set(_nxrt_deps_default "$ENV{HOME}/.cache/nxrt/deps")   # Linux: no LOCALAPPDATA
endif()
set(NXRT_DEPS_DIR "${_nxrt_deps_default}" CACHE PATH "Where the pinned third-party sources are downloaded to")
set(FETCHCONTENT_QUIET OFF)
set(CMAKE_POLICY_DEFAULT_CMP0135 NEW)   # extracted files take the time of extraction

# SDL 3.4.18 (zlib licence), released 2026-10-02. Built from source as a static library, or taken from the system
# (option NXRT_SYSTEM_SDL3; Linux distributions ship SDL3 with a pkg-config file).
FetchContent_Declare(sdl3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3)
# Vulkan-Headers vulkan-sdk-1.4.363.0 (Apache-2.0 OR MIT)
FetchContent_Declare(vulkan_headers
    URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.363.0.zip
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=f4be95220ff0ee0b1c620301ff4fe9ae48592d71f4c30f2d5c571351a153ae81
    SOURCE_SUBDIR none)
# volk vulkan-sdk-1.4.363.0 (MIT)
FetchContent_Declare(volk
    URL https://github.com/zeux/volk/archive/refs/tags/vulkan-sdk-1.4.363.0.zip
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=889b90fdcbe9cee7b118339d640c6895b7be5c920d309c44b744692063275b3d
    SOURCE_SUBDIR none)
# VulkanMemoryAllocator v3.4.0 (MIT)
FetchContent_Declare(vma
    URL https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.4.0.zip
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=ce9a61ea5e72284ac9ccc152c214eef381ab57bfd7383f20232e5a652e3afda6
    SOURCE_SUBDIR none)
# Dear ImGui v1.92.9b (MIT)
FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9b.zip
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=e1c46d676c2bcb7ced847ba27f50553e33a19db97b3cadaec7f8be64449139f8
    SOURCE_SUBDIR none)

# zstd: the shader preload pack (src/gfx/nvn/nvn_shaders.cpp). The library sources only (no CLI, no x86-64 assembly).
FetchContent_Declare(zstd
    URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
    SOURCE_SUBDIR none)

# ---- SDL3: the pinned source build, or the system library ------------------------------------------------------------
# NXRT_SYSTEM_SDL3 (default on Linux): SDL3::SDL3-static is an INTERFACE target on the system SDL3 (pkg-config, sdl3 >= 3.2;
# the runtime only uses the stable SDL3 API) and the sdl3 source is not fetched. The other pins still come from
# FetchContent (-DFETCHCONTENT_SOURCE_DIR_<NAME>=... points them at an existing checkout).
if(ANDROID)
    # Android is hosted by SDL's SDLActivity: libSDL3.so is loaded by the Java side first and its native glue then calls
    # SDL_main in libmain.so. The runtime must use that same shared library (a second, static SDL3 inside libmain.so would
    # have no Android activity state), so android/build_deps.sh builds and installs SDL3 here before this configure.
    set(NXRT_ANDROID_SDL3_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../build/android-deps/sysroot" CACHE PATH
        "Android dependency sysroot built by android/build_deps.sh (include/, lib/libSDL3.so)")
    # NO_CMAKE_FIND_ROOT_PATH: the Android toolchain re-roots find_* under its sysroot; this is a host-built prefix.
    find_path(NXRT_ANDROID_SDL3_INCLUDE_DIR SDL3/SDL.h PATHS "${NXRT_ANDROID_SDL3_ROOT}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(NXRT_ANDROID_SDL3_LIBRARY NAMES SDL3 PATHS "${NXRT_ANDROID_SDL3_ROOT}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NOT NXRT_ANDROID_SDL3_INCLUDE_DIR OR NOT NXRT_ANDROID_SDL3_LIBRARY)
        message(FATAL_ERROR "nxrt: Android SDL3 not found under ${NXRT_ANDROID_SDL3_ROOT} (run android/build_deps.sh first, "
                            "or set NXRT_ANDROID_SDL3_ROOT to its sysroot)")
    endif()
    add_library(SDL3::SDL3-static SHARED IMPORTED)
    set_target_properties(SDL3::SDL3-static PROPERTIES
        IMPORTED_LOCATION "${NXRT_ANDROID_SDL3_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${NXRT_ANDROID_SDL3_INCLUDE_DIR}")
    add_library(SDL3::Headers INTERFACE IMPORTED)
    target_include_directories(SDL3::Headers INTERFACE "${NXRT_ANDROID_SDL3_INCLUDE_DIR}")
    message(STATUS "nxrt: Android SDL3 ${NXRT_ANDROID_SDL3_LIBRARY} (shared, from ${NXRT_ANDROID_SDL3_ROOT})")
elseif(NOT WIN32 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_nxrt_system_sdl3_default ON)
else()
    set(_nxrt_system_sdl3_default OFF)
endif()
option(NXRT_SYSTEM_SDL3 "Use the system SDL3 (pkg-config sdl3) instead of building the pinned SDL source" ${_nxrt_system_sdl3_default})
if(ANDROID)
    # Handled above: SDL3::SDL3-static is the shared library the Android activity loads.
elseif(NXRT_SYSTEM_SDL3)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NXRT_SDL3 REQUIRED IMPORTED_TARGET sdl3)
    add_library(SDL3::SDL3-static INTERFACE IMPORTED)
    target_link_libraries(SDL3::SDL3-static INTERFACE PkgConfig::NXRT_SDL3)
    # SDL3::Headers: the include directories only, for code that includes SDL3 headers without linking the library.
    add_library(SDL3::Headers INTERFACE IMPORTED)
    target_include_directories(SDL3::Headers INTERFACE ${NXRT_SDL3_INCLUDE_DIRS})
    message(STATUS "nxrt: system SDL3 ${NXRT_SDL3_VERSION} (pkg-config)")
else()
    # SDL: static, only what a game needs.
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
    set(SDL_DISABLE_INSTALL_DOCS ON CACHE BOOL "" FORCE)
    set(SDL_VENDOR_INFO "nxrt" CACHE STRING "" FORCE)
    FetchContent_MakeAvailable(sdl3)
endif()
# The other pins always come from FetchContent (with the build script's -DFETCHCONTENT_SOURCE_DIR_<NAME> overrides).
FetchContent_MakeAvailable(vulkan_headers volk vma imgui zstd)

file(GLOB NXRT_ZSTD_SOURCES "${zstd_SOURCE_DIR}/lib/common/*.c" "${zstd_SOURCE_DIR}/lib/compress/*.c" "${zstd_SOURCE_DIR}/lib/decompress/*.c")
add_library(nxrt_zstd STATIC ${NXRT_ZSTD_SOURCES})
target_include_directories(nxrt_zstd SYSTEM PUBLIC "${zstd_SOURCE_DIR}/lib")
target_compile_definitions(nxrt_zstd PRIVATE ZSTD_DISABLE_ASM)
set_target_properties(nxrt_zstd PROPERTIES C_STANDARD 11)

# volk (loader) next to the Vulkan headers; the Vulkan headers come from the pin, not from the installed SDK.
add_library(nxrt_volk STATIC "${volk_SOURCE_DIR}/volk.c")
target_include_directories(nxrt_volk SYSTEM PUBLIC "${volk_SOURCE_DIR}" "${vulkan_headers_SOURCE_DIR}/include")
target_compile_definitions(nxrt_volk PUBLIC VK_NO_PROTOTYPES)
if(WIN32)
    # SDL3 creates the window and the Vulkan surface (SDL_CreateVulkanSurface / vkCreateSurfaceKHR through SDL), so volk needs
    # only the function pointers; on Windows it also declares the Win32 WSI types the headers reference. No platform macro on
    # Linux: the Xlib / Wayland headers are not needed and may not be installed.
    target_compile_definitions(nxrt_volk PUBLIC VK_USE_PLATFORM_WIN32_KHR)
endif()
set_target_properties(nxrt_volk PROPERTIES C_STANDARD 11)

# VMA is header only; one translation unit in src/gfx defines VMA_IMPLEMENTATION.
add_library(nxrt_vma INTERFACE)
target_include_directories(nxrt_vma SYSTEM INTERFACE "${vma_SOURCE_DIR}/include")

# Dear ImGui core + its Vulkan backend (the platform side is fed from the nxrt input queue, so no SDL backend).
add_library(nxrt_imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp" "${imgui_SOURCE_DIR}/imgui_draw.cpp" "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp" "${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp")
target_include_directories(nxrt_imgui SYSTEM PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_compile_definitions(nxrt_imgui PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK)
target_link_libraries(nxrt_imgui PUBLIC nxrt_volk)

# The core runtime uses SDL3 itself (src/services/audio_sdl.cpp, audio_devices_sdl.cpp: the SDL audio sinks of the non-Windows hosts
# and the device list), so nxrt needs the SDL3 include directories to compile and the SDL3 library wherever it is linked without
# nxrt_gfx. With the graphics shell nxrt takes the headers only (nxrt_gfx brings the library to every executable that links it);
# without it (-DNXRT_BUILD_GFX=OFF) nxrt links the library itself, so nxrt_tests and the lift tests still link.
if(TARGET nxrt)
    if(NOT TARGET SDL3::Headers)
        message(FATAL_ERROR "nxrt: SDL3::Headers not defined (expected from the SDL3 build or from NXRT_SYSTEM_SDL3)")
    endif()
    if(NXRT_BUILD_GFX)
        target_link_libraries(nxrt PUBLIC SDL3::Headers)
    else()
        target_link_libraries(nxrt PUBLIC SDL3::SDL3-static)
    endif()
endif()
