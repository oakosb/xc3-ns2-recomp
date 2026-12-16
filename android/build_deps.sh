#!/usr/bin/env bash
# Build the Android-arm64 native dependency prefix used by build/android and the APK:
#   build/android-deps/sysroot/include/SDL3, lib/libSDL3.so   (SDL3 3.4.18, shared, API 30, 16 KB-page ELF alignment)
#   build/android-deps/java/org/libsdl/app/*.java             (the matching SDLActivity Java glue)
#
# SDL3 is the system library on desktop; Android links the SAME shared libSDL3.so that SDLActivity loads first, so a
# static SDL copy inside libmain.so is deliberately avoided. Source: build/deps-src/sdl3-src (the pinned tree; also used by
# the Windows build), or SDL3_SRC=<path>. The build is skipped when libSDL3.so is already installed (use --rebuild to redo).
set -euo pipefail

# shellcheck source=env.sh
source "$(cd "$(dirname "$(readlink -f "$0")")" && pwd)/env.sh"

JOBS="${JOBS:-$(nproc)}"
REBUILD=0
for a in "$@"; do
    case "$a" in
        --rebuild) REBUILD=1 ;;
        --jobs) [ $# -gt 0 ] || true ;;
        --jobs=*) JOBS="${a#--jobs=}" ;;
        -h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) printf 'build_deps.sh: unknown option %s\n' "$a" >&2; exit 1 ;;
    esac
done

SDL_SRC="${SDL3_SRC:-$DEPS_CACHE/sdl3-src}"
mkdir -p "$ANDROID_DEPS" "$ANDROID_SYSROOT"
if [ "$REBUILD" = 1 ]; then
    rm -rf "$ANDROID_DEPS/sdl3-build" "$ANDROID_SYSROOT"
    mkdir -p "$ANDROID_SYSROOT"
fi

if [ ! -f "$ANDROID_SYSROOT/lib/libSDL3.so" ]; then
    [ -f "$SDL_SRC/CMakeLists.txt" ] || {
        printf 'android/build_deps.sh: SDL3 source not found at %s (set SDL3_SRC or NXRT_DEPS_CACHE)\n' "$SDL_SRC" >&2
        exit 1
    }
    printf '=== SDL3 Android arm64 (%s, API %s) ===\n' "$SDL_SRC" "$ANDROID_API"
    cmake -G Ninja -S "$SDL_SRC" -B "$ANDROID_DEPS/sdl3-build" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$ANDROID_API" -DANDROID_STL=c++_static \
        -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$ANDROID_SYSROOT" -DCMAKE_INSTALL_LIBDIR=lib \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL=ON -DSDL_ANDROID_JAR=OFF \
        > "$ANDROID_DEPS/sdl3-configure.log" 2>&1 || {
            tail -30 "$ANDROID_DEPS/sdl3-configure.log" >&2
            exit 1
        }
    cmake --build "$ANDROID_DEPS/sdl3-build" -j "$JOBS" > "$ANDROID_DEPS/sdl3-build.log" 2>&1 || {
        tail -30 "$ANDROID_DEPS/sdl3-build.log" >&2
        exit 1
    }
    cmake --install "$ANDROID_DEPS/sdl3-build" > "$ANDROID_DEPS/sdl3-install.log" 2>&1 || {
        tail -30 "$ANDROID_DEPS/sdl3-install.log" >&2
        exit 1
    }
fi
[ -f "$ANDROID_SYSROOT/lib/libSDL3.so" ] || { printf 'android/build_deps.sh: SDL3 install did not produce libSDL3.so\n' >&2; exit 1; }

# The Java glue must match the native library's JNI methods exactly; copy it from the same SDL3 source tree.
if [ -d "$SDL_SRC/android-project/app/src/main/java/org/libsdl/app" ]; then
    mkdir -p "$ANDROID_DEPS/java/org/libsdl"
    rm -rf "$ANDROID_DEPS/java/org/libsdl/app"
    cp -R "$SDL_SRC/android-project/app/src/main/java/org/libsdl/app" "$ANDROID_DEPS/java/org/libsdl/app"
    printf 'SDL3 Java glue: %s files -> %s\n' "$(find "$ANDROID_DEPS/java/org/libsdl/app" -name '*.java' | wc -l)" "$ANDROID_DEPS/java/org/libsdl/app"
fi

printf 'Android dependency sysroot ready: %s\n' "$ANDROID_SYSROOT"
ls -lh "$ANDROID_SYSROOT/lib/libSDL3.so"
