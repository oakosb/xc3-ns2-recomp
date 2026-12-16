#!/usr/bin/env bash
# One-command installer & bootstrapper for Xenoblade Chronicles 3 (Nintendo Switch 2 Edition) static recompilation.
#
#   ./install.sh                              # check tools, bootstrap nxrecomp, lift, build native, prepare shaders
#   ./install.sh --dump /path/to/xc3_dump     # specify extracted Switch 2 dump directory
#   ./install.sh --exefs /path/to/exefs       # specify ExeFS directory directly
#   ./install.sh --mingw                      # also cross-build Windows build/mingw/xc3_boot.exe
#   ./install.sh --launcher                   # also build the Tauri 2 GUI launcher (build/xc3-launcher)
#   ./install.sh --desktop                    # install a Linux desktop entry (~/.local/share/applications/)
#   ./install.sh --skip-shaders               # skip --prepare-shaders step
#   ./install.sh --jobs N                     # override parallel worker count (default: nproc)
#
# Environment (all optional):
#   XC3_DUMP_DIR   extracted game dump (default: <project>/../xc3_sw2_extracted)
#   XC3_EXEFS_DIR  override ExeFS directory directly
#   NXRECOMP_TARBALL  pinned nxrecomp source (URL or local file; default: the e7a5a54 tarball from
#                     weile10000/xc2-ns2-recomp's v0.1.0 release). Upstream rewrote its history on
#                     2026-11-16, so the commit this build needs can no longer be cloned.
#   NXRECOMP_SHA256   expected checksum of that tarball (default: the release asset's; empty skips it)
set -euo pipefail

PROJECT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
DUMP_DIR="${XC3_DUMP_DIR:-$PROJECT/../xc3_sw2_extracted}"
EXEFS_DIR="${XC3_EXEFS_DIR:-}"
JOBS="${JOBS:-$(nproc)}"
BUILD_MINGW=0
BUILD_LAUNCHER=0
NO_LAUNCHER=0
INSTALL_DESKTOP=0
SKIP_SHADERS=0
NXRECOMP_COMMIT="e7a5a54"
NXRECOMP_TARBALL="${NXRECOMP_TARBALL:-https://github.com/weile10000/xc2-ns2-recomp/releases/download/v0.1.0/nxrecomp-e7a5a54-xc2.tar.gz}"
NXRECOMP_SHA256="${NXRECOMP_SHA256-6b140959ada4d74b1843783736569db03ab307d8b84fb376da9c77cdc0729419}"

log() { printf '\n==> %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
usage() { sed -n '2,16p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help)       usage; exit 0 ;;
        --dump)          [ $# -gt 1 ] || die "--dump needs a path"; DUMP_DIR="$2"; shift 2 ;;
        --dump=*)        DUMP_DIR="${1#--dump=}"; shift ;;
        --exefs)         [ $# -gt 1 ] || die "--exefs needs a path"; EXEFS_DIR="$2"; shift 2 ;;
        --exefs=*)       EXEFS_DIR="${1#--exefs=}"; shift ;;
        --jobs)          [ $# -gt 1 ] || die "--jobs needs a number"; JOBS="$2"; shift 2 ;;
        --jobs=*)        JOBS="${1#--jobs=}"; shift ;;
        --mingw)         BUILD_MINGW=1; shift ;;
        --launcher)      BUILD_LAUNCHER=1; shift ;;
        --no-launcher)   NO_LAUNCHER=1; shift ;;
        --desktop)       INSTALL_DESKTOP=1; shift ;;
        --skip-shaders)  SKIP_SHADERS=1; shift ;;
        *)               die "unknown option: $1 (try --help)" ;;
    esac
done

# ---- 1. Check host prerequisites -------------------------------------------------------------------------------------
log "Checking build prerequisites"
missing_cmds=()
for cmd in clang clang++ cmake ninja python3 git pkg-config tar patch sha256sum; do
    command -v "$cmd" >/dev/null 2>&1 || missing_cmds+=("$cmd")
done
if ! command -v curl >/dev/null 2>&1 && ! command -v wget >/dev/null 2>&1; then
    missing_cmds+=("curl")
fi
missing_pkgs=()
if command -v pkg-config >/dev/null 2>&1; then
    for pkg in sdl3 vpx vorbis ogg; do
        pkg-config --exists "$pkg" 2>/dev/null || missing_pkgs+=("$pkg")
    done
fi
if [ ${#missing_cmds[@]} -gt 0 ] || [ ${#missing_pkgs[@]} -gt 0 ]; then
    [ ${#missing_cmds[@]} -gt 0 ] && printf 'Missing commands: %s\n' "${missing_cmds[*]}" >&2
    [ ${#missing_pkgs[@]} -gt 0 ] && printf 'Missing pkg-config dev libraries: %s\n' "${missing_pkgs[*]}" >&2
    cat >&2 <<'EOF'

Install prerequisites for your distro:
  Arch / CachyOS:  sudo pacman -S clang cmake ninja python git pkgconf sdl3 libvpx libvorbis libogg zstd
  Fedora:          sudo dnf install clang cmake ninja-build python3 git pkgconf-pkg-config SDL3-devel libvpx-devel libvorbis-devel libogg-devel zstd
  Ubuntu / Debian: sudo apt install clang cmake ninja-build python3 git pkg-config libsdl3-dev libvpx-dev libvorbis-dev libogg-dev zstd
EOF
    exit 1
fi
printf 'All core prerequisites found (jobs=%s).\n' "$JOBS"

# ---- 2. Bootstrap third_party/nxrecomp (if not already present) ------------------------------------------------------
NX_DIR="$PROJECT/third_party/nxrecomp"
if [ ! -d "$NX_DIR/recomp/nxrecomp" ]; then
    # The upstream repository rewrote its history on 2026-11-16: the commit this build needs (e7a5a54) cannot be fetched, and a
    # clone of the old URL fails (or, worse, prompts for GitHub credentials). The sibling xc2 project publishes that exact tree as
    # a tarball, and CI bootstraps the same way (`.github/workflows/release.yml`, "Bootstrap & patch nxrecomp").
    log "Bootstrapping third_party/nxrecomp ($NXRECOMP_COMMIT tree + patches)"
    mkdir -p "$PROJECT/third_party"
    tmp="$(mktemp -d)"
    tarball="$tmp/nxrecomp.tar.gz"
    case "$NXRECOMP_TARBALL" in
        http://*|https://*)
            if command -v curl >/dev/null 2>&1; then
                curl -fsSL --retry 3 -o "$tarball" "$NXRECOMP_TARBALL" || die "could not download $NXRECOMP_TARBALL"
            elif command -v wget >/dev/null 2>&1; then
                wget -q -O "$tarball" "$NXRECOMP_TARBALL" || die "could not download $NXRECOMP_TARBALL"
            else
                die "need curl or wget to download the nxrecomp tree (or point NXRECOMP_TARBALL at a local file)"
            fi
            ;;
        *)
            cp -f "$NXRECOMP_TARBALL" "$tarball" || die "NXRECOMP_TARBALL not found: $NXRECOMP_TARBALL"
            ;;
    esac
    if [ -n "$NXRECOMP_SHA256" ]; then
        got="$(sha256sum "$tarball" | awk '{print $1}')"
        if [ "$got" != "$NXRECOMP_SHA256" ]; then
            rm -rf "$tmp"
            die "nxrecomp tarball checksum mismatch: got $got, expected $NXRECOMP_SHA256 (set NXRECOMP_SHA256= to skip, or NXRECOMP_TARBALL=<mirror>)"
        fi
    fi
    rm -rf "$NX_DIR"
    mkdir -p "$NX_DIR"
    tar -xzf "$tarball" -C "$NX_DIR" --strip-components=1 || { rm -rf "$tmp"; die "could not extract $NXRECOMP_TARBALL"; }
    rm -rf "$tmp"
    for patch in "$PROJECT"/tools/lifter/patches/*.patch; do
        [ -f "$patch" ] || continue
        # --forward: the tarball already carries the shared xc2-side patches, so some of ours are already in it.
        if patch -d "$NX_DIR" -p1 --forward --dry-run < "$patch" >/dev/null 2>&1; then
            printf 'Applying %s\n' "$(basename "$patch")"
            patch -d "$NX_DIR" -p1 --forward --no-backup-if-mismatch < "$patch" >/dev/null || die "$(basename "$patch") does not apply cleanly"
        else
            printf 'Already applied: %s\n' "$(basename "$patch")"
        fi
    done
    # A hunks-with-fuzz apply leaves a .orig copy of the file; a .rej means the tree is not the one these patches were made for.
    find "$NX_DIR" -name '*.orig' -delete 2>/dev/null || true
    if find "$NX_DIR" -name '*.rej' -print -quit | grep -q .; then
        die "a patch left .rej files under $NX_DIR: the nxrecomp tree is not the e7a5a54 one these patches were made for"
    fi
    # The XC3 game profile is tracked in this repository (xc3/recomp/xc3ns2/config.py); the patch set may carry an older copy.
    mkdir -p "$NX_DIR/recomp/games/xc3ns2"
    cp -f "$PROJECT/xc3/recomp/xc3ns2/config.py" "$NX_DIR/recomp/games/xc3ns2/config.py" || die "missing xc3/recomp/xc3ns2/config.py"
    [ -d "$NX_DIR/recomp/nxrecomp" ] || die "the nxrecomp tree is incomplete after bootstrapping: $NX_DIR"
else
    printf 'third_party/nxrecomp already present.\n'
fi

# ---- 3. Validate user's game dump ------------------------------------------------------------------------------------
log "Checking Xenoblade Chronicles 3 (Switch 2 Edition) dump"
if [ -n "$EXEFS_DIR" ]; then
    EXEFS="$(realpath -e "$EXEFS_DIR" 2>/dev/null)" || die "ExeFS directory not found: $EXEFS_DIR"
    [ -f "$EXEFS/main" ] || die "ExeFS missing main module: $EXEFS"
    export XC3_EXEFS_DIR="$EXEFS"
    printf 'ExeFS: %s\n' "$EXEFS"
else
    DUMP="$(realpath -e "$DUMP_DIR" 2>/dev/null)" || die "Game dump not found at $DUMP_DIR (pass --dump <dir> or set XC3_DUMP_DIR)"
    PROGRAM="$DUMP/00_update_040074F013262001/program/1"
    [ -f "$PROGRAM/exefs/main" ] || die "Missing Switch 2 ExeFS at $PROGRAM/exefs/main"
    [ -d "$PROGRAM/romfs" ] || die "Missing Switch 2 RomFS at $PROGRAM/romfs"
    export XC3_DUMP_DIR="$DUMP"
    printf 'Dump:  %s\n' "$DUMP"
fi

# ---- 4. Lift NSO modules ---------------------------------------------------------------------------------------------
log "Lifting 7 NSO modules (incremental; unchanged shards are skipped)"
"$PROJECT/lift.sh" --jobs "$JOBS"

# ---- 5. Build native Linux (and optional Windows MinGW) --------------------------------------------------------------
log "Building native Linux binary (build/native/xc3_boot)"
"$PROJECT/build.sh" native --jobs "$JOBS"

if [ "$BUILD_MINGW" -eq 1 ]; then
    log "Cross-building Windows binary (build/mingw/xc3_boot.exe)"
    "$PROJECT/build.sh" mingw --jobs "$JOBS"
fi

# ---- 6. Prepare shader cache -----------------------------------------------------------------------------------------
if [ "$SKIP_SHADERS" -eq 0 ] && [ -z "$EXEFS_DIR" ]; then
    log "Preparing Vulkan shader pipeline cache"
    "$PROJECT/run.sh" native --prepare-shaders || warn "Shader prepare exited non-zero (the game will compile shaders on demand)."
fi

# ---- 7. Optional Tauri 2 GUI launcher --------------------------------------------------------------------------------
LAUNCHER_BIN="$PROJECT/build/xc3-launcher"
if [ "$BUILD_LAUNCHER" -eq 1 ] && [ "$NO_LAUNCHER" -eq 0 ]; then
    log "Building Tauri 2 GUI launcher (launcher/)"
    command -v cargo >/dev/null 2>&1 || die "--launcher requires Rust (cargo)"
    command -v npm >/dev/null 2>&1 || die "--launcher requires Node.js (npm)"
    (cd "$PROJECT/launcher" && npm install && npm run tauri build -- --no-bundle)
    cp -f "$PROJECT/launcher/src-tauri/target/release/xc3-launcher" "$LAUNCHER_BIN"
    chmod 755 "$LAUNCHER_BIN"
    printf 'Launcher built: %s\n' "$LAUNCHER_BIN"
fi

# ---- 8. Optional Linux desktop shortcut ------------------------------------------------------------------------------
if [ "$INSTALL_DESKTOP" -eq 1 ]; then
    log "Installing Linux desktop entry"
    APP_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
    mkdir -p "$APP_DIR"
    EXEC_CMD="$PROJECT/run.sh native"
    [ -x "$LAUNCHER_BIN" ] && EXEC_CMD="$LAUNCHER_BIN"
    cat > "$APP_DIR/xc3-ns2-recomp.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Xenoblade Chronicles 3 (Switch 2 Edition)
Comment=Static recompilation of Xenoblade Chronicles 3 NS2
Exec=$EXEC_CMD
Path=$PROJECT
Icon=$PROJECT/launcher/src-tauri/icons/128x128.png
Categories=Game;RolePlaying;
Terminal=false
EOF
    printf 'Installed: %s/xc3-ns2-recomp.desktop\n' "$APP_DIR"
fi

log "Installation complete!"
printf 'Launch the game:\n  %s/run.sh native\n' "$PROJECT"
[ -x "$LAUNCHER_BIN" ] && printf 'Or launch the GUI launcher:\n  %s\n' "$LAUNCHER_BIN"
