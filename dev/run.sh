#!/usr/bin/env bash
# Scripted run helper for the XC3 Switch 2 bring-up.
#
#   dev/run.sh <script.nxs> <out-name> [extra xc3_boot args]
#
# Wraps run.sh (native flavour) with the test tooling keys. XC3 has no
# tests/sites/*.sites file, so [test] frame_source must be "tick": with the default
# "hook" source no frame boundary is ever fired and the freeze watchdog ends the run at
# frame 0 before the first frame is even presented.
set -euo pipefail

DEV_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DEV_DIR/.." && pwd)"
SCRIPT="$1"
NAME="$2"
shift 2

OUT="$DEV_DIR/out/$NAME"
rm -rf "$OUT"
mkdir -p "$OUT"

export NXRT_TEST_SCRIPT="$(realpath -e "$SCRIPT")"
export NXRT_TEST_OUT="$OUT"
export NXRT_TEST_FRAME_SOURCE="${NXRT_TEST_FRAME_SOURCE:-tick}"
export NXRT_TEST_WALL_TIMEOUT_S="${NXRT_TEST_WALL_TIMEOUT_S:-900}"
# a long load (main-menu -> gameplay) looks exactly like a hang; keep the watchdog for its
# thread dump but do not let it end the run
export NXRT_TEST_FREEZE_EXIT=0
export NXRT_DIAG_WATCHDOG_SECONDS="${NXRT_DIAG_WATCHDOG_SECONDS:-120}"

exec "$ROOT/run.sh" native "$@"
