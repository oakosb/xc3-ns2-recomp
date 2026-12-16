#!/usr/bin/env bash
# Package the SDLActivity APK:
#   build/android/xc3-ns2.apk   (lib/arm64-v8a/libSDL3.so + libmain.so, classes.dex, no Gradle needed)
# Prerequisites: ./build.sh android (libmain.so) and android/build_deps.sh (SDL3 Java glue). The APK is assembled with
# javac + d8 + aapt2 + zipalign + apksigner from the Android SDK, and signed with the standard ~/.android/debug.keystore
# (or $XC3_ANDROID_KEYSTORE). Native libraries are stored uncompressed and the APK is aligned with -P 16 for 16 KB pages.
set -euo pipefail

ANDROID_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
# shellcheck source=env.sh
source "$ANDROID_DIR/env.sh"

OUT_DIR="$BUILD/android"
WORK="$OUT_DIR/apk"
OUT="$OUT_DIR/xc3-ns2.apk"
MIN_API=30

log() { printf '\n=== %s ===\n' "$*"; }
die() { printf 'android/build_apk.sh: %s\n' "$*" >&2; exit 1; }

[ -f "$OUT_DIR/libmain.so" ] || die "missing $OUT_DIR/libmain.so (run ./build.sh android first)"
if [ ! -f "$ANDROID_DEPS/java/org/libsdl/app/SDLActivity.java" ]; then
    bash "$ANDROID_DIR/build_deps.sh" >/dev/null || die "SDL3 Java glue missing (run android/build_deps.sh)"
fi
command -v javac >/dev/null || die "missing javac (a JDK 11+ is needed)"
command -v python3 >/dev/null || die "missing python3"

# highest installed build-tools that has the four tools, and an android.jar whose API is >= minSdk.
BT=""
for d in $(ls -d "$ANDROID_SDK"/build-tools/* 2>/dev/null | sort -V -r); do
    if [ -x "$d/aapt2" ] && [ -x "$d/d8" ] && [ -x "$d/zipalign" ] && [ -x "$d/apksigner" ]; then BT="$d"; break; fi
done
[ -n "$BT" ] || die "no Android SDK build-tools with aapt2/d8/zipalign/apksigner under $ANDROID_SDK/build-tools"
ANDROID_JAR=""
for j in $(ls -d "$ANDROID_SDK"/platforms/android-*/android.jar 2>/dev/null | sort -V -r); do ANDROID_JAR="$j"; break; done
[ -n "$ANDROID_JAR" ] || die "no platforms/android-*/android.jar under $ANDROID_SDK"
JAVA_SRC=("$ANDROID_DEPS/java/org/libsdl/app"/*.java "$ANDROID_DIR/app/src/main/java/org/nxrt/xc3ns2/Xc3Activity.java")
MANIFEST="$ANDROID_DIR/app/src/main/AndroidManifest.xml"
for f in "${JAVA_SRC[@]}" "$MANIFEST"; do [ -f "$f" ] || die "missing $f"; done

rm -rf "$WORK"
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/lib/arm64-v8a" "$WORK/gen"

log "javac (SDL3 Java 3.4.18 glue + Xc3Activity)"
javac --release 11 -encoding UTF-8 -nowarn -classpath "$ANDROID_JAR" -d "$WORK/classes" "${JAVA_SRC[@]}" \
    || die "javac failed"

log "d8"
mapfile -t CLASS_FILES < <(find "$WORK/classes" -name '*.class' | sort)
"$BT/d8" --release --lib "$ANDROID_JAR" --min-api "$MIN_API" --output "$WORK/dex" "${CLASS_FILES[@]}" || die "d8 failed"
[ -f "$WORK/dex/classes.dex" ] || die "d8 produced no classes.dex"

log "aapt2 link"
"$BT/aapt2" link -o "$WORK/base.apk" -I "$ANDROID_JAR" --manifest "$MANIFEST" --java "$WORK/gen" \
    --min-sdk-version "$MIN_API" --target-sdk-version 36 --auto-add-overlay || die "aapt2 link failed"

log "strip debug info and assemble APK"
# Keep .symtab (function names) but drop DWARF: smaller push/install, same backtrace symbolisation by offset.
"$NDK_STRIP" --strip-debug -o "$WORK/lib/arm64-v8a/libmain.so" "$OUT_DIR/libmain.so"
"$NDK_STRIP" --strip-debug -o "$WORK/lib/arm64-v8a/libSDL3.so" "$ANDROID_SYSROOT/lib/libSDL3.so"
python3 - "$WORK/base.apk" "$WORK/unsigned.apk" "$WORK/dex/classes.dex" "$WORK/lib/arm64-v8a/libmain.so" "$WORK/lib/arm64-v8a/libSDL3.so" <<'PY'
import sys, zipfile
base, out, dex, main, sdl = sys.argv[1:6]
with zipfile.ZipFile(base) as zin, zipfile.ZipFile(out, 'w') as zout:
    for zi in zin.infolist():
        data = zin.read(zi.filename)
        zout.writestr(zi, data)
    # classes.dex may be compressed; native libraries must be stored uncompressed for extractNativeLibs=false and
    # zipalign -P 16 (and SDLActivity's APK-embedded loader).
    for path, arc, compress in ((dex, 'classes.dex', zipfile.ZIP_DEFLATED),
                                (main, 'lib/arm64-v8a/libmain.so', zipfile.ZIP_STORED),
                                (sdl, 'lib/arm64-v8a/libSDL3.so', zipfile.ZIP_STORED)):
        zi = zipfile.ZipInfo(arc, date_time=(2026, 1, 1, 0, 0, 0))
        zi.compress_type = compress
        zi.external_attr = 0o644 << 16
        with open(path, 'rb') as f:
            zout.writestr(zi, f.read())
PY

log "zipalign"
"$BT/zipalign" -P 16 -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk" || die "zipalign failed"

log "apksigner"
KEYSTORE="${XC3_ANDROID_KEYSTORE:-$HOME/.android/debug.keystore}"
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkeypair -v -keystore "$KEYSTORE" -storepass android -keypass android -alias androiddebugkey \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1 \
        || die "cannot create debug keystore at $KEYSTORE"
fi
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-key-alias androiddebugkey --ks-pass pass:android --key-pass pass:android \
    --v1-signing-enabled false --v2-signing-enabled true --v3-signing-enabled true --min-sdk-version "$MIN_API" \
    --out "$OUT" "$WORK/aligned.apk" || die "apksigner sign failed"
"$BT/apksigner" verify --verbose --min-sdk-version "$MIN_API" "$OUT" > "$WORK/verify.txt" 2>&1 || {
    cat "$WORK/verify.txt" >&2; die "apksigner verify failed"; }

log "APK"
ls -lh "$OUT" "$WORK/lib/arm64-v8a/"*.so
grep -E 'Verifies|v2 scheme|v3 scheme|Minimum SDK' "$WORK/verify.txt" || true
printf 'built %s\n' "$OUT"
