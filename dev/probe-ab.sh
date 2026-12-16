#!/usr/bin/env bash
# Controlled A/B probe for the Event Theater stall.
#
#   dev/probe-ab.sh <binary> <ini|none> <name> [extra xc3_boot args]
#
# Runs dev/scripts/et-ab.nxs in build/probe/run with the given binary and ini
# variant. The pipeline cache is restored from build/probe/seed before every run
# so the variants start from the same shader state. Logs and samples are copied to
# dev/out/<name>/.
set -euo pipefail

DEV_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DEV_DIR/.." && pwd)"
BIN="$1"
INI="$2"
NAME="$3"
shift 3

RUN="$ROOT/build/probe/run"
SEED="$ROOT/build/probe/seed"
OUT="$DEV_DIR/out/$NAME"
DUMP="${XC3_DUMP_DIR:-$ROOT/../xc3_sw2_extracted}"
PROGRAM="$DUMP/00_update_040074F013262001/program/1"

rm -rf "$OUT"
mkdir -p "$OUT"

# Same starting pipeline state for every variant.
if [ -d "$SEED" ]; then
    cp -f "$SEED"/pipeline_cache.bin "$RUN"/pipeline_cache.bin 2>/dev/null || true
    cp -f "$SEED"/pipeline_keys.bin "$RUN"/pipeline_keys.bin 2>/dev/null || true
fi

rm -f "$RUN/nxrt.ini"
if [ "$INI" != "none" ]; then
    cp -f "$INI" "$RUN/nxrt.ini"
fi

export NXRT_TEST_SCRIPT="${NXRT_TEST_SCRIPT:-$DEV_DIR/scripts/et-ab.nxs}"
export NXRT_TEST_OUT="${NXRT_TEST_OUT:-$OUT}"
export NXRT_TEST_FRAME_SOURCE=tick
export NXRT_TEST_WALL_TIMEOUT_S="${NXRT_TEST_WALL_TIMEOUT_S:-300}"
export NXRT_TEST_FREEZE_EXIT=0
export NXRT_DIAG_WATCHDOG_SECONDS="${NXRT_DIAG_WATCHDOG_SECONDS:-120}"
export NXRT_SCHED_RENDER_PLACE=apart
export NXRT_FS_ROMFS="$PROGRAM/romfs"
export NXRT_AOC_DIR="$RUN/dlc"
export NXRT_PROF_SAMPLE_HZ="${NXRT_PROF_SAMPLE_HZ:-100}"
export NXRT_PROF_SAMPLE_OUT="$OUT/samples.folded"

ulimit -s 65536 2>/dev/null || true
cd "$RUN"
set +e
"$BIN" --exefs "$PROGRAM/exefs" --log xc3_boot.log "$@"
rc=$?
set -e
cp -f "$RUN/xc3_boot.log" "$OUT/xc3_boot.log" 2>/dev/null || true
echo "probe $NAME: exit $rc"
