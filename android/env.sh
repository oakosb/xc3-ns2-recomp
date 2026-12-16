#!/usr/bin/env bash
# Shared discovery for the Android-arm64 scripts. Source this file; do not run it.
# shellcheck shell=bash

ANDROID_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$ANDROID_DIR/.." && pwd)"
REPO="$PROJECT"
RUNTIME="$PROJECT/third_party/fefw-recomp/runtime"
BUILD="$PROJECT/build"
DEPS_CACHE="${NXRT_DEPS_CACHE:-$BUILD/deps-src}"
ANDROID_API="${ANDROID_API:-30}"
ANDROID_DEPS="$BUILD/android-deps"
ANDROID_SYSROOT="$ANDROID_DEPS/sysroot"
ANDROID_SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}"

_find_android_ndk() {
    if [ -n "${ANDROID_NDK:-}" ]; then
        printf '%s\n' "$ANDROID_NDK"
        return 0
    fi
    if [ -n "${ANDROID_NDK_ROOT:-}" ]; then
        printf '%s\n' "$ANDROID_NDK_ROOT"
        return 0
    fi
    local c
    for c in \
        "$HOME/.config/nx2android/toolchains/android-ndk-r27c" \
        "$ANDROID_SDK/ndk/"*; do
        if [ -d "$c/toolchains/llvm/prebuilt" ]; then
            printf '%s\n' "$c"
            return 0
        fi
    done
    return 1
}

ANDROID_NDK="$(_find_android_ndk || true)"
if [ -z "$ANDROID_NDK" ] || [ ! -d "$ANDROID_NDK/toolchains/llvm/prebuilt" ]; then
    printf 'android: no Android NDK found (set ANDROID_NDK, or ANDROID_HOME/ndk; expected r27c at ~/.config/nx2android/toolchains/android-ndk-r27c)\n' >&2
    return 1 2>/dev/null || exit 1
fi
NDK_PREBUILT="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64"
NDK_BIN="$NDK_PREBUILT/bin"
NDK_CXX="$NDK_BIN/aarch64-linux-android${ANDROID_API}-clang++"
NDK_CC="$NDK_BIN/aarch64-linux-android${ANDROID_API}-clang"
NDK_AR="$NDK_BIN/llvm-ar"
NDK_STRIP="$NDK_BIN/llvm-strip"
NDK_READELF="$NDK_BIN/llvm-readelf"

if [ ! -x "$NDK_CXX" ]; then
    printf 'android: compiler not found: %s (supported NDK r27c; set ANDROID_API)\n' "$NDK_CXX" >&2
    return 1 2>/dev/null || exit 1
fi
