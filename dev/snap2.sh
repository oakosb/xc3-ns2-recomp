#!/usr/bin/env bash
# Run the Event Theater probe and ask the runtime watchdog for a full thread dump while
# the loading spinner is up (the runtime honours <exe dir>/dump_threads).
#
#   dev/snap2.sh <binary> <ini|none> <name> <dump-seconds> [extra args]
set -euo pipefail

DEV_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DEV_DIR/.." && pwd)"
BIN="$1"
INI="$2"
NAME="$3"
AT="$4"
shift 4

RUN="$ROOT/build/probe/run"
SEED="$ROOT/build/probe/seed"
OUT="$DEV_DIR/out/$NAME"
DUMP="${XC3_DUMP_DIR:-$ROOT/../xc3_sw2_extracted}"
PROGRAM="$DUMP/00_update_040074F013262001/program/1"
EXEDIR="$(dirname "$BIN")"

rm -rf "$OUT"
mkdir -p "$OUT"
if [ -d "$SEED" ]; then
    cp -f "$SEED"/pipeline_cache.bin "$RUN"/pipeline_cache.bin 2>/dev/null || true
    cp -f "$SEED"/pipeline_keys.bin "$RUN"/pipeline_keys.bin 2>/dev/null || true
fi
rm -f "$RUN/nxrt.ini"
[ "$INI" != "none" ] && cp -f "$INI" "$RUN/nxrt.ini"
rm -f "$EXEDIR/dump_threads" "$EXEDIR/xc3_boot_freeze.txt"

export NXRT_TEST_SCRIPT="$DEV_DIR/scripts/et-ab.nxs"
export NXRT_TEST_OUT="$OUT"
export NXRT_TEST_FRAME_SOURCE=tick
export NXRT_TEST_WALL_TIMEOUT_S=300
export NXRT_TEST_FREEZE_EXIT=0
export NXRT_DIAG_WATCHDOG_SECONDS="${NXRT_DIAG_WATCHDOG_SECONDS:-120}"
export NXRT_DIAG_FREEZE_RESAMPLE_S="${NXRT_DIAG_FREEZE_RESAMPLE_S:-4}"
export NXRT_SCHED_RENDER_PLACE=apart
export NXRT_FS_ROMFS="$PROGRAM/romfs"
export NXRT_AOC_DIR="$RUN/dlc"

ulimit -s 65536 2>/dev/null || true
cd "$RUN"
"$BIN" --exefs "$PROGRAM/exefs" --log xc3_boot.log "$@" &
PID=$!
echo "pid $PID, dump request in $AT s"
sleep "$AT"
echo "requesting thread dump at $(date +%T)"
: > "$EXEDIR/dump_threads.$PID"
sleep 3
wait "$PID" || true
cp -f "$RUN/xc3_boot.log" "$OUT/xc3_boot.log" 2>/dev/null || true
cp -f "$EXEDIR/xc3_boot_freeze.txt" "$OUT/freeze.txt" 2>/dev/null || true
echo "done: $OUT/freeze.txt"
