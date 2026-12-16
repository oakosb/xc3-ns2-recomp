#!/usr/bin/env bash
# Run the game under gdb with a gdb command file, stopping when the test script passes.
#
#   dev/gdb-run.sh <binary> <ini|none> <script> <out-name> <gdb-script> [max-seconds]
set -euo pipefail

DEV_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DEV_DIR/.." && pwd)"
BIN="$1"; INI="$2"; SCRIPT="$3"; NAME="$4"; GDBSCRIPT="$5"; MAXS="${6:-180}"
RUN="$ROOT/build/probe/run"
SEED="$ROOT/build/probe/seed"
OUT="$DEV_DIR/out/$NAME"
DUMP="${XC3_DUMP_DIR:-$ROOT/../xc3_sw2_extracted}"
PROGRAM="$DUMP/00_update_040074F013262001/program/1"

rm -rf "$OUT"; mkdir -p "$OUT"
if [ -d "$SEED" ]; then
    cp -f "$SEED"/pipeline_cache.bin "$RUN"/pipeline_cache.bin 2>/dev/null || true
    cp -f "$SEED"/pipeline_keys.bin "$RUN"/pipeline_keys.bin 2>/dev/null || true
fi
rm -f "$RUN/nxrt.ini"
[ "$INI" != "none" ] && cp -f "$INI" "$RUN/nxrt.ini"

export NXRT_TEST_SCRIPT="$SCRIPT"
export NXRT_TEST_OUT="$OUT"
export NXRT_TEST_FRAME_SOURCE=tick
export NXRT_TEST_WALL_TIMEOUT_S=300
export NXRT_TEST_FREEZE_EXIT=0
export NXRT_DIAG_WATCHDOG_SECONDS=120
export NXRT_SCHED_RENDER_PLACE=apart
export NXRT_FS_ROMFS="$PROGRAM/romfs"
export NXRT_AOC_DIR="$RUN/dlc"

ulimit -s 65536 2>/dev/null || true
cd "$RUN"
set +e
timeout -s INT -k 30 "$MAXS" gdb -batch -x "$GDBSCRIPT" \
    --args "$BIN" --exefs "$PROGRAM/exefs" --log xc3_boot.log \
    > "$OUT/gdb.txt" 2>&1
set -e
cp -f "$RUN/xc3_boot.log" "$OUT/xc3_boot.log" 2>/dev/null || true
echo "gdb run $NAME done: $(wc -l < "$OUT/gdb.txt") lines"
