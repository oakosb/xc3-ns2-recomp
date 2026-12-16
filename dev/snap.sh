#!/usr/bin/env bash
# Run the Event Theater probe and take a gdb snapshot of every host thread while
# the loading spinner is up.
#
#   dev/snap.sh <binary> <ini|none> <name> <snapshot-seconds> [extra args]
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

rm -rf "$OUT"
mkdir -p "$OUT"
if [ -d "$SEED" ]; then
    cp -f "$SEED"/pipeline_cache.bin "$RUN"/pipeline_cache.bin 2>/dev/null || true
    cp -f "$SEED"/pipeline_keys.bin "$RUN"/pipeline_keys.bin 2>/dev/null || true
fi
rm -f "$RUN/nxrt.ini"
[ "$INI" != "none" ] && cp -f "$INI" "$RUN/nxrt.ini"

export NXRT_TEST_SCRIPT="$DEV_DIR/scripts/et-ab.nxs"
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
"$BIN" --exefs "$PROGRAM/exefs" --log xc3_boot.log "$@" &
PID=$!
echo "pid $PID"
sleep "$AT"
echo "frame at snapshot: $(grep -c '' "$OUT/trace.jsonl" 2>/dev/null || echo '?') lines in trace"
# All host threads, with the guest (lifted) frames gdb can name.
gdb -p "$PID" -batch \
    -ex 'set pagination off' \
    -ex 'info threads' \
    -ex 'thread apply all bt 14' \
    > "$OUT/stacks.txt" 2>&1 || true
echo "snapshot written to $OUT/stacks.txt"
wait "$PID" || true
cp -f "$RUN/xc3_boot.log" "$OUT/xc3_boot.log" 2>/dev/null || true
