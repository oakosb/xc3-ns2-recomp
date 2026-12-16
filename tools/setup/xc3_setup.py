#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Self-contained setup engine for Xenoblade Chronicles 3 (Nintendo Switch 2 Edition).

Invoked by xc3-launcher (or directly from CLI):
    python xc3_setup.py --repo <app_or_checkout> --install <dir> --exefs <exefs> --romfs <romfs>

Package mode steps (matching launcher/src-tauri/src/setup.rs PACKAGE_STEP_IDS):
    doctor   verify bundled python, zig, runtime libraries, and spirv_harness
    ingest   validate XC3 NS2 ExeFS (7 NSOs) and RomFS (bf3.ard + bf3.arh)
    lift     lift all 7 NSOs with nxrecomp into <install>/work/lift/
    link     compile lifted C++ with zig c++ and link <install>/xc3_boot.exe
    shaders  extract & translate shaders from bf3.ard via spirv_harness into <install>/shader_cache/
    done     write nxrt.ini and <install>/setup/install-manifest.json
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

# (module_name, guest_base, config_index) — matches lift.sh & xc3/recomp/xc3ns2/config.py
MODULES = [
    ("rtld", "0x7700000000", "3"),
    ("main", "0x7100000000", "0"),
    ("subsdk0", "0x7600000000", "2"),
    ("subsdk3", "0x76C0000000", "6"),
    ("sdk", "0x7500000000", "1"),
    ("subsdk2", "0x7680000000", "5"),
    ("subsdk1", "0x7640000000", "4"),
]

PACKAGE_STEPS = ["doctor", "ingest", "lift", "link", "shaders", "prepare", "done"]

STATE_FILE = "status.json"
LOG_FILE = "setup.log"
MANIFEST_FILE = "install-manifest.json"

RUNTIME_LIBS = [
    "libnxrt_game_xc3ns2.a",
    "libnxrt_game_xc3ns2_core.a",
    "libnxrt_game_xc3ns2_data.a",
    "libnxrt_gfx.a",
    "libnxrt_imgui.a",
    "libnxrt_volk.a",
    "libnxrt_tiling.a",
    "libnxrt_astc2bc7.a",
    "libnxrt_zstd.a",
    "libnxrt_dav1d.a",
    "libSDL3.a",
    "libnxrt.a",
    "libnxrt_os.a",
]
BOOT_OBJS = (
    ["xc3_boot.obj", "sdk_opus.obj", "sdk_audio.obj"]
    if os.name == "nt"
    else ["xc3_boot.o", "sdk_opus.o", "sdk_audio.o"]
)

# The media codecs, built for Windows with llvm-mingw and shipped inside the package.
#
# libvpx decodes the VP9 cutscenes and libvorbis (over libogg) their audio. The runtime only compiles the codec
# paths in when it is built with NXRT_LIBVPX_ROOT / NXRT_VORBIS_ROOT pointing at them, so the shipped libnxrt.a
# must be built with those, and these archives then supply the symbols at link time.
#
# They are deliberately not taken from vcpkg: x64-windows-static is an MSVC triple and those archives do not link
# with the llvm-mingw the runtime uses, which is why no Windows package ever had VP9. Built from source with the
# same clang, decode-only, with nasm assembly. ~2.7 MB total.
CODEC_LIBS = ["libvpx.a", "libvorbis.a", "libogg.a"]

# The Windows import libraries.
#
# The runtime's `#pragma comment(lib, "uuid.lib")` / "mfuuid.lib" / "xaudio2.lib" are recorded in libnxrt.a as
# .drectve records, so lld-link opens libuuid.a / libmfuuid.a / libxaudio2.a by name no matter what this command
# line says. The zig that this package bundles (0.14.0) ships NONE of those three - it has xaudio2_9 but no
# xaudio2, and no uuid or mfuuid at all - which made the link die on a real Windows machine with
# "lld-link: error: could not open 'libmfuuid.a'". The three names are supplied by SHIM_LIBS below.
WIN_SYS_LIBS = [
    "-lkernel32", "-luser32", "-lgdi32", "-lwinmm", "-limm32", "-lole32", "-loleaut32",
    "-lversion", "-ladvapi32", "-lsetupapi", "-lshell32", "-ldinput8",
    "-lpsapi", "-ldbghelp", "-lbcrypt", "-lshlwapi", "-lxaudio2_9", "-lavrt",
    "-lwindowscodecs", "-lhid", "-ldxgi", "-lmfplat", "-lmfreadwrite",
    "-lcrypt32", "-lwintrust", "-lws2_32",
]

# Import libraries that the runtime's #pragma comments require but zig does not ship, built once per install into
# <install>/work/mingw-lib and put on the link line with -L. Each entry is (archive name, how to make it):
#   ("gcd", source) - compile that mingw libsrc .c and archive the object; it holds the GUID definitions.
#   ("def", .def)   - turn a mingw .def into an import library with zig dlltool; it satisfies an alias.
# xaudio2 only needs aliasing: the runtime uses the XAudio2 2.9 entry points and zig ships xaudio2_9.
SHIM_LIBS = [
    ("libuuid.a", "gcd", "uuid.c"),
    ("libmfuuid.a", "gcd", "mfuuid.c"),
    ("libxaudio2.a", "def", "xaudio2_9.def"),
]


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def redact_home(text: str) -> str:
    home = os.path.expanduser("~")
    return text.replace(home, "%USERPROFILE%") if home and home in text else text


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_zig(repo: Path) -> Path | None:
    is_win = os.name == "nt"
    exe = "zig.exe" if is_win else "zig"
    for cand in [
        repo / "tools" / "zig" / exe,
        repo / "tools" / "build" / "zig" / exe,
    ]:
        if cand.is_file():
            return cand
    found = shutil.which(exe)
    return Path(found) if found else None


def build_shim_libs(zig: Path, dest: Path) -> list[Path]:
    """Make the import libraries libnxrt.a's #pragma comments name but zig does not ship.

    Returns the directories to hand the linker as -L, so that `libuuid.a` and friends resolve. Failures are not
    fatal here: the link that follows names the missing library, which is the more useful message than anything
    this could say about a missing .c file in a zig layout it did not expect.
    """
    mingw = zig.parent / "lib" / "libc" / "mingw"
    libsrc = mingw / "libsrc"
    made: list[Path] = []
    dest.mkdir(parents=True, exist_ok=True)
    for archive, how, source in SHIM_LIBS:
        target = dest / archive
        if target.is_file():
            made.append(target)
            continue
        if how == "gcd":
            src = libsrc / source
            if not src.is_file():
                continue
            obj = dest / (src.stem + ".obj")
            if subprocess.run([str(zig), "c++", "-c", "-o", str(obj), str(src)],
                              capture_output=True, text=True).returncode != 0:
                continue
            if subprocess.run([str(zig), "ar", "rcs", str(target), str(obj)],
                              capture_output=True, text=True).returncode == 0:
                made.append(target)
        else:
            src = mingw / "lib-common" / source
            if not src.is_file():
                continue
            if subprocess.run([str(zig), "dlltool", "-d", str(src), "-l", str(target), "-k"],
                              capture_output=True, text=True).returncode == 0:
                made.append(target)
    return [dest] if made else []


def shader_archives(romfs: Path) -> list[Path]:
    """The archives whose embedded shaders go into the cache, base game first.

    XC3 splits them: bf3.ard holds the base game's, and each add-on title has its own bf3_dlc0N.ard under
    <romfs>/dlcNN/. Only the ones that exist are returned, so a dump without add-ons still works.
    """
    found = []
    base = romfs / "bf3.ard"
    if base.is_file():
        found.append(base)
    for dlc in sorted(romfs.glob("dlc[0-9]*")):
        for ard in sorted(dlc.glob("bf3_dlc*.ard")):
            found.append(ard)
    return found or [romfs / "bf3.ard"]


def find_harness(repo: Path) -> Path | None:
    is_win = os.name == "nt"
    exe = "spirv_harness.exe" if is_win else "spirv_harness"
    for cand in [
        repo / "tools" / "spirv_harness" / exe,
        repo / "tools" / "shaders" / exe,
    ]:
        if cand.is_file():
            return cand
    return None


def find_shader_cache_tool(repo: Path) -> Path | None:
    for cand in [
        repo / "tools" / "shader-cache" / "build_cache.py",
        repo / "tools" / "shader" / "cache" / "build_cache.py",
    ]:
        if cand.is_file():
            return cand
    return None


def find_sites_dir(repo: Path) -> Path:
    for cand in [repo / "xc3" / "sites", repo / "sites"]:
        if cand.is_dir():
            return cand
    return repo / "xc3" / "sites"


def find_runtime_dir(repo: Path) -> Path:
    return repo / "runtime"


def clear_high_entropy_va(exe: Path) -> None:
    """Clear IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA in a PE32+ image's header.

    The runtime needs /HIGHENTROPYVA:NO (build.sh, cmake/mingw_compat.cmake): with it set, lld lets host
    allocations land above 2^39 and the guest ranges at 0x71_0000_0000 stop being free, so src/ipc/hipc.cpp
    rejects every descriptor with "A/B/W address above 39 bits".

    The checkout build links with clang++, which takes -Wl,--disable-high-entropy-va. This one links with zig,
    and zig's PE linker accepts every other flag on that line but rejects this one ("unsupported linker arg:
    --disable-high-entropy-va", measured with 0.14.0 for both -target x86_64-windows-gnu and native), so the
    link cannot carry it. The flag only clears one bit in the optional header, so clear it here instead.
    """
    with open(exe, "r+b") as f:
        head = f.read(0x40)
        if len(head) < 0x40 or head[:2] != b"MZ":
            raise RuntimeError("%s is not a PE image" % exe.name)
        pe = struct.unpack_from("<I", head, 0x3C)[0]
        f.seek(pe)
        sig = f.read(4)
        if sig != b"PE\0\0":
            raise RuntimeError("%s has no PE signature" % exe.name)
        opt_off = pe + 4 + 20       # PE signature, then the 20-byte COFF header
        f.seek(opt_off)
        magic = struct.unpack("<H", f.read(2))[0]
        if magic != 0x20B:      # only PE32+ carries the bit; a 32-bit image has no HighEntropyVA
            return
        # DllCharacteristics is at optional-header offset 70 for both PE32 and PE32+
        f.seek(opt_off + 70)
        chars = struct.unpack("<H", f.read(2))[0]
        if chars & 0x20:
            f.seek(opt_off + 70)
            f.write(struct.pack("<H", chars & ~0x20))


def compute_package_fingerprint(repo: Path, mcpu: str) -> str:
    h = hashlib.sha256()
    h.update(f"xc3-ns2-v1|{mcpu}\n".encode())
    rt = find_runtime_dir(repo)
    pkg_manifest = rt / "manifest.json"
    if pkg_manifest.is_file():
        h.update(pkg_manifest.read_bytes())
    else:
        for name in BOOT_OBJS + RUNTIME_LIBS:
            p = rt / name
            if p.is_file():
                st = p.stat()
                h.update(f"{name}:{st.st_size}:{int(st.st_mtime)}\n".encode())
    sites = find_sites_dir(repo)
    if sites.is_dir():
        for f in sorted(sites.glob("sites-*.txt")):
            h.update(f.name.encode())
            h.update(f.read_bytes())
    return h.hexdigest()[:16]


def check_manifest(repo: Path, install: Path, mcpu: str, seed_legacy: bool) -> dict:
    exe = install / ("xc3_boot.exe" if os.name == "nt" else "xc3_boot")
    if not exe.is_file():
        return {"ok": False, "upgrade_needed": False, "stale_steps": ["link"], "reason": "xc3_boot is not built yet"}
    fp = compute_package_fingerprint(repo, mcpu)
    mpath = install / "setup" / MANIFEST_FILE
    if not mpath.is_file():
        if seed_legacy:
            mpath.parent.mkdir(parents=True, exist_ok=True)
            mpath.write_text(json.dumps({"fingerprint": fp, "mcpu": mcpu}, indent=1), encoding="utf-8")
            return {"ok": True, "upgrade_needed": False, "stale_steps": [], "reason": ""}
        return {"ok": False, "upgrade_needed": True, "stale_steps": ["link"], "reason": "install manifest missing"}
    try:
        saved = json.loads(mpath.read_text(encoding="utf-8"))
    except Exception:
        return {"ok": False, "upgrade_needed": True, "stale_steps": ["link"], "reason": "install manifest unreadable"}
    if saved.get("fingerprint") != fp:
        return {
            "ok": False,
            "upgrade_needed": True,
            "stale_steps": ["link"],
            "reason": "package runtime or hook sites were updated — press Finish upgrade to relink xc3_boot",
        }
    return {"ok": True, "upgrade_needed": False, "stale_steps": [], "reason": ""}


class Runner:
    def __init__(self, install: Path, dry: bool):
        self.install = install
        self.state_dir = install / "setup"
        self.dry = dry
        self.log_path = self.state_dir / LOG_FILE
        self.status_path = self.state_dir / STATE_FILE
        self.status = {
            "state": "idle",
            "step": "",
            "note": "",
            "started_at": utc_now(),
            "steps": [],
        }
        self.done_steps = 0
        self.total_steps = len(PACKAGE_STEPS)
        if not dry:
            self.state_dir.mkdir(parents=True, exist_ok=True)

    def log(self, line: str) -> None:
        stamp = datetime.now().strftime("%H:%M:%S")
        text = f"[{stamp}] {redact_home(line)}"
        print(text, flush=True)
        if not self.dry:
            with self.log_path.open("a", encoding="utf-8") as f:
                f.write(text + "\n")

    def write_status(self, **kw) -> None:
        self.status.update(kw)
        self.status["updated_at"] = utc_now()
        if not self.dry:
            tmp = self.status_path.with_suffix(".tmp")
            tmp.write_text(json.dumps(self.status, indent=1), encoding="utf-8")
            # The launcher reads status.json to draw the progress list, and it reads it while a step is running.
            # On Windows a reader holds the file open against deletion, so os.replace fails with WinError 5
            # ("access is denied") if the read lands between our write and the swap. It is a pure timing race, and
            # it once failed the whole run at "ready to play" after every step had already succeeded. Retry briefly
            # instead of dying: the status file is cosmetic, and losing the run over it is not worth it.
            for attempt in range(40):
                try:
                    os.replace(tmp, self.status_path)
                    return
                except PermissionError:
                    time.sleep(0.05)
            # Still locked after ~2 s: leave the file alone rather than fail the run.
            try:
                tmp.unlink()
            except OSError:
                pass

    def announce(self) -> None:
        print(f"@progress setup {self.done_steps} {self.total_steps}", flush=True)

    def _set_step(self, name: str, state: str, note: str = "") -> None:
        steps = [s for s in self.status["steps"] if s.get("name") != name]
        steps.append({"name": name, "state": state, "note": note})
        self.status["steps"] = steps

    def run_step(self, name: str, fn) -> None:
        print(f"@step {name}", flush=True)
        self.log(f"STEP: {name}")
        self._set_step(name, "running")
        self.write_status(state="running", step=name, note="")
        t0 = time.monotonic()
        try:
            note = fn() or ""
        except Exception as e:
            dt = time.monotonic() - t0
            self.log(f"STEP: {name} FAILED {dt:.1f}s {e}")
            self._set_step(name, "failed", str(e))
            self.write_status(state="failed", step=name, note=str(e))
            self.log(f"stopped at {name}")
            raise
        dt = time.monotonic() - t0
        self.done_steps += 1
        self.log(f"STEP: {name} done {dt:.1f}s {note}".rstrip())
        self._set_step(name, "done", note)
        self.write_status(state="running", step=name, note=note)
        self.announce()


def update_ini(ini_path: Path, updates: dict[str, dict[str, str]]) -> None:
    """Minimal section-preserving INI updater so user settings in nxrt.ini are kept."""
    lines = ini_path.read_text(encoding="utf-8").splitlines() if ini_path.is_file() else []
    applied = {sec: set() for sec in updates}
    out = []
    cur_sec = None
    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            if cur_sec in updates:
                for k, v in updates[cur_sec].items():
                    if k not in applied[cur_sec]:
                        out.append(f"{k} = {v}")
                        applied[cur_sec].add(k)
            cur_sec = s[1:-1].strip()
            out.append(line)
            continue
        if cur_sec in updates and "=" in s and not s.startswith(("#", ";")):
            k = s.split("=", 1)[0].strip()
            if k in updates[cur_sec]:
                out.append(f"{k} = {updates[cur_sec][k]}")
                applied[cur_sec].add(k)
                continue
        out.append(line)
    if cur_sec in updates:
        for k, v in updates[cur_sec].items():
            if k not in applied[cur_sec]:
                out.append(f"{k} = {v}")
                applied[cur_sec].add(k)
    for sec, kvs in updates.items():
        missing = [(k, v) for k, v in kvs.items() if k not in applied[sec]]
        if missing:
            if out and out[-1].strip():
                out.append("")
            out.append(f"[{sec}]")
            for k, v in missing:
                out.append(f"{k} = {v}")
    ini_path.write_text("\n".join(out) + "\n", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description="XC3 NS2 self-contained setup engine")
    ap.add_argument("--repo", required=True, help="package payload root (<install>/app) or repo checkout")
    ap.add_argument("--install", required=True, help="install / run directory")
    ap.add_argument("--exefs", default="", help="Switch 2 ExeFS directory (main, sdk, subsdk0..3, rtld)")
    ap.add_argument("--romfs", default="", help="Switch 2 RomFS directory containing bf3.ard and bf3.arh")
    ap.add_argument("--dlc", default="", help="optional DLC directory (also read from XC3_AOC_DIR / XC2_AOC_DIR)")
    ap.add_argument("--cpu", default="x86_64+cx16+fma", help="zig -mcpu target (default: x86_64+cx16+fma)")
    ap.add_argument("--jobs", type=int, default=0, help="parallel compile/lift workers (0 = auto)")
    ap.add_argument("--skip", default="", help="comma-separated step names to skip")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--check-manifest", action="store_true")
    ap.add_argument("--seed-legacy", action="store_true")
    args = ap.parse_args()

    repo = Path(args.repo).resolve()
    install = Path(args.install).resolve()
    mcpu = args.cpu.strip() or "x86_64+cx16+fma"

    if args.check_manifest:
        print(json.dumps(check_manifest(repo, install, mcpu, args.seed_legacy)), flush=True)
        return 0

    exefs = Path(args.exefs).resolve() if args.exefs else None
    romfs = Path(args.romfs).resolve() if args.romfs else None
    dlc_raw = args.dlc or os.environ.get("XC3_AOC_DIR") or os.environ.get("XC2_AOC_DIR") or ""
    dlc = Path(dlc_raw).resolve() if dlc_raw else None
    jobs = args.jobs if args.jobs > 0 else max(1, os.cpu_count() or 4)
    skip = {s.strip() for s in args.skip.split(",") if s.strip()}

    r = Runner(install, args.dry_run)
    r.log(f"repo    {repo}")
    r.log(f"install {install}")
    r.log(f"exefs   {exefs}")
    r.log(f"romfs   {romfs}")
    r.log(f"jobs    {jobs}  mcpu={mcpu}")

    zig = find_zig(repo)
    rt_dir = find_runtime_dir(repo)
    sites_dir = find_sites_dir(repo)
    harness = find_harness(repo)
    shader_tool = find_shader_cache_tool(repo)

    # ---- 1. doctor ----------------------------------------------------------------------------------------------
    def step_doctor():
        for mod in ("capstone", "lz4.block", "zstandard", "nxrecomp"):
            try:
                __import__(mod)
            except ImportError as e:
                raise RuntimeError(f"missing Python dependency '{mod}': {e}")
        if not zig or not zig.is_file():
            raise RuntimeError(f"zig compiler not found under {repo / 'tools' / 'zig'} or on PATH")
        missing_rt = [n for n in BOOT_OBJS + RUNTIME_LIBS if not (rt_dir / n).is_file()]
        if missing_rt:
            raise RuntimeError(f"prebuilt runtime incomplete in {rt_dir}; missing: {', '.join(missing_rt[:5])}")
        inc_ctx = rt_dir / "include" / "nxrecomp" / "ctx.h"
        if not inc_ctx.is_file():
            raise RuntimeError(f"missing lifter header {inc_ctx}")
        r.log(f"  python  {sys.executable}")
        r.log(f"  zig     {zig} ({mcpu})")
        r.log(f"  runtime {rt_dir} ({len(RUNTIME_LIBS)} libs + {len(BOOT_OBJS)} objs)")
        if harness:
            r.log(f"  harness {harness}")
        return "all bundled tools present"

    # ---- 2. ingest ----------------------------------------------------------------------------------------------
    def step_ingest():
        if not exefs or not exefs.is_dir():
            raise RuntimeError(f"ExeFS folder not found: {exefs}")
        missing_mods = [m for m, _, _ in MODULES if not (exefs / m).is_file()]
        if missing_mods:
            raise RuntimeError(f"ExeFS at {exefs} is missing NSO module(s): {', '.join(missing_mods)}")
        if not romfs or not romfs.is_dir():
            raise RuntimeError(f"RomFS folder not found: {romfs}")
        if not (romfs / "bf3.ard").is_file() or not (romfs / "bf3.arh").is_file():
            if (romfs / "bf2.ard").is_file():
                raise RuntimeError(f"RomFS at {romfs} contains bf2.ard (Xenoblade 2), not Xenoblade Chronicles 3 (bf3.ard)")
            raise RuntimeError(
                f"RomFS at {romfs} has no bf3.ard / bf3.arh (select the Switch 2 dump folder containing 010074F013263009/romfs)"
            )
        return "XC3 NS2 ExeFS (7 NSOs) + bf3.ard/bf3.arh verified"

    # ---- 3. lift ------------------------------------------------------------------------------------------------
    lift_root = install / "work" / "lift"

    def step_lift():
        lift_root.mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        # Ensure nxrecomp finds xc3/recomp/xc3ns2/config.py (packaged under <repo>/xc3/recomp or site-packages/games)
        extra_py = [str(repo / "xc3" / "recomp"), str(repo / "third_party" / "nxrecomp")]
        existing = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = os.pathsep.join(extra_py + ([existing] if existing else []))

        lifted = 0
        skipped = 0
        for idx_i, (mod, base, cfg_idx) in enumerate(MODULES, 1):
            nso = exefs / mod
            sites = sites_dir / f"sites-{mod}.txt"
            out_dir = lift_root / mod
            stamp = out_dir / ".lift.sha256"
            want = sha256_file(nso) + "|" + (sha256_file(sites) if sites.is_file() else "none")
            if stamp.is_file() and stamp.read_text(encoding="utf-8").strip() == want and any(out_dir.glob("*.cpp")):
                r.log(f"  lift {mod}: up to date")
                skipped += 1
                continue
            out_dir.mkdir(parents=True, exist_ok=True)
            cmd = [
                sys.executable, "-m", "nxrecomp", "lift",
                str(nso), str(out_dir),
                "--game", "xc3ns2",
                "--name", mod,
                "--base", base,
                "--index", cfg_idx,
                "--jobs", str(jobs),
            ]
            if sites.is_file():
                cmd += ["--sites", str(sites)]
            r.log(f"  lift [{idx_i}/{len(MODULES)}] {mod} (base {base})...")
            if not args.dry_run:
                res = subprocess.run(cmd, env=env, capture_output=True, text=True)
                if res.returncode != 0:
                    tail = "\n".join((res.stdout + "\n" + res.stderr).splitlines()[-20:])
                    raise RuntimeError(f"nxrecomp lift failed for {mod} (rc={res.returncode}):\n{tail}")
                stamp.write_text(want, encoding="utf-8")
            lifted += 1
        return f"lifted {lifted}, cached {skipped}"

    # ---- 4. link (compile lifted C++ + link xc3_boot.exe) -------------------------------------------------------
    obj_root = install / "work" / "obj"
    exe_out = install / ("xc3_boot.exe" if os.name == "nt" else "xc3_boot")

    def step_link():
        obj_root.mkdir(parents=True, exist_ok=True)
        inc_dir = rt_dir / "include"
        target_flags = ["-target", "x86_64-windows-gnu"] if os.name == "nt" else ["-target", "x86_64-linux-gnu.2.35"]
        obj_ext = ".obj" if os.name == "nt" else ".o"
        compile_flags = [
            str(zig), "c++", *target_flags,
            "-std=c++20", "-O2", "-w", "-fno-strict-aliasing",
            f"-mcpu={mcpu}",
            f"-I{inc_dir}",
        ]

        lifted_libs: list[Path] = []
        total_tus = sum(len(list((lift_root / m).glob("*.cpp"))) for m, _, _ in MODULES)
        done_tus = 0

        for mod, _, _ in MODULES:
            mod_src = lift_root / mod
            mod_obj = obj_root / mod
            mod_obj.mkdir(parents=True, exist_ok=True)
            cpps = sorted(mod_src.glob("*.cpp"))
            if not cpps:
                raise RuntimeError(f"no lifted .cpp files found in {mod_src}")

            to_build: list[tuple[Path, Path]] = []
            objs: list[Path] = []
            for cpp in cpps:
                obj = mod_obj / (cpp.stem + obj_ext)
                objs.append(obj)
                if not obj.is_file() or obj.stat().st_mtime < cpp.stat().st_mtime:
                    to_build.append((cpp, obj))
                else:
                    done_tus += 1

            r.log(f"  compile {mod}: {len(to_build)} to build, {len(cpps) - len(to_build)} cached ({len(cpps)} TUs)")

            if to_build and not args.dry_run:
                def compile_one(pair: tuple[Path, Path]) -> str | None:
                    cpp, obj = pair
                    res = subprocess.run(compile_flags + ["-c", str(cpp), "-o", str(obj)],
                                         capture_output=True, text=True)
                    if res.returncode != 0:
                        return f"{cpp.name}: {res.stderr.strip()[:400]}"
                    return None

                errors = []
                with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                    for err in pool.map(compile_one, to_build):
                        done_tus += 1
                        if err:
                            errors.append(err)
                        if done_tus % 25 == 0 or done_tus == total_tus:
                            print(f"@progress link {done_tus} {total_tus}", flush=True)
                if errors:
                    raise RuntimeError(f"{mod}: {len(errors)} TU(s) failed; first: {errors[0]}")

            lib_path = mod_obj / f"lib{mod}.a"
            if not args.dry_run and (to_build or not lib_path.is_file()):
                if lib_path.is_file():
                    lib_path.unlink()
                # Write response file so Windows command-line length limit is never hit
                rsp = mod_obj / "objs.rsp"
                rsp.write_text("\n".join(f'"{str(o).replace(os.sep, "/")}"' for o in objs) + "\n", encoding="utf-8")
                res = subprocess.run([str(zig), "ar", "rcs", str(lib_path), f"@{rsp}"],
                                     capture_output=True, text=True)
                if res.returncode != 0:
                    raise RuntimeError(f"zig ar failed for {mod}: {res.stderr.strip()}")
            lifted_libs.append(lib_path)

        r.log(f"  linking {exe_out.name}...")
        if not args.dry_run:
            boot_objs = [rt_dir / o for o in BOOT_OBJS]
            rt_libs = [rt_dir / l for l in RUNTIME_LIBS]
            codec_libs = [rt_dir / l for l in CODEC_LIBS if (rt_dir / l).is_file()]
            link_cmd = [str(zig), "c++", *target_flags] + (["-static"] if os.name == "nt" else []) + ["-o", str(exe_out)]
            link_cmd += [str(p) for p in boot_objs]
            if os.name == "nt":
                # zig's linker rejects -Wl,--disable-high-entropy-va; the bit is cleared in the header after the
                # link instead (clear_high_entropy_va), which is all that flag did.
                # libnxrt.a records #pragma comment(lib, ...) for uuid/mfuuid/xaudio2 as .drectve records, so the
                # linker opens those archives by name. Build them and put them first on the -L path.
                link_cmd += ["-Wl,--stack,67108864"]
                for d in build_shim_libs(zig, install / "work" / "mingw-lib"):
                    link_cmd += ["-L", str(d)]
            else:
                link_cmd += ["-Wl,-z,stack-size=67108864", "-Wl,--export-dynamic"]
            link_cmd += [str(p) for p in lifted_libs]
            link_cmd += [str(p) for p in rt_libs]
            # The media codecs travel with the package (see CODEC_LIBS): the runtime is compiled against them so
            # libnxrt.a carries the vpx/vorbis calls, and these archives supply those symbols at link time.
            link_cmd += [str(p) for p in codec_libs]
            if os.name == "nt":
                link_cmd += WIN_SYS_LIBS
            else:
                # SDL3 and codecs are linked statically above; volk and SDL3 dlopen Vulkan/Wayland/X11/audio at runtime.
                link_cmd += ["-lpthread", "-ldl", "-lm"]

            res = subprocess.run(link_cmd, capture_output=True, text=True)
            if res.returncode != 0:
                tail = "\n".join((res.stdout + "\n" + res.stderr).splitlines()[-25:])
                raise RuntimeError(f"link failed (rc={res.returncode}):\n{tail}")
            if os.name == "nt" and exe_out.is_file():
                clear_high_entropy_va(exe_out)
            elif os.name != "nt" and exe_out.is_file():
                os.chmod(exe_out, 0o755)
        return f"built {exe_out.name}"

    # ---- 5. shaders ---------------------------------------------------------------------------------------------
    def step_shaders():
        cache_dir = install / "shader_cache" / "spirv"
        pack_path = install / "shader_cache" / "spirv.preload.pack"
        results_tsv = cache_dir / "results.tsv"
        if results_tsv.is_file() and results_tsv.stat().st_size > 10000:
            return "shader cache already present"
        if not harness or not shader_tool:
            r.log("  shader translator not bundled; shaders will compile on demand")
            return "skipped (on-demand compilation)"
        cache_dir.mkdir(parents=True, exist_ok=True)
        pack_tool = shader_tool.parent / "pack.py"
        # Every archive that holds shaders, not just the base game's. XC3 keeps the add-on shaders in their own
        # bf3_dlc0N.ard (dlc04 alone is 2.7 GB and yields ~10,000 blocks), so indexing bf3.ard alone left the
        # cache ~6,900 shaders short: the game compiled them on demand during play instead, and a handful were
        # not extractable from any archive at all, which failed its first frames outright. Found on Windows,
        # 2026-12-08, by comparing the 21,906 shaders setup produced with the 28,785 of a full cache.
        archives = shader_archives(romfs)
        cmd = [
            sys.executable, "-u", str(shader_tool),
            "--cache", str(cache_dir),
            "--harness", str(harness),
            "--no-val",
            # The cap used to be 8, which on a 20-core machine left 12 threads idle and made this the slowest step
            # by far (436 s for 28,797 blocks). Both halves are thread-based - extract_embedded inflates in a
            # ThreadPoolExecutor and the harness translates on native workers - so they scale with cores rather
            # than forking per block, and the whole pipeline stays within a normal desktop's memory.
            "--jobs", str(max(2, jobs - 1)),
        ]
        for ard in archives:
            cmd += ["--ard", str(ard)]
        if pack_tool.is_file():
            cmd += ["--pack-tool", str(pack_tool), "--pack", str(pack_path)]
        r.log("  translating XC3 shaders from %s..." % ", ".join(a.name for a in archives))
        if not args.dry_run:
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            assert proc.stdout is not None
            tail = []
            for line in proc.stdout:
                line = line.rstrip()
                if line:
                    tail.append(line)
                    if len(tail) > 20:
                        tail.pop(0)
                    if any(k in line.lower() for k in ("translated", "extracted", "pack", "error", "stage")):
                        r.log(f"  {line}")
            rc = proc.wait()
            if rc != 0:
                raise RuntimeError(f"shader cache build failed (rc={rc}):\n" + "\n".join(tail[-10:]))
        return "shader cache ready"

    # ---- 6. prepare ----------------------------------------------------------------------------------------------
    def step_prewarm():
        """Precompile the paired shader programs, so the first real launch does not have to.

        A graphics pipeline is built the first time a draw needs its exact combination of shaders and baked state,
        and that costs milliseconds on the render thread - the stutter in a first session. prepare_shaders() compiles
        the parts of every paired program up front from programs.bin (the list of shader pairings the archives
        declared), on worker threads, and writes prepare.state to record that this GPU and driver were done.

        This is deliberately NOT a timed run of the game. Recording pipeline keys by playing would be a race against
        whatever the player actually does, the key file is bound to one GPU and driver version so it is worthless
        anywhere else, and it cannot be shipped without also shipping an artifact derived from the game. Preparing
        from programs.bin asks nothing of the game: the pairings come from the player's own archives and the SPIR-V
        from the shader cache this install just built.

        xc3_boot only auto-prepares on a windowed launch ([nvn] auto_prepare), which would put the whole cost in the
        player's face the first time they press Play instead of here, under a progress bar. --prepare-shaders runs
        the same path headless and exits.
        """
        state = install / "shader_cache" / "prepare.state"
        programs = install / "shader_cache" / "programs.bin"
        boot = install / ("xc3_boot.exe" if os.name == "nt" else "xc3_boot")
        if not boot.is_file():
            return "skipped (no build to prepare)"
        if not programs.is_file():
            return "skipped (no programs.bin; the shader step makes it)"
        if args.dry_run:
            return "dry run"
        r.log("  preparing paired shader programs (this is the once-per-GPU cost)...")
        cmd = [str(boot), "--exefs", str(exefs), "--gfx", "headless", "--prepare-shaders",
               "--programs", str(programs), "--log", str(install / "setup" / "prepare.log")]
        proc = subprocess.run(cmd, cwd=str(install), capture_output=True, text=True)
        # prepare.state carries the GPU and driver it was made for; a stale one is rewritten by --force-prepare, but
        # a missing one just means the first launch prepares again. Neither is worth failing the install over.
        if proc.returncode != 0 or not state.is_file():
            tail = [ln for ln in (proc.stdout + "\n" + proc.stderr).splitlines() if ln.strip()][-3:]
            r.log("  shader preparation did not complete (%s)" % (tail[-1].strip() if tail else "no output"))
            return "skipped (preparation did not complete; the first launch will do it)"
        return "shader programs prepared"

    # ---- 7. done ------------------------------------------------------------------------------------------------
    def step_done():
        ini_path = install / "nxrt.ini"
        updates = {
            "fs": {
                "exefs": str(exefs).replace("\\", "/"),
                "romfs": str(romfs).replace("\\", "/"),
                "save_dir": "save",
                "mods": str(install / "mods").replace("\\", "/"),
            },
            "nvn": {
                "shader_cache": str(install / "shader_cache" / "spirv").replace("\\", "/"),
            },
        }
        if dlc and dlc.is_dir():
            updates["aoc"] = {"dir": str(dlc).replace("\\", "/")}
        if not args.dry_run:
            # Copy bundled overlay/shared fonts next to xc3_boot so CJK & UI symbols render on any Linux/Windows host.
            bundled_fonts = repo / "fonts"
            if bundled_fonts.is_dir():
                dst_fonts = install / "fonts"
                dst_fonts.mkdir(parents=True, exist_ok=True)
                for font in bundled_fonts.iterdir():
                    if font.is_file() and not (dst_fonts / font.name).is_file():
                        shutil.copy2(font, dst_fonts / font.name)
            update_ini(ini_path, updates)
            fp = compute_package_fingerprint(repo, mcpu)
            (install / "setup" / MANIFEST_FILE).write_text(
                json.dumps({"fingerprint": fp, "mcpu": mcpu, "built_at": utc_now()}, indent=1),
                encoding="utf-8",
            )
        return "ready to play"

    step_fns = {
        "doctor": step_doctor,
        "ingest": step_ingest,
        "lift": step_lift,
        "link": step_link,
        "shaders": step_shaders,
        "prepare": step_prewarm,
        "done": step_done,
    }

    try:
        for name in PACKAGE_STEPS:
            if name in skip:
                r.done_steps += 1
                r.announce()
                continue
            r.run_step(name, step_fns[name])
    except Exception:
        return 1

    r.write_status(state="done", step="done", note="ready to play")
    r.log("Setup finished.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
