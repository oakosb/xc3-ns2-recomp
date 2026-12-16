#!/usr/bin/env bash
# Build the Android-arm64 target of XC3 NS2 recomp (usually invoked as `./build.sh android`):
#   build/android/libmain.so       the SDLActivity-loaded game library (SDL_main + nxrt + graphics + lifted modules)
#   build/android/xc3_boot         standalone arm64 PIE executable for `adb shell` headless bring-up
#   build/lift-android/            separate lift at Android-safe bases (main 0x4000000000, sdk 0x4400000000, ...)
#   build/obj-android/             compiled lifted objects
#
# Unlike the desktop target, Android uses a second lift: Bionic/ART/Scudo reserve random high 0x6e..-0x7f.. ranges at
# process start, so the desktop module bases 0x7100000000..0x7700000000 are not reliably free. `./lift.sh --android`
# writes build/lift-android at low bases, and nxrt's __ANDROID__ layout matches those bases. Desktop native/mingw builds
# are untouched (they keep build/lift and their x86-64 flags).
set -euo pipefail

ANDROID_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
# shellcheck source=env.sh
source "$ANDROID_DIR/env.sh"

JOBS="${JOBS:-$(nproc)}"
REBUILD=0
RUNTIME_ONLY=0
SKIP_LIFT=0
CONFIG_ONLY=0
while [ $# -gt 0 ]; do
    a="$1"
    shift
    case "$a" in
        -h|--help)
            sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        --jobs)     [ $# -gt 0 ] || { echo "android/build.sh: --jobs needs a number" >&2; exit 1; }; JOBS="$1"; shift ;;
        --jobs=*)   JOBS="${a#--jobs=}" ;;
        --rebuild)  REBUILD=1 ;;
        --runtime-only) RUNTIME_ONLY=1 ;;
        --skip-lift) SKIP_LIFT=1 ;;
        --config-only) CONFIG_ONLY=1 ;;
        *) echo "android/build.sh: unknown option: $a" >&2; exit 1 ;;
    esac
done
case "$JOBS" in ''|*[!0-9]*) echo "android/build.sh: --jobs needs a number (got '$JOBS')" >&2; exit 1 ;; esac
[ "$JOBS" -ge 1 ] || { echo "android/build.sh: --jobs must be at least 1" >&2; exit 1; }

RT_BUILD="$BUILD/android"
OBJ="$BUILD/obj-android"
LIFT="$BUILD/lift-android"
MODULES=(rtld main subsdk0 subsdk1 subsdk2 subsdk3 sdk)

log() { printf '\n=== %s ===\n' "$*"; }
die() { printf 'android/build.sh: %s\n' "$*" >&2; exit 1; }

log "Android arm64 preflight ($JOBS jobs)"
[ -f "$RUNTIME/CMakeLists.txt" ] || die "runtime sources not found at $RUNTIME"
[ -f "$REPO/xc3/src/xc3_boot.cpp" ] || die "boot harness not found at $REPO/xc3/src/xc3_boot.cpp"
for d in vulkan_headers volk vma imgui zstd sdl3; do
    [ -d "$DEPS_CACHE/$d-src" ] || die "missing $DEPS_CACHE/$d-src (set NXRT_DEPS_CACHE=<dir> holding <name>-src)"
done
command -v cmake >/dev/null || die "missing cmake"
command -v ninja >/dev/null || die "missing ninja"
if [ ! -f "$ANDROID_SYSROOT/lib/libSDL3.so" ]; then
    log "Android dependencies (SDL3 shared)"
    JOBS="$JOBS" bash "$ANDROID_DIR/build_deps.sh"
fi
[ -f "$ANDROID_SYSROOT/lib/libSDL3.so" ] || die "SDL3 Android sysroot missing at $ANDROID_SYSROOT"

if [ "$REBUILD" = 1 ]; then
    rm -rf "$RT_BUILD" "$OBJ"
fi
mkdir -p "$RT_BUILD" "$OBJ"

log "configure runtime ($RT_BUILD)"
cmake -G Ninja -S "$RUNTIME" -B "$RT_BUILD" -Wno-dev \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$ANDROID_API" -DANDROID_STL=c++_static \
    -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_SUPPRESS_DEVELOPER_WARNINGS=ON \
    -DNXRT_GAMES='xc3ns2;fefw' -DNXRT_TEST_GAME=fefw \
    -DNXRT_BUILD_TESTS=OFF -DNXRT_BUILD_LIFT_TESTS=OFF -DNXRT_BUILD_LAUNCHER=OFF \
    -DNXRT_DAV1D=OFF -DNXRT_ASTC2BC7=OFF \
    -DNXRT_RECOMP_INCLUDE="$REPO/third_party/nxrecomp/recomp/include" \
    -DNXRT_TOOLS_DIR="$REPO/third_party/fefw-recomp/tools" \
    -DNXRT_DEPS_DIR="$BUILD/nxrt-deps" \
    -DNXRT_ANDROID_SDL3_ROOT="$ANDROID_SYSROOT" \
    -DNXRT_ANDROID_DEPS_ROOT="$ANDROID_SYSROOT" \
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DFETCHCONTENT_SOURCE_DIR_VULKAN_HEADERS="$DEPS_CACHE/vulkan_headers-src" \
    -DFETCHCONTENT_SOURCE_DIR_VOLK="$DEPS_CACHE/volk-src" \
    -DFETCHCONTENT_SOURCE_DIR_VMA="$DEPS_CACHE/vma-src" \
    -DFETCHCONTENT_SOURCE_DIR_IMGUI="$DEPS_CACHE/imgui-src" \
    -DFETCHCONTENT_SOURCE_DIR_ZSTD="$DEPS_CACHE/zstd-src" \
    || die "cmake configure failed"
[ "$CONFIG_ONLY" = 1 ] && { log "configured"; exit 0; }

log "build runtime"
RT_TARGETS=(nxrt_os nxrt nxrt_gfx nxrt_game_xc3ns2_data nxrt_game_xc3ns2_core nxrt_game_xc3ns2)
for tgt in "${RT_TARGETS[@]}"; do
    cmake --build "$RT_BUILD" --target "$tgt" -j "$JOBS" || die "target $tgt failed"
done
[ "$RUNTIME_ONLY" = 1 ] && { log "runtime done"; exit 0; }

# ---- lifted game code (Android lift at 0x4000000000-range bases) -----------------------------------------------------
if [ ! -d "$LIFT" ] && [ "$SKIP_LIFT" = 0 ]; then
    log "lift for Android bases ($LIFT)"
    JOBS="$JOBS" "$PROJECT/lift.sh" --android --jobs "$JOBS" || die "Android lift failed"
fi
if [ ! -d "$LIFT" ]; then
    die "no Android lift at $LIFT (run ./lift.sh --android first)"
fi

# ARM64 flags: no -mcx16/-march=x86-64-v3. armv8.2-a+lse+crypto+fp16+dotprod gives inline LSE atomics and hardware
# AES/SHA helpers (lift-arm64 verified the crypto helpers bit-exact); still runs on any ARMv8.2+ phone. -fPIC because the
# lifted objects are linked into libmain.so. -ffp-contract=off keeps exact AArch64 FP rounding.
LIFT_OPT="${XC3_ANDROID_LIFT_OPT:--O2}"
LIFT_ARCH="${XC3_ANDROID_LIFT_ARCH:-armv8.2-a+lse+crypto+fp16+dotprod}"
LIFT_FLAGS=(-std=c++20 "$LIFT_OPT" "-march=$LIFT_ARCH" -w -fno-exceptions -fno-rtti -fno-strict-aliasing -ffp-contract=off -fPIC)
rc_all=0
if [ "$SKIP_LIFT" = 0 ]; then
    log "lifted code ($OBJ)"
    export CXX="$NDK_CXX" AR="$NDK_AR"
    for m in "${MODULES[@]}"; do
        src="$LIFT/$m"
        out="$OBJ/$m"
        [ -d "$src" ] || { echo "!! no lift for $m at $src" >&2; rc_all=1; continue; }
        mkdir -p "$out"
        mapfile -t tus < <(ls "$src"/c_*.cpp "$src"/module_*.cpp 2>/dev/null | sort)
        n=${#tus[@]}
        [ "$n" -eq 0 ] && { echo "!! no .cpp under $src" >&2; rc_all=1; continue; }
        t0=$(date +%s)
        printf '%s\n' "${tus[@]}" | xargs -P "$JOBS" -I{} bash -c '
            src="$1"; out="$2"; inc="$3"; shift 3
            o="$out/$(basename "${src%.cpp}").obj"
            if [ -f "$o" ] && [ "$o" -nt "$src" ]; then exit 0; fi
            if ! "$CXX" "$@" -I"$inc" -I"$(dirname "$src")" -c "$src" -o "$o" 2>"$o.log"; then
                echo "FAILED: $src (see $o.log)" >&2
                tail -5 "$o.log" >&2
                exit 1
            fi
            rm -f "$o.log"
        ' _ {} "$out" "$REPO/third_party/nxrecomp/recomp/include" "${LIFT_FLAGS[@]}"
        rc=$?
        [ $rc -ne 0 ] && { echo "!! $m: some TUs failed to compile" >&2; rc_all=1; continue; }
        rm -f "$out/lib$m.a"
        "$AR" rcs "$out/lib$m.a" "$out"/*.obj || { echo "!! $m: ar failed" >&2; rc_all=1; continue; }
        printf '%-10s %4d TUs  %6s  %ds\n' "$m" "$n" "$(du -h "$out/lib$m.a" | cut -f1)" "$(( $(date +%s) - t0 ))"
    done
    [ $rc_all -ne 0 ] && die "the lifted code did not compile"
else
    log "lifted code: skipped (--skip-lift)"
fi
for m in "${MODULES[@]}"; do
    [ -f "$OBJ/$m/lib$m.a" ] || die "missing lifted library $OBJ/$m/lib$m.a"
done

# ---- boot objects ----------------------------------------------------------------------------------------------------
log "compile boot harness"
INCS=(
    -I"$REPO/third_party/nxrecomp/recomp/include"
    -I"$RUNTIME/include"
    -I"$RUNTIME/games"
    -I"$REPO/xc3/src"
    -I"$DEPS_CACHE/volk-src"
    -I"$DEPS_CACHE/vulkan_headers-src/include"
    -I"$DEPS_CACHE/vma-src/include"
    -I"$DEPS_CACHE/imgui-src"
    -I"$ANDROID_SYSROOT/include"
)
BOOT_FLAGS=(-std=c++20 -O2 -w -fno-strict-aliasing -fPIC -DVMA_STATIC_VULKAN_FUNCTIONS=0 -DVMA_DYNAMIC_VULKAN_FUNCTIONS=1)
BOOT_COMMON=()
for src in "$REPO/xc3/src/sdk_opus.cpp" "$REPO/xc3/src/sdk_audio.cpp"; do
    o="$RT_BUILD/$(basename "${src%.cpp}").obj"
    BOOT_COMMON+=("$o")
    "$NDK_CXX" "${BOOT_FLAGS[@]}" "${INCS[@]}" -c "$src" -o "$o" || die "compile failed: $src"
done
# Two variants of the boot TU: the PIE executable needs a real main() for adb shell; libmain.so exports SDL_main for
# SDLActivity (SDL_main.h renames main only when XC3_ANDROID_NO_SDL_MAIN is not set).
"$NDK_CXX" "${BOOT_FLAGS[@]}" "${INCS[@]}" -DXC3_ANDROID_NO_SDL_MAIN -c "$REPO/xc3/src/xc3_boot.cpp" -o "$RT_BUILD/xc3_boot.exec.obj" \
    || die "compile failed: xc3_boot.cpp (exec variant)"
"$NDK_CXX" "${BOOT_FLAGS[@]}" "${INCS[@]}" -c "$REPO/xc3/src/xc3_boot.cpp" -o "$RT_BUILD/xc3_boot.main.obj" \
    || die "compile failed: xc3_boot.cpp (SDL_main variant)"

GAME="$RT_BUILD/games/xc3ns2"
for f in "$GAME/libnxrt_game_xc3ns2.a" "$GAME/libnxrt_game_xc3ns2_core.a" "$GAME/libnxrt_game_xc3ns2_data.a" \
         "$RT_BUILD/libnxrt_gfx.a" "$RT_BUILD/libnxrt_imgui.a" "$RT_BUILD/libnxrt_volk.a" "$RT_BUILD/libnxrt_tiling.a" \
         "$RT_BUILD/libnxrt_astc2bc7.a" "$RT_BUILD/libnxrt_zstd.a" "$RT_BUILD/libnxrt.a" "$RT_BUILD/libnxrt_os.a"; do
    [ -f "$f" ] || die "missing $f"
done
LIFT_LIBS=()
for m in "${MODULES[@]}"; do LIFT_LIBS+=("$OBJ/$m/lib$m.a"); done
RUNTIME_LIBS=(
    "$GAME/libnxrt_game_xc3ns2.a" "$GAME/libnxrt_game_xc3ns2_core.a" "$GAME/libnxrt_game_xc3ns2_data.a"
    "$RT_BUILD/libnxrt_gfx.a" "$RT_BUILD/libnxrt_imgui.a" "$RT_BUILD/libnxrt_volk.a" "$RT_BUILD/libnxrt_tiling.a"
    "$RT_BUILD/libnxrt_astc2bc7.a" "$RT_BUILD/libnxrt_zstd.a"
)
[ -f "$RT_BUILD/third_party/dav1d/libnxrt_dav1d.a" ] && RUNTIME_LIBS+=("$RT_BUILD/third_party/dav1d/libnxrt_dav1d.a")
RUNTIME_LIBS+=("$RT_BUILD/libnxrt.a" "$RT_BUILD/libnxrt_os.a")
# Host media decoders (built by android/build_media.sh into the sysroot): VP9/VP8 for the switch 1-style nn::codec
# movies, Vorbis/Ogg for their sound.
for _media_lib in libvpx.a libvorbis.a libogg.a; do
    [ -f "$ANDROID_SYSROOT/lib/$_media_lib" ] && RUNTIME_LIBS+=("$ANDROID_SYSROOT/lib/$_media_lib")
done
ANDROID_LIBS=(-L"$ANDROID_SYSROOT/lib" -lSDL3 -landroid -llog -lm -ldl -static-libstdc++)

# PIE executable for adb shell (`--gfx headless`): LD_LIBRARY_PATH=<dir with libSDL3.so>.
log "link build/android/xc3_boot (PIE)"
(
    cd "$RT_BUILD"
    "$NDK_CXX" -pie -o "$RT_BUILD/xc3_boot" "$RT_BUILD/xc3_boot.exec.obj" "${BOOT_COMMON[@]}" \
        -Wl,-z,max-page-size=16384 -Wl,-Map="$RT_BUILD/xc3_boot.map" \
        -Wl,--start-group "${LIFT_LIBS[@]}" "${RUNTIME_LIBS[@]}" -Wl,--end-group \
        "${ANDROID_LIBS[@]}" -Wl,-rpath,'$ORIGIN'
) || die "PIE link failed"

# Shared library loaded by SDLActivity (libSDL3.so is loaded first by the Java side).
log "link build/android/libmain.so"
(
    cd "$RT_BUILD"
    "$NDK_CXX" -shared -Wl,-soname,libmain.so -o "$RT_BUILD/libmain.so" "$RT_BUILD/xc3_boot.main.obj" "${BOOT_COMMON[@]}" \
        -Wl,-z,max-page-size=16384 -Wl,-Map="$RT_BUILD/libmain.map" \
        -Wl,--start-group "${LIFT_LIBS[@]}" "${RUNTIME_LIBS[@]}" -Wl,--end-group \
        "${ANDROID_LIBS[@]}"
) || die "libmain.so link failed"

log "artefacts"
ls -lh "$RT_BUILD/xc3_boot" "$RT_BUILD/libmain.so"
file "$RT_BUILD/xc3_boot" "$RT_BUILD/libmain.so"
"$NDK_READELF" -Ws "$RT_BUILD/libmain.so" | grep -E ' SDL_main$' || die "libmain.so does not export SDL_main"
