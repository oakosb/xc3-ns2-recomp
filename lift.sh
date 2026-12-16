#!/usr/bin/env bash
# Lift XC3 (Switch 2 Edition) ExeFS NSO modules to C++ in build/lift/ using nxrecomp.
#
#   ./lift.sh                    # lift all 7 modules
#   ./lift.sh --jobs 16          # override worker count (default: nproc; also JOBS=N)
#   ./lift.sh main sdk           # lift only the named module(s)
#   ./lift.sh --android          # lift for the Android-arm64 target into build/lift-android/
#
# Environment (all optional):
#   XC3_DUMP_DIR   extracted game dump (default: <project>/../xc3_sw2_extracted)
#   XC3_EXEFS_DIR  override ExeFS directory directly
#   JOBS           parallel worker count (default: nproc)
#
# Output is deterministic (_write_if_changed skips unchanged shards). Per-module logs go to
# build/lift[-android]/<module>.lift.log and a timing summary goes to build/lift[-android]/SUMMARY.txt.
# The Android target uses low fixed module bases (0x40000000.. range) because Bionic/ART's CFI shadow and Scudo arenas
# occupy the desktop 0x7100000000.. range at random; the lifted C++ embeds whatever base it was lifted for.
set -euo pipefail

PROJECT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
NX="$PROJECT/third_party/nxrecomp/recomp"
OUT="$PROJECT/build/lift"
JOBS="${JOBS:-$(nproc)}"
TARGET="host"

die() { printf 'lift.sh: %s\n' "$*" >&2; exit 1; }
usage() { sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

FILTER=()
while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help|help) usage; exit 0 ;;
        --jobs)         [ $# -gt 1 ] || die "--jobs needs a number"; JOBS="$2"; shift 2 ;;
        --jobs=*)       JOBS="${1#--jobs=}"; shift ;;
        --android)      TARGET="android"; shift ;;
        -*)             die "unknown option: $1" ;;
        *)              FILTER+=("$1"); shift ;;
    esac
done
case "$JOBS" in ''|*[!0-9]*) die "--jobs needs a number (got '$JOBS')" ;; esac
[ "$JOBS" -ge 1 ] || die "--jobs must be at least 1"

if [ -n "${XC3_EXEFS_DIR:-}" ]; then
    EXEFS="$(realpath -e "$XC3_EXEFS_DIR" 2>/dev/null)" || die "ExeFS dir not found: $XC3_EXEFS_DIR"
else
    DUMP="$(realpath -e "${XC3_DUMP_DIR:-$PROJECT/../xc3_sw2_extracted}" 2>/dev/null)" \
        || die "Game dump not found: ${XC3_DUMP_DIR:-$PROJECT/../xc3_sw2_extracted} (set XC3_DUMP_DIR)"
    EXEFS="$DUMP/00_update_040074F013262001/program/1/exefs"
fi
[ -f "$EXEFS/main" ] || die "ExeFS missing main module at $EXEFS"
[ -d "$NX/nxrecomp" ] || die "nxrecomp not found at $NX"

# module:base:index  (index = position in games/xc3ns2/config.py modules list)
if [ "$TARGET" = "android" ]; then
    OUT="$PROJECT/build/lift-android"
    # Must match the __ANDROID__ block in third_party/fefw-recomp/runtime/include/nxrt/memory.h.
    ALL_MODULES=(
        "rtld:0x4900000000:3"
        "main:0x4000000000:0"
        "subsdk0:0x4800000000:2"
        "subsdk3:0x48C0000000:6"
        "sdk:0x4400000000:1"
        "subsdk2:0x4880000000:5"
        "subsdk1:0x4840000000:4"
    )
else
    ALL_MODULES=(
        "rtld:0x7700000000:3"
        "main:0x7100000000:0"
        "subsdk0:0x7600000000:2"
        "subsdk3:0x76C0000000:6"
        "sdk:0x7500000000:1"
        "subsdk2:0x7680000000:5"
        "subsdk1:0x7640000000:4"
    )
fi

want_module() {
    [ ${#FILTER[@]} -eq 0 ] && return 0
    for f in "${FILTER[@]}"; do
        [ "$f" = "$1" ] && return 0
    done
    return 1
}

# A filter that matches no module is a typo or a dump path passed where a module name belongs. Both used to exit 0
# having lifted nothing, which reads exactly like a successful no-op lift: name the modules and refuse instead.
if [ ${#FILTER[@]} -gt 0 ]; then
    known=""
    for spec in "${ALL_MODULES[@]}"; do
        IFS=: read -r m _base _idx <<< "$spec"
        known="$known $m"
    done
    for f in "${FILTER[@]}"; do
        case " $known " in
            *" $f "*) ;;
            *) die "'$f' is not a module (want one of:$known). The dump directory is chosen with XC3_DUMP_DIR or XC3_EXEFS_DIR, not as an argument." ;;
        esac
    done
fi

mkdir -p "$OUT"
SUMMARY="$OUT/SUMMARY.txt"
: > "$SUMMARY"

cd "$NX"
rc_all=0
for spec in "${ALL_MODULES[@]}"; do
    IFS=: read -r m base idx <<< "$spec"
    want_module "$m" || continue
    [ -f "$EXEFS/$m" ] || die "missing module $EXEFS/$m"

    sites="$PROJECT/xc3/sites/sites-$m.txt"
    if [ "$TARGET" = "android" ] && [ -f "$sites" ]; then
        # xc3/sites/*.txt lists hook sites at the desktop bases (0x71.., 0x75.., 0x77..); the lifter matches addresses exactly,
        # so translate them to the Android lift bases. Without this the Android lift has NO entry/inline hooks at all
        # (no play frame hook -> no pad/keyboard input, no timestep hooks, no VAMM init hook, no scene-size hooks).
        case "$m" in
            main)    desktop_base=0x7100000000 ;;
            rtld)    desktop_base=0x7700000000 ;;
            sdk)     desktop_base=0x7500000000 ;;
            subsdk0) desktop_base=0x7600000000 ;;
            subsdk1) desktop_base=0x7640000000 ;;
            subsdk2) desktop_base=0x7680000000 ;;
            subsdk3) desktop_base=0x76C0000000 ;;
            *)       desktop_base="$base" ;;
        esac
        mkdir -p "$OUT/sites"
        sites="$OUT/sites/sites-$m.txt"
        python3 - "$PROJECT/xc3/sites/sites-$m.txt" "$sites" "$desktop_base" "$base" <<'PYSITES'
import re, sys
src, dst, frm, to = sys.argv[1], sys.argv[2], int(sys.argv[3], 0), int(sys.argv[4], 0)
pat = re.compile(r'^(\s*(?:entryhook|inline|midhook)\s+)([0-9a-fA-F]+)(.*)$')
out = []
for line in open(src, encoding='utf-8'):
    m = pat.match(line.rstrip('\n'))
    if m:
        addr = int(m.group(2), 16) + (to - frm)
        line = m.group(1) + format(addr, '016x') + m.group(3) + '\n'
    out.append(line)
open(dst, 'w', encoding='utf-8').writelines(out)
PYSITES
        sites_label="$sites"
    fi
    args=(lift "$EXEFS/$m" "$OUT/$m" --game xc3ns2 --name "$m" --base "$base" --index "$idx" --jobs "$JOBS")
    if [ -f "$sites" ]; then
        args+=(--sites "$sites")
        [ -n "${sites_label:-}" ] || sites_label="$sites"
    else
        sites_label="none"
    fi

    t0=$(date +%s%N)
    set +e
    python3 -m nxrecomp "${args[@]}" > "$OUT/$m.lift.log" 2>&1
    rc=$?
    set -e
    t1=$(date +%s%N)
    ms=$(( (t1 - t0) / 1000000 ))

    {
        printf '=== %s base=%s index=%s jobs=%s sites=%s ===\n' "$m" "$base" "$idx" "$JOBS" "$sites_label"
        printf 'wall_ms=%d rc=%d\n' "$ms" "$rc"
        tail -n 5 "$OUT/$m.lift.log"
        printf '\n'
    } >> "$SUMMARY"
    printf '%-10s rc=%d  %4d.%ds\n' "$m" "$rc" "$((ms / 1000))" "$(((ms % 1000) / 100))"
    [ "$rc" -ne 0 ] && rc_all=1
done

echo "ALL DONE" >> "$SUMMARY"
exit "$rc_all"
