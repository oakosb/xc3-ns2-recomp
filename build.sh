#!/usr/bin/env bash
# Build the Xenoblade Chronicles 3 (Switch 2 Edition) static recompilation: the nxrt runtime, the lifted game modules and the
# boot executable, for the host (Linux) or cross-compiled for Windows with llvm-mingw.
#
#   ./build.sh              # same as `native`
#   ./build.sh native       # Linux ELF:   build/native/xc3_boot
#   ./build.sh mingw        # Windows PE: build/mingw/xc3_boot.exe   (llvm-mingw; start with ./run.sh mingw)
#   ./build.sh --mingw      # the same
#   ./build.sh android      # Android arm64: build/android/libmain.so + xc3_boot (see android/README.md)
#   ./build.sh tests        # build the test executables of the flavour and run them with ctest
#
# Options (anywhere in the argument list):
#   --jobs N       parallel compiles (default: nproc; also JOBS=N in the environment)
#   --rebuild      wipe the flavour's runtime build directory first
#   --runtime-only the runtime libraries only (no lifted code, no boot executable)
#   --skip-lift    do not compile the lifted game code (link with the objects that are already there)
#   --config-only  configure and exit
#   CTEST_ARGS     extra flags for the ctest run in `tests` (env), e.g. -N to build without running
#   NXRT_SYSTEM_SDL3 (env)    Linux: 0 builds the pinned SDL source instead of the system SDL3, 1 forces system
#
# The lifted code (build/lift) is NOT produced here: it is lifted from the game's own ExeFS by nxrecomp
# (third_party/nxrecomp) and is not part of the repository. This script compiles build/lift/<module>/*.cpp with the flags
# nxrecomp's own CMake uses for lifted code. `build.sh android` delegates to android/build.sh and uses a separate lift at
# Android-safe low bases (build/lift-android, made by ./lift.sh --android); the native/mingw builds are unchanged.
#
# The dependency sources (Vulkan-Headers, volk, VMA, imgui, zstd, SDL3) are not downloaded: the pins of the runtime's CMake are
# pointed at an existing source cache (default build/deps-src; override with NXRT_DEPS_CACHE=<dir> holding <name>-src),
# so the build works offline.
set -euo pipefail

PROJECT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
REPO="$PROJECT"
RUNTIME="$REPO/third_party/fefw-recomp/runtime"
BUILD="$PROJECT/build"
JOBS="${JOBS:-$(nproc)}"
MINGW_BIN="${MINGW_BIN:-/opt/llvm-mingw/bin}"
DEPS_CACHE="${NXRT_DEPS_CACHE:-$BUILD/deps-src}"

log() { printf '\n=== %s ===\n' "$*"; }
die() { printf 'build.sh: %s\n' "$*" >&2; exit 1; }

usage() {
    sed -n '2,24p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

# ---- arguments -------------------------------------------------------------------------------------------------------
FLAVOUR="native"
REBUILD=0
RUNTIME_ONLY=0
SKIP_LIFT=0
CONFIG_ONLY=0
RUN_TESTS=0
while [ $# -gt 0 ]; do
    a="$1"
    shift
    case "$a" in
        native|mingw|--mingw|android) FLAVOUR="${a#--}" ;;
        tests)                RUN_TESTS=1 ;;
        help|-h|--help)       usage; exit 0 ;;
        --rebuild)            REBUILD=1 ;;
        --runtime-only)       RUNTIME_ONLY=1 ;;
        --skip-lift)          SKIP_LIFT=1 ;;
        --config-only)        CONFIG_ONLY=1 ;;
        --jobs)               [ $# -gt 0 ] || die "--jobs needs a number"; JOBS="$1"; shift ;;
        --jobs=*)             JOBS="${a#--jobs=}" ;;
        *)                    usage >&2; die "unknown option: $a" ;;
    esac
done
case "$JOBS" in ''|*[!0-9]*) die "--jobs needs a number (got '$JOBS')" ;; esac
[ "$JOBS" -ge 1 ] || die "--jobs must be at least 1"

if [ "$FLAVOUR" = "android" ]; then
    android_args=(--jobs "$JOBS")
    [ "$REBUILD" = 1 ] && android_args+=(--rebuild)
    [ "$RUNTIME_ONLY" = 1 ] && android_args+=(--runtime-only)
    [ "$SKIP_LIFT" = 1 ] && android_args+=(--skip-lift)
    [ "$CONFIG_ONLY" = 1 ] && android_args+=(--config-only)
    exec bash "$PROJECT/android/build.sh" "${android_args[@]}"
fi

if [ "$FLAVOUR" = "mingw" ]; then
    RT_BUILD="$BUILD/mingw"
    OBJ="$BUILD/obj"
    CXX="$MINGW_BIN/x86_64-w64-mingw32-clang++"
    AR="$MINGW_BIN/x86_64-w64-mingw32-llvm-ar"
    EXE="$RT_BUILD/xc3_boot.exe"
else
    RT_BUILD="$BUILD/native"
    OBJ="$BUILD/obj-native"
    CXX="${CXX:-clang++}"
    AR="${AR:-llvm-ar}"
    CC="${CC:-clang}"
    EXE="$RT_BUILD/xc3_boot"
fi

log "preflight ($FLAVOUR, $JOBS jobs)"
for t in cmake ninja; do
    command -v "$t" >/dev/null || die "missing $t"
done
[ -f "$RUNTIME/CMakeLists.txt" ] || die "runtime sources not found at $RUNTIME"
[ -f "$REPO/xc3/src/xc3_boot.cpp" ] || die "boot harness not found at $REPO/xc3/src/xc3_boot.cpp"
command -v "$CXX" >/dev/null || die "missing compiler $CXX"
command -v "$AR" >/dev/null || die "missing archiver $AR"
if [ "$FLAVOUR" = "mingw" ]; then
    CC="${MINGW_BIN}/x86_64-w64-mingw32-clang"
    # llvm-mingw vintages that carry LLVM 19 ship a wintrust.h without the secondary-signature API that NVIDIA
    # Streamline's sl_security.h needs, so src/gfx/extras/temporal_dlss.cpp fails to compile. Backport the SDK
    # declarations into the sysroot; the script is idempotent and exits 0 when they are already there.
    python3 "$REPO/tools/setup/patch_mingw_wintrust.py" "${MINGW_BIN}/../x86_64-w64-mingw32/include" ||
        die "could not patch the mingw wintrust.h (temporal_dlss.cpp needs WINTRUST_SIGNATURE_SETTINGS)"
else
    command -v "$CC" >/dev/null || die "missing C compiler $CC"
fi
[ -d "$DEPS_CACHE" ] || die "dependency source cache not found at $DEPS_CACHE (set NXRT_DEPS_CACHE=<dir> holding <name>-src)"
for d in vulkan_headers volk vma imgui zstd; do
    [ -d "$DEPS_CACHE/$d-src" ] || die "missing $DEPS_CACHE/$d-src in the dependency source cache"
done
if [ "$FLAVOUR" = "mingw" ]; then
    # mingw builds the pinned SDL3 from source (Linux takes the system library)
    [ -d "$DEPS_CACHE/sdl3-src" ] || die "missing $DEPS_CACHE/sdl3-src in the dependency source cache"
fi

# ---- 1. the runtime --------------------------------------------------------------------------------------------------
log "configure runtime ($RT_BUILD)"
if [ "$REBUILD" = 1 ]; then
    # only the runtime's own build directory; build/lift, build/obj* and the other flavour stay
    case "$RT_BUILD" in
        "$BUILD"/native|"$BUILD"/mingw) rm -rf "$RT_BUILD" ;;
        *) die "refusing to remove $RT_BUILD" ;;
    esac
fi
mkdir -p "$RT_BUILD"
CMAKE_ARGS=(
    -G Ninja
    -S "$RUNTIME"
    -B "$RT_BUILD"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER="$CC"
    -DCMAKE_CXX_COMPILER="$CXX"
    # Both game modules are built: xc3ns2 is the game that ships; fefw (the upstream reference game) is what the
    # runtime's own test suite registers (its controls vocabulary, its title facts), so the tests keep their meaning.
    "-DNXRT_GAMES=xc3ns2;fefw"
    -DNXRT_TEST_GAME=fefw
    -DNXRT_BUILD_TESTS="$([ "$RUN_TESTS" = 1 ] && echo ON || echo OFF)"
    -DNXRT_BUILD_LIFT_TESTS=OFF
    -DNXRT_DAV1D_ASM=OFF
    -DNXRT_ASTC2BC7=OFF
    -DNXRT_RECOMP_INCLUDE="$REPO/third_party/nxrecomp/recomp/include"
    -DNXRT_TOOLS_DIR="$REPO/third_party/fefw-recomp/tools"
    -DNXRT_DEPS_DIR="$BUILD/nxrt-deps"
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    -DFETCHCONTENT_SOURCE_DIR_VULKAN_HEADERS="$DEPS_CACHE/vulkan_headers-src"
    -DFETCHCONTENT_SOURCE_DIR_VOLK="$DEPS_CACHE/volk-src"
    -DFETCHCONTENT_SOURCE_DIR_VMA="$DEPS_CACHE/vma-src"
    -DFETCHCONTENT_SOURCE_DIR_IMGUI="$DEPS_CACHE/imgui-src"
    -DFETCHCONTENT_SOURCE_DIR_ZSTD="$DEPS_CACHE/zstd-src"
)
# SDL3: native builds use the system library (pkg-config sdl3) by default. NXRT_SYSTEM_SDL3=0 builds the pinned SDL source
# from the dependency cache instead - what to do on a machine (or CI image) whose SDL3 is older than the runtime wants.
if [ "$FLAVOUR" != "mingw" ] && [ -n "${NXRT_SYSTEM_SDL3:-}" ]; then
    if [ "${NXRT_SYSTEM_SDL3}" = "0" ]; then
        CMAKE_ARGS+=(-DNXRT_SYSTEM_SDL3=OFF -DFETCHCONTENT_SOURCE_DIR_SDL3="$DEPS_CACHE/sdl3-src")
    else
        CMAKE_ARGS+=(-DNXRT_SYSTEM_SDL3=ON)   # also puts a cache that was switched to the pinned source back
    fi
fi
if [ "$FLAVOUR" = "mingw" ]; then
    CMAKE_ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$RUNTIME/cmake/mingw-w64-x86_64.toolchain.cmake" -DNXRT_MINGW_BIN="$MINGW_BIN")
    CMAKE_ARGS+=(-DFETCHCONTENT_SOURCE_DIR_SDL3="$DEPS_CACHE/sdl3-src")
    # xaudio2: the runtime's #pragma comment(lib, "xaudio2.lib") makes lld look for libxaudio2.a, which llvm-mingw does not ship
    # (it has libxaudio2_9.a). The alias archive is made in the build tree and handed to CMake.
    XA_DIR="$RT_BUILD/mingw-lib"
    mkdir -p "$XA_DIR"
    if [ ! -f "$XA_DIR/libxaudio2.a" ]; then
        src="$MINGW_BIN/../x86_64-w64-mingw32/lib/libxaudio2_9.a"
        [ -f "$src" ] || die "missing $src"
        cp "$src" "$XA_DIR/libxaudio2.a"
    fi
    CMAKE_ARGS+=(-DNXRT_MINGW_XAUDIO2_DIR="$XA_DIR")
fi
cmake "${CMAKE_ARGS[@]}" || die "configure failed"
[ "$CONFIG_ONLY" = 1 ] && { log "configured"; exit 0; }

log "build runtime"
# Targets in dependency order, so that a source the port agents are still working on is reported on its own (the first failing
# target names the library). The game module's libraries (the boot executable links them) follow the runtime libraries.
# `tests` builds the test executables as well.
RT_TARGETS=(nxrt_os nxrt nxrt_gfx nxrt_game_xc3ns2_data nxrt_game_xc3ns2_core nxrt_game_xc3ns2)
if [ "$RUN_TESTS" = 1 ]; then
    RT_TARGETS+=(nxrt_tests nxrt_gfx_tests)
fi
rc_all=0
for tgt in "${RT_TARGETS[@]}"; do
    if ! cmake --build "$RT_BUILD" --target "$tgt" -j "$JOBS"; then
        echo "!! target $tgt failed" >&2
        rc_all=1
        break
    fi
done
[ $rc_all -ne 0 ] && exit 1
if [ "$RUN_TESTS" = 1 ]; then
    log "ctest ($RT_BUILD)"
    # CTEST_ARGS lets CI add flags without a second code path (e.g. -N to build only, or --output-junit).
    # shellcheck disable=SC2086
    ctest --test-dir "$RT_BUILD" --output-on-failure -j "$JOBS" ${CTEST_ARGS:-}
    exit $?
fi
[ "$RUNTIME_ONLY" = 1 ] && { log "runtime done"; exit 0; }

# ---- 2. the lifted game code -----------------------------------------------------------------------------------------
MODULES=(rtld main subsdk0 subsdk1 subsdk2 subsdk3 sdk)
LIFT="$BUILD/lift"
if [ ! -d "$LIFT" ]; then
    echo "!! no lifted code at $LIFT: the boot executable is not built (the lift is made with nxrecomp from the game's ExeFS)" >&2
    exit 1
fi
# Lifted C++ flags: -O2 -march=x86-64-v3 by default (override via XC3_LIFT_OPT / XC3_LIFT_ARCH; the lifter already marks
# pathological functions NX_OPTNONE, and x86-64-v3 turns thousands of libm fmaf/fma calls into inline 1-cycle hardware FMA
# plus AVX2/BMI1/BMI2/F16C/POPCNT while -ffp-contract=off preserves exact AArch64 rounding), no exceptions/RTTI,
# -fno-strict-aliasing, and -mcx16 (128-bit exclusives -> cmpxchg16b).
LIFT_OPT="${XC3_LIFT_OPT:--O2}"
LIFT_ARCH="${XC3_LIFT_ARCH:-x86-64-v3}"
LIFT_FLAGS=(-std=c++20 "$LIFT_OPT" "-march=$LIFT_ARCH" -w -fno-exceptions -fno-rtti -fno-strict-aliasing -ffp-contract=off -mcx16)
if [ "$SKIP_LIFT" = 0 ]; then
    log "lifted code ($OBJ)"
    export CXX AR
    for m in "${MODULES[@]}"; do
        src="$LIFT/$m"
        out="$OBJ/$m"
        [ -d "$src" ] || { echo "!! no lift for $m at $src" >&2; rc_all=1; continue; }
        mkdir -p "$out"
        mapfile -t tus < <(ls "$src"/c_*.cpp "$src"/module_*.cpp 2>/dev/null | sort)
        n=${#tus[@]}
        [ "$n" -eq 0 ] && { echo "!! no .cpp under $src" >&2; rc_all=1; continue; }
        t0=$(date +%s)
        # The lift is deterministic, so a newer object means an up-to-date one; -I"$src" so each shard finds its own funcs.h.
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

# ---- 3. the boot executable ------------------------------------------------------------------------------------------
# build/<flavour>/xc3_boot: the boot harness + the two SDK 21.4.4 bridges shared with XC2 + the seven lifted modules + the runtime.
log "link ($EXE)"
INCS=(
    -I"$REPO/third_party/nxrecomp/recomp/include"
    -I"$RUNTIME/include"
    -I"$RUNTIME/games"
    -I"$REPO/xc3/src"
    -I"$DEPS_CACHE/volk-src"
    -I"$DEPS_CACHE/vulkan_headers-src/include"
    -I"$DEPS_CACHE/vma-src/include"
    -I"$DEPS_CACHE/imgui-src"
)
if [ "$FLAVOUR" = "mingw" ]; then
    INCS+=(-I"$DEPS_CACHE/sdl3-src/include")
fi
BOOT_OBJS=()
for src in "$REPO/xc3/src/xc3_boot.cpp" "$REPO/xc3/src/sdk_opus.cpp" "$REPO/xc3/src/sdk_audio.cpp"; do
    o="$RT_BUILD/$(basename "${src%.cpp}").obj"
    BOOT_OBJS+=("$o")
    "$CXX" -std=c++20 -O2 -w -fno-strict-aliasing -DVMA_STATIC_VULKAN_FUNCTIONS=0 -DVMA_DYNAMIC_VULKAN_FUNCTIONS=1 \
        "${INCS[@]}" -c "$src" -o "$o" || die "compile failed: $src"
done
GAME="$RT_BUILD/games/xc3ns2"
for f in "$GAME/libnxrt_game_xc3ns2.a" "$GAME/libnxrt_game_xc3ns2_core.a" "$GAME/libnxrt_game_xc3ns2_data.a" "$RT_BUILD/libnxrt_gfx.a" "$RT_BUILD/libnxrt_imgui.a" \
         "$RT_BUILD/libnxrt_volk.a" "$RT_BUILD/libnxrt_tiling.a" "$RT_BUILD/libnxrt_astc2bc7.a" "$RT_BUILD/libnxrt_zstd.a" \
         "$RT_BUILD/third_party/dav1d/libnxrt_dav1d.a" "$RT_BUILD/libnxrt.a" "$RT_BUILD/libnxrt_os.a"; do
    [ -f "$f" ] || die "missing $f"
done
LIFT_LIBS=()
for m in "${MODULES[@]}"; do
    LIFT_LIBS+=("$OBJ/$m/lib$m.a")
done
# --disable-high-entropy-va (mingw) is mandatory, not cosmetic: without it lld sets HIGH_ENTROPY_VA, host buffers land above 2^39
# and the guest ranges at 0x71_0000_0000 and up are no longer free (hipc.cpp then rejects every descriptor).
# Linux: --export-dynamic so the runtime's frames resolve by name from the dynamic symbol table; a 64 MiB main stack.
RUNTIME_LIBS=(
    "$GAME/libnxrt_game_xc3ns2.a" "$GAME/libnxrt_game_xc3ns2_core.a" "$GAME/libnxrt_game_xc3ns2_data.a"
    "$RT_BUILD/libnxrt_gfx.a"
    "$RT_BUILD/libnxrt_imgui.a" "$RT_BUILD/libnxrt_volk.a" "$RT_BUILD/libnxrt_tiling.a"
    "$RT_BUILD/libnxrt_astc2bc7.a" "$RT_BUILD/libnxrt_zstd.a" "$RT_BUILD/third_party/dav1d/libnxrt_dav1d.a"
)
if [ "$FLAVOUR" = "mingw" ]; then
    # The static SDL3 the runtime built; the mingw system libraries replace the #pragma comment(lib) directives.
    LINK=(
        "$CXX" -static -o "$EXE" "${BOOT_OBJS[@]}"
        -Wl,--disable-high-entropy-va -Wl,--stack,67108864 -Wl,-Map="$RT_BUILD/xc3_boot.map"
        "${LIFT_LIBS[@]}" "${RUNTIME_LIBS[@]}" "$RT_BUILD/_deps/sdl3-build/libSDL3.a"
        "$RT_BUILD/libnxrt.a" "$RT_BUILD/libnxrt_os.a"
        -L"$XA_DIR"
        -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid
        -ladvapi32 -lsetupapi -lshell32 -ldinput8 -lpsapi -ldbghelp -lbcrypt -lshlwapi
        -lxaudio2 -lavrt -lwindowscodecs -lhid
    )
else
    LINK=(
        "$CXX" -o "$EXE" "${BOOT_OBJS[@]}"
        -Wl,-z,stack-size=67108864 -Wl,--export-dynamic -Wl,-Map="$RT_BUILD/xc3_boot.map"
        -Wl,--start-group "${LIFT_LIBS[@]}" "${RUNTIME_LIBS[@]}" "$RT_BUILD/libnxrt_os.a" "$RT_BUILD/libnxrt.a" -Wl,--end-group
        -lSDL3 -lvulkan -lvpx -lvorbis -logg -lpthread -ldl -lm
    )
fi
"${LINK[@]}" || die "link failed"
if [ "$FLAVOUR" = "mingw" ]; then
    # src/diag/symbols.cpp accepts a map only when it carries the image's timestamp (lld's does not): the runtime's POST_BUILD step.
    cmake -DNXRT_MAP="$RT_BUILD/xc3_boot.map" -DNXRT_EXE="$EXE" -P "$RUNTIME/cmake/mingw_stamp_map.cmake"
fi

log "artefact"
ls -la "$EXE"
file "$EXE"
