#!/usr/bin/env bash
# Build the Android-arm64 media decoders used by the movie player into build/android-deps/sysroot:
#   libvpx.a    VP9/VP8 decoder (libvpx 1.17.0, BSD-3-Clause) for the switch 1-style nn::codec movies (XC3's opening VP9 film)
#   libvorbis.a / libogg.a  movie audio (libvorbis 1.3.7 / libogg 1.3.6, BSD-3-Clause)
# The tarballs are downloaded into build/deps-src on first use; existing libs are kept unless --rebuild is given.
# Run ./build.sh android afterwards so the runtime is configured with NXRT_HAVE_LIBVPX=1 / NXRT_HAVE_VORBIS=1.
set -euo pipefail
# shellcheck source=env.sh
source "$(cd "$(dirname "$(readlink -f "$0")")" && pwd)/env.sh"

JOBS="${JOBS:-$(nproc)}"
REBUILD=0
for a in "$@"; do
    case "$a" in
        --rebuild) REBUILD=1 ;;
        --jobs=*) JOBS="${a#--jobs=}" ;;
        -h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) printf 'build_media.sh: unknown option %s\n' "$a" >&2; exit 1 ;;
    esac
done

mkdir -p "$DEPS_CACHE" "$ANDROID_SYSROOT/lib" "$ANDROID_SYSROOT/include"
fetch() { [ -f "$DEPS_CACHE/$3" ] || curl -fsSL --retry 3 --max-time 180 "$2" -o "$DEPS_CACHE/$3"; }
extract() { rm -rf "$DEPS_CACHE/$1-src"; mkdir -p "$DEPS_CACHE/$1-src"; tar -xzf "$DEPS_CACHE/$2" -C "$DEPS_CACHE/$1-src" --strip-components=1; }

if [ "$REBUILD" = 1 ]; then
    rm -rf "$DEPS_CACHE/libvpx-build" "$DEPS_CACHE/libogg-build" "$DEPS_CACHE/libvorbis-build" \
           "$ANDROID_SYSROOT/lib/libvpx.a" "$ANDROID_SYSROOT/lib/libogg.a" "$ANDROID_SYSROOT/lib/libvorbis.a"
    rm -rf "$ANDROID_SYSROOT/include/vpx" "$ANDROID_SYSROOT/include/ogg" "$ANDROID_SYSROOT/include/vorbis"
fi

# ---- libvpx (configure + make, static, NEON; high-bitdepth VP9 decoder) -------------------------------------------------
if [ ! -f "$ANDROID_SYSROOT/lib/libvpx.a" ]; then
    fetch libvpx https://github.com/webmproject/libvpx/archive/refs/tags/v1.17.0.tar.gz libvpx-1.17.0.tar.gz
    [ -d "$DEPS_CACHE/libvpx-src" ] || extract libvpx libvpx-1.17.0.tar.gz
    printf '=== libvpx 1.17.0 (Android arm64, API %s) ===\n' "$ANDROID_API"
    rm -rf "$DEPS_CACHE/libvpx-build"; mkdir -p "$DEPS_CACHE/libvpx-build"
    (
        cd "$DEPS_CACHE/libvpx-build"
        CC="$NDK_CC" CXX="$NDK_CXX" AR="$NDK_AR" AS="$NDK_CC" LD="$NDK_CC" STRIP="$NDK_STRIP" \
        NM="$NDK_BIN/llvm-nm" RANLIB="$NDK_BIN/llvm-ranlib" \
        ../libvpx-src/configure --target=arm64-android-gcc \
            --enable-vp8-decoder --disable-vp8-encoder --enable-vp9-decoder --disable-vp9-encoder --enable-vp9-highbitdepth \
            --disable-examples --disable-tools --disable-docs --disable-unit-tests --disable-runtime-cpu-detect \
            --disable-neon-dotprod --disable-neon-i8mm --disable-sve --disable-sve2 \
            --disable-webm-io --disable-libyuv --disable-install-docs --disable-install-bins \
            --disable-shared --enable-static --extra-cflags='-O2 -fPIC' > "$DEPS_CACHE/libvpx-configure.log" 2>&1
        make -j "$JOBS" > "$DEPS_CACHE/libvpx-build.log" 2>&1
    )
    # Do not use `make install`: libvpx's generated Makefile breaks on the spaces in this project's path.
    mkdir -p "$ANDROID_SYSROOT/include/vpx"
    cp "$DEPS_CACHE/libvpx-src/vpx/"*.h "$ANDROID_SYSROOT/include/vpx/"
    cp "$DEPS_CACHE/libvpx-build/vpx_config.h" "$DEPS_CACHE/libvpx-build/vpx_version.h" "$ANDROID_SYSROOT/include/vpx/"
    cp "$DEPS_CACHE/libvpx-build/libvpx.a" "$ANDROID_SYSROOT/lib/libvpx.a"
    ls -lh "$ANDROID_SYSROOT/lib/libvpx.a"
fi

# ---- libogg + libvorbis (CMake cross-build with the NDK toolchain) -------------------------------------------------------
if [ ! -f "$ANDROID_SYSROOT/lib/libogg.a" ]; then
    fetch libogg https://github.com/xiph/ogg/archive/refs/tags/v1.3.6.tar.gz libogg-1.3.6.tar.gz
    [ -d "$DEPS_CACHE/libogg-src" ] || extract libogg libogg-1.3.6.tar.gz
    printf '=== libogg 1.3.6 (Android arm64, API %s) ===\n' "$ANDROID_API"
    rm -rf "$DEPS_CACHE/libogg-build"
    cmake -G Ninja -S "$DEPS_CACHE/libogg-src" -B "$DEPS_CACHE/libogg-build" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$ANDROID_API" -DANDROID_STL=c++_static \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$ANDROID_SYSROOT" -DCMAKE_INSTALL_LIBDIR=lib \
        -DBUILD_SHARED_LIBS=OFF -DINSTALL_DOCS=OFF -DBUILD_TESTING=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 > "$DEPS_CACHE/libogg-configure.log" 2>&1
    cmake --build "$DEPS_CACHE/libogg-build" -j "$JOBS" > "$DEPS_CACHE/libogg-build.log" 2>&1
    cmake --install "$DEPS_CACHE/libogg-build" > "$DEPS_CACHE/libogg-install.log" 2>&1
fi

if [ ! -f "$ANDROID_SYSROOT/lib/libvorbis.a" ]; then
    fetch libvorbis https://github.com/xiph/vorbis/archive/refs/tags/v1.3.7.tar.gz libvorbis-1.3.7.tar.gz
    [ -d "$DEPS_CACHE/libvorbis-src" ] || extract libvorbis libvorbis-1.3.7.tar.gz
    printf '=== libvorbis 1.3.7 (Android arm64, API %s) ===\n' "$ANDROID_API"
    rm -rf "$DEPS_CACHE/libvorbis-build"
    cmake -G Ninja -S "$DEPS_CACHE/libvorbis-src" -B "$DEPS_CACHE/libvorbis-build" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$ANDROID_API" -DANDROID_STL=c++_static \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$ANDROID_SYSROOT" -DCMAKE_INSTALL_LIBDIR=lib \
        -DOGG_ROOT="$ANDROID_SYSROOT" -DOGG_INCLUDE_DIR="$ANDROID_SYSROOT/include" \
        -DOGG_LIBRARY="$ANDROID_SYSROOT/lib/libogg.a" \
        -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DINSTALL_DOCS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DPKG_CONFIG_EXECUTABLE=/nonexistent > "$DEPS_CACHE/libvorbis-configure.log" 2>&1
    cmake --build "$DEPS_CACHE/libvorbis-build" -j "$JOBS" > "$DEPS_CACHE/libvorbis-build.log" 2>&1
    cmake --install "$DEPS_CACHE/libvorbis-build" > "$DEPS_CACHE/libvorbis-install.log" 2>&1
fi

for l in libvpx.a libogg.a libvorbis.a; do
    [ -f "$ANDROID_SYSROOT/lib/$l" ] || { echo "build_media.sh: $l was not produced" >&2; exit 1; }
done
ls -lh "$ANDROID_SYSROOT/lib/libvpx.a" "$ANDROID_SYSROOT/lib/libogg.a" "$ANDROID_SYSROOT/lib/libvorbis.a"
