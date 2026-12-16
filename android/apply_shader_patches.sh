#!/usr/bin/env bash
# Apply the Android-only auto-exposure shader workaround to the user's OWN shader cache, on the device.
#
# This script ships no game shader bytes. It disassembles the user's cache/build/shader_cache/spirv/53676352b864aaed.spv
# (generated locally from the user's own dump), changes one SPIR-V instruction (the second 1x1 R16F output store, the
# exposure value, becomes the float constant 1.0 already present in the shader), reassembles it into a temporary file,
# pushes only that patched module to the app's device cache and clears the pipeline cache.
#
# Requires spirv-dis and spirv-as (SPIRV-Tools), e.g. `apt install spirv-tools`.
#
#   ./android/apply_shader_patches.sh [adb-serial]        (or ANDROID_SERIAL / ANDROID_DEVICE)
#   ./android/apply_shader_patches.sh --out /tmp/patched.spv   (only generate the patched module)
set -euo pipefail
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
HASH="53676352b864aaed"
SRC="${XC3_SHADER_SRC:-$ROOT/build/shader_cache/spirv/$HASH.spv}"
OUT=""
SERIAL=""
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="${2:?--out needs a path}"; shift 2 ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) SERIAL="$1"; shift ;;
    esac
done
command -v spirv-dis >/dev/null || { echo "spirv-dis not found (install spirv-tools)" >&2; exit 1; }
command -v spirv-as  >/dev/null || { echo "spirv-as not found (install spirv-tools)" >&2; exit 1; }
[ -f "$SRC" ] || { echo "original shader not found: $SRC (set XC3_SHADER_SRC to your local cache)" >&2; exit 1; }
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
# Disassemble with numeric ids so reassembly is deterministic for this cache.
spirv-dis --raw-id "$SRC" > "$TMP/in.spvasm"
python3 - "$TMP/in.spvasm" "$TMP/out.spvasm" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
lines = open(src, encoding='utf-8').read().splitlines()
if not any('OpIsNan' in l for l in lines):
    sys.exit('unexpected shader: no OpIsNan guard found (already patched or a different build?)')
stores = [i for i, l in enumerate(lines) if l.strip().startswith('OpStore ')]
if len(stores) < 8:
    sys.exit('unexpected shader: fewer than 8 stores before the end')
last8 = stores[-8:]
value = lines[last8[7]].split()[-1]          # out1.w = float 1.0
parts = lines[last8[4]].split()               # out1.x = the guarded exposure
if parts[0] != 'OpStore' or len(parts) != 3:
    sys.exit('unexpected shader: out1.x store not in the expected place')
if parts[2] == value:
    sys.exit('this cache is already patched')
lines[last8[4]] = '               OpStore %s %s' % (parts[1], value)
open(dst, 'w', encoding='utf-8').write('\n'.join(lines) + '\n')
PY
spirv-as --target-env vulkan1.2 "$TMP/out.spvasm" -o "$TMP/$HASH.spv"
if [ -n "$OUT" ]; then
    cp "$TMP/$HASH.spv" "$OUT"
    echo "wrote $OUT"
    exit 0
fi
SERIAL="${SERIAL:-${ANDROID_SERIAL:-${ANDROID_DEVICE:-}}}"
ADB=(adb); [ -n "$SERIAL" ] && ADB+=(-s "$SERIAL")
PKG="${XC3_PACKAGE:-org.nxrt.xc3ns2}"
DEST="/sdcard/Android/data/$PKG/files/xc3/shader_cache/spirv"
"${ADB[@]}" shell "test -d '$DEST'" || { echo "$DEST is missing: push the full shader cache first" >&2; exit 1; }
"${ADB[@]}" push "$TMP/$HASH.spv" "$DEST/$HASH.spv"
# The pipeline cache keys on the SPIR-V content; drop it so the changed shader is compiled again.
"${ADB[@]}" shell "run-as $PKG rm -f files/run/pipeline_cache.bin" 2>/dev/null || true
echo "applied the exposure patch to $DEST/$HASH.spv; restart the app"
