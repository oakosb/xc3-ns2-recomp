#!/usr/bin/env bash
# Start the Xenoblade Chronicles 3 (Switch 2 Edition) recompilation. Pass xc3_boot options after the flavour.
#
#   ./run.sh              # the native build (build/native/xc3_boot), same as `native`
#   ./run.sh native       # Linux ELF
#   ./run.sh mingw        # the llvm-mingw build (build/mingw/xc3_boot.exe) under Wine
#   ./run.sh native --max-seconds 60 --log run.log
#
# Environment (all optional):
#   XC3_DUMP_DIR                the extracted game dump (default: <project>/../xc3_sw2_extracted)
#   WINEPREFIX, WINEDEBUG       the mingw flavour only
#   NXRT_FS_ROMFS, NXRT_AOC_DIR, NXRT_AM_RESOLUTION, NXRT_UPSCALE_RENDER_QUALITY   optional overrides
#
# The run directory is build/run-<flavour> (the working directory of the game: its logs, settings and save data). The DLC
# packages of the dump are linked into its dlc/ folder and the shader cache is shared at build/shader_cache
# (SPIR-V is API-agnostic).
set -euo pipefail

PROJECT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
DUMP="${XC3_DUMP_DIR:-$PROJECT/../xc3_sw2_extracted}"
WINE="${WINE:-wine}"

FLAVOUR="native"
if [ $# -gt 0 ]; then
    case "$1" in
        native) FLAVOUR="native"; shift ;;
        mingw)  FLAVOUR="mingw";  shift ;;
    esac
fi

if [ "$FLAVOUR" = "mingw" ]; then
    RUN="$PROJECT/build/run-mingw"
    EXE="$PROJECT/build/mingw/xc3_boot.exe"
else
    RUN="$PROJECT/build/run-native"
    EXE="$PROJECT/build/native/xc3_boot"
fi
if [ ! -f "$EXE" ]; then
    printf 'Missing %s. Run %s/build.sh %s first.\n' "$EXE" "$PROJECT" "$FLAVOUR" >&2
    exit 1
fi
DUMP="$(realpath -e "$DUMP" 2>/dev/null)" || { printf 'Game dump not found: %s (set XC3_DUMP_DIR)\n' "$DUMP" >&2; exit 1; }
PROGRAM="$DUMP/00_update_040074F013262001/program/1"
if [ ! -f "$PROGRAM/exefs/main" ] || [ ! -d "$PROGRAM/romfs" ]; then
    printf 'Switch 2 ExeFS or RomFS missing in %s\n' "$PROGRAM" >&2
    exit 1
fi

mkdir -p "$RUN/dlc"
for package in "$DUMP"/*_addon_010074F01326300[12349]; do
    [ -d "$package/romfs" ] || continue
    id="${package##*_}"
    ln -sfn -- "$package" "$RUN/dlc/${id,,}"
done
# shared translated SPIR-V shader cache (API-agnostic across Linux and Windows)
if [ -d "$PROJECT/build/shader_cache" ] && [ ! -e "$RUN/shader_cache" ]; then
    ln -sfn -- "$PROJECT/build/shader_cache" "$RUN/shader_cache"
fi

ulimit -s 65536 2>/dev/null || true
cd "$RUN"

if [ "$FLAVOUR" = "mingw" ]; then
    export WINEPREFIX="${WINEPREFIX:-$PROJECT/build/wineprefix}"
    export WINEDEBUG="${WINEDEBUG:--all}"
    export NXRT_FS_ROMFS="${NXRT_FS_ROMFS:-Z:${PROGRAM//\//\\}\romfs}"
    export NXRT_AOC_DIR="${NXRT_AOC_DIR:-Z:${RUN//\//\\}\dlc}"
    exec "$WINE" "$EXE" --exefs "Z:${PROGRAM//\//\\}\exefs" --log xc3_boot.log "$@"
else
    export NXRT_FS_ROMFS="${NXRT_FS_ROMFS:-$PROGRAM/romfs}"
    export NXRT_AOC_DIR="${NXRT_AOC_DIR:-$RUN/dlc}"
    exec "$EXE" --exefs "$PROGRAM/exefs" --log xc3_boot.log "$@"
fi
