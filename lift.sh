#!/usr/bin/env bash
# Lift XC3 (Switch 2 Edition) ExeFS NSO modules to C++ in build/lift/ using nxrecomp.
#
#   ./lift.sh                    # lift all 7 modules
#   ./lift.sh --jobs 16          # override worker count (default: nproc; also JOBS=N)
#   ./lift.sh main sdk           # lift only the named module(s)
#
# Environment (all optional):
#   XC3_DUMP_DIR   extracted game dump (default: <project>/../xc3_sw2_extracted)
#   XC3_EXEFS_DIR  override ExeFS directory directly
#   JOBS           parallel worker count (default: nproc)
#
# Output is deterministic (_write_if_changed skips unchanged shards). Per-module logs go to
# build/lift/<module>.lift.log and a timing summary goes to build/lift/SUMMARY.txt.
set -euo pipefail

PROJECT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
NX="$PROJECT/third_party/nxrecomp/recomp"
OUT="$PROJECT/build/lift"
JOBS="${JOBS:-$(nproc)}"

die() { printf 'lift.sh: %s\n' "$*" >&2; exit 1; }
usage() { sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

FILTER=()
while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help|help) usage; exit 0 ;;
        --jobs)         [ $# -gt 1 ] || die "--jobs needs a number"; JOBS="$2"; shift 2 ;;
        --jobs=*)       JOBS="${1#--jobs=}"; shift ;;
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
ALL_MODULES=(
    "rtld:0x7700000000:3"
    "main:0x7100000000:0"
    "subsdk0:0x7600000000:2"
    "subsdk3:0x76C0000000:6"
    "sdk:0x7500000000:1"
    "subsdk2:0x7680000000:5"
    "subsdk1:0x7640000000:4"
)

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
    args=(lift "$EXEFS/$m" "$OUT/$m" --game xc3ns2 --name "$m" --base "$base" --index "$idx" --jobs "$JOBS")
    if [ -f "$sites" ]; then
        args+=(--sites "$sites")
        sites_label="$sites"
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
