# SPDX-License-Identifier: GPL-3.0-or-later
# The host media libraries of the runtime. Windows takes them prebuilt from a vcpkg install with the static MSVC runtime (/MT), like
# everything else there; Linux takes the distribution's packages through pkg-config.
if(NOT WIN32 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_nxrt_media_linux TRUE)
else()
    set(_nxrt_media_linux FALSE)
endif()
if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(_nxrt_media_android TRUE)
else()
    set(_nxrt_media_android FALSE)
endif()

# libvpx (BSD-3-Clause; x86inc macros ISC) for the host nn::codec VP9/VP8 decoders (src/media/video_codec.cpp).
# Windows: libvpx builds with its own configure script, not CMake, so it is taken prebuilt from vcpkg, static with the static MSVC
# runtime (/MT) like everything else here:
#     vcpkg install libvpx:x64-windows-static        (vcpkg port libvpx 1.16.0#3)
# NXRT_LIBVPX_ROOT points at that install (default: C:/vcpkg, then $VCPKG_ROOT) (the folder with include/vpx and lib/vpx.lib). Without it
# the runtime builds without the decoders (NXRT_HAVE_LIBVPX=0) and Switch 2 movies are left out.
# Linux: REQUIRED. The VP9 cutscenes depend on it; find_library alone is not enough (it finds /lib/libvpx.so while the header stays
# NOTFOUND, the build silently falls through to NXRT_HAVE_LIBVPX=0 and every VP9 cutscene comes out black), so it is found through
# pkg-config, header and library together.
set(NXRT_LIBVPX_ROOT "" CACHE PATH "vcpkg x64-windows-static install with libvpx (include/vpx, lib/vpx.lib); empty: look in the usual places")
if(_nxrt_media_linux)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NXRT_VPX REQUIRED IMPORTED_TARGET vpx)
    message(STATUS "nxrt: libvpx ${NXRT_VPX_VERSION} via pkg-config (host VP9/VP8 decoders)")
    target_link_libraries(nxrt PUBLIC PkgConfig::NXRT_VPX)
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=1)
elseif(_nxrt_media_android)
    # Android: the NDK sysroot built by android/build_media.sh (build/android-deps/sysroot), found through the explicit
    # root the Android build passes. Same static archives are linked by android/build.sh.
    set(_nxrt_media_root "${NXRT_ANDROID_DEPS_ROOT}")
    # Explicit paths: with the NDK toolchain find_library re-rooting, the cached result was the host /lib/libvpx.so.
    set(NXRT_LIBVPX_INCLUDE "${_nxrt_media_root}/include")
    set(NXRT_LIBVPX_LIB "${_nxrt_media_root}/lib/libvpx.a")
    if(EXISTS "${NXRT_LIBVPX_INCLUDE}/vpx/vpx_decoder.h" AND EXISTS "${NXRT_LIBVPX_LIB}")
        message(STATUS "nxrt: libvpx ${NXRT_LIBVPX_LIB} (Android host VP9/VP8 decoders)")
        target_include_directories(nxrt SYSTEM PRIVATE "${NXRT_LIBVPX_INCLUDE}")
        target_link_libraries(nxrt PUBLIC "${NXRT_LIBVPX_LIB}")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=1)
    else()
        message(STATUS "nxrt: libvpx not found in ${_nxrt_media_root}: no Android host video decoders")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=0)
    endif()
else()
    set(_nxrt_vpx_roots "${NXRT_LIBVPX_ROOT}" "C:/vcpkg/installed/x64-windows-static")
    if(DEFINED ENV{VCPKG_ROOT})
        list(APPEND _nxrt_vpx_roots "$ENV{VCPKG_ROOT}/installed/x64-windows-static")
    endif()
    list(TRANSFORM _nxrt_vpx_roots APPEND "/include" OUTPUT_VARIABLE _nxrt_vpx_inc)
    list(TRANSFORM _nxrt_vpx_roots APPEND "/lib" OUTPUT_VARIABLE _nxrt_vpx_lib)
    # The vcpkg-style roots below are host paths, but a cross-compiling toolchain sets
# CMAKE_FIND_ROOT_PATH_MODE_LIBRARY/INCLUDE to ONLY, which re-roots every find_* under its sysroot - so these
# searches came back NOTFOUND even with the header and archive sitting in the named directory (XC3 Windows CI,
# where the toolchain re-rooted /home/runner/.../build/codec under /opt/llvm-mingw). NO_CMAKE_FIND_ROOT_PATH
# opts these five calls out of that re-rooting; the paths are explicit and already NO_DEFAULT_PATH, so nothing
# else is searched.
find_path(NXRT_LIBVPX_INCLUDE vpx/vpx_decoder.h PATHS ${_nxrt_vpx_inc} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(NXRT_LIBVPX_LIB NAMES vpx vpxmt PATHS ${_nxrt_vpx_lib} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NXRT_LIBVPX_INCLUDE AND NXRT_LIBVPX_LIB)
        message(STATUS "nxrt: libvpx ${NXRT_LIBVPX_LIB} (host VP9/VP8 decoders)")
        target_include_directories(nxrt SYSTEM PRIVATE "${NXRT_LIBVPX_INCLUDE}")
        target_link_libraries(nxrt PUBLIC "${NXRT_LIBVPX_LIB}")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=1)
    else()
        message(STATUS "nxrt: libvpx not found (looked in: ${_nxrt_vpx_roots}): no host video decoders")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=0)
    endif()
endif()

# libvorbis (BSD-3-Clause) for the movie player's sound (src/media/movie_adec.cpp, movie::AudioDecoder). Prebuilt from vcpkg
# like libvpx:  vcpkg install libvorbis:x64-windows-static
# NXRT_VORBIS_ROOT points at that install (default: C:/vcpkg, then $VCPKG_ROOT). Without it the film is silent
# (NXRT_HAVE_VORBIS=0) and the picture is unaffected; the release project (xc2/release) detects the same library on its own.
# Linux: REQUIRED. Without it the film's audio track never advances, so the player never sees every track end and forces its
# hand-back after ~35 s - the second cutscene of a pair looks frozen.
set(NXRT_VORBIS_ROOT "" CACHE PATH "vcpkg x64-windows-static install with libvorbis (include/vorbis, lib/vorbis.lib); empty: look in the usual places")
if(_nxrt_media_linux)
    pkg_check_modules(NXRT_VORBIS REQUIRED IMPORTED_TARGET vorbis)
    pkg_check_modules(NXRT_OGG REQUIRED IMPORTED_TARGET ogg)
    message(STATUS "nxrt: libvorbis ${NXRT_VORBIS_VERSION} + libogg ${NXRT_OGG_VERSION} via pkg-config (movie audio)")
    target_link_libraries(nxrt PUBLIC PkgConfig::NXRT_VORBIS PkgConfig::NXRT_OGG)
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_VORBIS=1)
elseif(_nxrt_media_android)
    set(NXRT_VORBIS_INCLUDE "${_nxrt_media_root}/include")
    set(NXRT_VORBIS_LIB "${_nxrt_media_root}/lib/libvorbis.a")
    set(NXRT_OGG_LIB "${_nxrt_media_root}/lib/libogg.a")
    if(EXISTS "${NXRT_VORBIS_INCLUDE}/vorbis/codec.h" AND EXISTS "${NXRT_VORBIS_LIB}" AND EXISTS "${NXRT_OGG_LIB}")
        message(STATUS "nxrt: libvorbis ${NXRT_VORBIS_LIB} + libogg ${NXRT_OGG_LIB} (Android movie audio)")
        target_include_directories(nxrt SYSTEM PRIVATE "${NXRT_VORBIS_INCLUDE}")
        target_link_libraries(nxrt PUBLIC "${NXRT_VORBIS_LIB}" "${NXRT_OGG_LIB}")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_VORBIS=1)
    else()
        message(STATUS "nxrt: libvorbis/libogg not found in ${_nxrt_media_root}: the film stays silent")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_VORBIS=0)
    endif()
else()
    set(_nxrt_vorbis_roots "${NXRT_VORBIS_ROOT}" "C:/vcpkg/installed/x64-windows-static")
    if(DEFINED ENV{VCPKG_ROOT})
        list(APPEND _nxrt_vorbis_roots "$ENV{VCPKG_ROOT}/installed/x64-windows-static")
    endif()
    list(TRANSFORM _nxrt_vorbis_roots APPEND "/include" OUTPUT_VARIABLE _nxrt_vorbis_inc)
    list(TRANSFORM _nxrt_vorbis_roots APPEND "/lib" OUTPUT_VARIABLE _nxrt_vorbis_lib)
    find_path(NXRT_VORBIS_INCLUDE vorbis/codec.h PATHS ${_nxrt_vorbis_inc} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(NXRT_VORBIS_LIB NAMES vorbis PATHS ${_nxrt_vorbis_lib} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_library(NXRT_OGG_LIB NAMES ogg PATHS ${_nxrt_vorbis_lib} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NXRT_VORBIS_INCLUDE AND NXRT_VORBIS_LIB AND NXRT_OGG_LIB)
        message(STATUS "nxrt: libvorbis ${NXRT_VORBIS_LIB} (movie audio)")
        target_include_directories(nxrt SYSTEM PRIVATE "${NXRT_VORBIS_INCLUDE}")
        target_link_libraries(nxrt PUBLIC "${NXRT_VORBIS_LIB}" "${NXRT_OGG_LIB}")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_VORBIS=1)
    else()
        message(STATUS "nxrt: libvorbis not found (looked in: ${_nxrt_vorbis_roots}): the film stays silent")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_VORBIS=0)
    endif()
endif()

# dav1d (BSD-2-Clause, third_party/dav1d) for the Switch 2 movie player's AV1 decoder (src/media/movie_vdec.cpp): built from source, C only.
option(NXRT_DAV1D "Build dav1d for AV1 movies (src/media/movie_vdec.cpp)" ON)
if(NXRT_DAV1D)
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../third_party/dav1d" "${CMAKE_BINARY_DIR}/third_party/dav1d")
    target_link_libraries(nxrt PUBLIC nxrt_dav1d)
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_DAV1D=1)
else()
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_DAV1D=0)
endif()
