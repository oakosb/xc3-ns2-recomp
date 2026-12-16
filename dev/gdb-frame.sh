#!/usr/bin/env bash
# Run the game under gdb and interrupt it at a chosen script frame (so the guest state
# matches between runs), dumping every thread's real stack.
#
#   dev/gdb-frame.sh <binary> <ini|none> <script> <name> <frame> [max-seconds]
set -euo pipefail

DEV_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DEV_DIR/.." && pwd)"
BIN="$1"; INI="$2"; SCRIPT="$3"; NAME="$4"; FRAME="$5"; MAXS="${6:-180}"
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
gdb -batch \
    -ex 'set pagination off' \
    -ex 'set confirm off' \
    -ex 'set print thread-events off' \
    -ex run \
    -ex 'info threads' \
    -ex 'thread apply all bt 12' \
    -ex 'kill' \
    --args "$BIN" --exefs "$PROGRAM/exefs" --log xc3_boot.log \
    > "$OUT/stacks.txt" 2>&1 &
GPID=$!
echo "gdb pid $GPID, waiting for frame $FRAME"
start=$(date +%s)
while kill -0 "$GPID" 2>/dev/null; do
    n=$(grep -c '' "$OUT/trace.jsonl" 2>/dev/null || echo 0)
    now=$(date +%s)
    if [ "${n:-0}" -ge "$((FRAME + 2))" ]; then
        echo "frame ${n} reached at $((now-start))s: interrupting"
        kill -INT "$GPID" 2>/dev/null || true
        break
    fi
    if [ $((now-start)) -ge "$MAXS" ]; then
        echo "timeout at frame ${n}: interrupting"
        kill -INT "$GPID" 2>/dev/null || true
        break
    fi
    sleep 0.2
done
wait "$GPID" 2>/dev/null || true
cp -f "$RUN/xc3_boot.log" "$OUT/xc3_boot.log" 2>/dev/null || true
echo "snapshot $NAME: $(wc -l < "$OUT/stacks.txt") lines"
