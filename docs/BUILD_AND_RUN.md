# Building and running XC3 (Switch 2 Edition)

One source tree, two targets. The runtime has no Windows compatibility shim: every host OS call goes
through `nxrt::os` (`third_party/fefw-recomp/runtime/include/nxrt/os.h`) with Win32 (`src/os/win/`)
and POSIX (`src/os/posix/`) backends. See [PLATFORM_LAYER.md](PLATFORM_LAYER.md) for the design.

## 1. Lift the game modules

The lifted C++ (`build/lift/`) is generated locally by `nxrecomp` from your extracted Switch 2 dump
(default: `../xc3_sw2_extracted`, override with `XC3_DUMP_DIR` or `XC3_EXEFS_DIR`):

```bash
./lift.sh                    # lift all 7 NSO modules (rtld, main, subsdk0..3, sdk)
./lift.sh sdk main           # re-lift only specific modules
```

`third_party/nxrecomp/` is git-ignored. **Do not `git clone` the recompiler.** Its upstream repository
rewrote its history on 2026-11-16, so the commit this build needs (`e7a5a54`) is no longer fetchable (the
old URL either 404s or prompts for GitHub credentials). The same tree is published as a tarball by the
sibling xc2 project, and that is what `install.sh` and CI bootstrap from:

```bash
curl -fsSL --retry 3 -o /tmp/nxrecomp.tar.gz \
  https://github.com/weile10000/xc2-ns2-recomp/releases/download/v0.1.0/nxrecomp-e7a5a54-xc2.tar.gz
# 4.6 MB, sha256 6b140959ada4d74b1843783736569db03ab307d8b84fb376da9c77cdc0729419
mkdir -p third_party/nxrecomp
tar -xzf /tmp/nxrecomp.tar.gz -C third_party/nxrecomp --strip-components=1
```

Then apply the six patches in `tools/lifter/patches/` (the tarball already carries the shared xc2-side
ones, so `patch -p1 --forward` is used and already-applied hunks are skipped): XC3's register PAC/AUT
handling, `extra_function_ranges` for SDK JPEG SIMD callbacks, the `xc3ns2` game profile, and
`0006-adr-x30-branch-call` (`adr x30, #8; b helper` lifted as a call that returns to the next instruction —
that is how hand-written code caves in exefs patches call their helpers, and lifted as a jump the helper's
`ret` leaves the cave early; taken from MorpheusCode117/xc3-ns2-recomp, GPL-3.0-or-later, their PR #18.
Compiled code has no such pair, so vanilla lifts are byte-identical, which `tools/tests/test_lift_adr_x30_call.py`
checks). The
authoritative `xc3ns2` profile is `xc3/recomp/xc3ns2/config.py` in this repository and is copied over the
patched copy. `install.sh` does all of this in step 2, verifies the tarball's checksum, and cleans up
`patch` backups.

## 2. Build

```bash
./build.sh native            # Linux ELF:   build/native/xc3_boot
./build.sh mingw             # Windows PE:  build/mingw/xc3_boot.exe   (llvm-mingw cross build)
./build.sh tests             # build and run the runtime's CTest suite (native flavour)
```

Useful options (can be placed anywhere in the argument list):

* `--skip-lift`: reuse already-compiled lifted libraries in `build/obj-native/` (Linux) or `build/obj/` (mingw)
* `--runtime-only`: build `nxrt_os`, `nxrt`, `nxrt_gfx`, and `nxrt_game_xc3ns2_*` without linking `xc3_boot`
* `--rebuild`: wipe `build/<flavour>/` before reconfiguring (keeps `build/lift/`, `build/obj*`, and caches)
* `--config-only`: run CMake configure and exit
* `--jobs N`: override parallelism (default: `nproc`)

Offline dependency sources (`vulkan_headers`, `volk`, `vma`, `imgui`, `zstd`, and `sdl3` for mingw) are read
from `build/deps-src/` (override with `NXRT_DEPS_CACHE=<dir>`). Linux builds link the system SDL3, Vulkan,
libvpx, libvorbis, and libogg libraries.

## 3. Run

```bash
./run.sh native                                 # Linux native window, 1080p
./run.sh native --gfx headless --max-seconds 60 # headless run
./run.sh mingw                                  # Windows PE build under Wine
```

* `XC3_DUMP_DIR` selects the extracted dump (default: `../xc3_sw2_extracted`).
* The runtime working directory is `build/run-<flavour>/` (logs, `controls.ini`, `pipeline_keys.bin`).
* `run.sh` links the dump's add-on content (`010074F013263001..4` and `010074F013263009`) into `dlc/`
  and symlinks the shared SPIR-V shader cache at `build/shader_cache/` (28,785 `.spv` files plus
  `spirv.preload.pack` and `programs.bin`; SPIR-V is API-agnostic across Linux and Windows).
* Save data defaults to `~/.local/share/Xenoblade3NS2RecompPC/save` on Linux.

## 4. Scripted test runs

`dev/run.sh` wraps `./run.sh native` with the runtime's test-script harness. It defaults `[test] frame_source`
to `tick` because that needs no hook in the lifted code; set `NXRT_TEST_FRAME_SOURCE=hook` to use the real
per-frame hook instead. `xc3/sites/sites-main.txt` does wire that hook (`main+0x148d400`), and
`games/xc3ns2/xc3ns2_core.cpp` registers `GameProbes::install_hooks` for it, so `hook` is the source that
follows the game's own frame boundary; `tick` is the conservative default that works even on a lift made
before those sites existed.

```bash
dev/run.sh dev/scripts/menu1.nxs menu1          # title -> main menu
dev/run.sh dev/scripts/prologue2.nxs prologue2  # title -> New Game -> skip opening -> prologue gameplay
NXRT_TEST_FRAME_SOURCE=hook dev/run.sh dev/scripts/menu1.nxs menu1-hook   # same, on the frame hook
```

Outputs (trace, screenshots, `result.json`) are written under `dev/out/<name>/`. `dev/` also carries the
throughput helpers used for the numbers in [PLATFORM_LAYER.md](PLATFORM_LAYER.md) and `FINDINGS.md`
(`bench.sh`, `ab.sh`, `profile.sh`, `band.py`, `scripts/bench-cutscene.nxs`); they are untracked convenience
scripts, not part of the build.

## Verified on the development machine (Arch Linux, Intel Iris Xe, Mesa 26.3)

* **Linux native**: boots through title, menus, and opening cutscene into prologue gameplay (~37.6 fps in
  prologue at 1080p; 60 fps on title).
* **Linux CTest (`./build.sh tests`)**: **141 of 145** groups pass (77/78 core `nxrt_tests`, 64/67
  `nxrt_gfx_tests`). The failures:
  * `gfx_nvn_scene_clear`, `gfx_nvn_scene_state`, `gfx_nvn_scene_texture` use a 64×48 headless capture rig
    that does not present on this Intel driver; the game's own screenshots work.
  * `memguard` fails 2 of its 7 cases (`footprint_tracks_private_commit`, `on_exceed_called_exactly_once`):
    both take two `memguard_footprint()` reads closer together than the 2 s `/proc/self/smaps_rollup` cache
    window added in `ac4b345`, so the second read returns the first number. A direct probe reading
    `smaps_rollup` itself sees the 4 MiB land immediately, so this is a test that needs a fresh sample, not a
    footprint bug. `NXRT_SMAPS_ROLLUP_MS=1` makes the group 6/7 (the `f1 >= f0 + 3 MiB` case still fails, so
    it wants a cache flush rather than a shorter window). The guard itself reads on a 250 ms tick against a
    16 GB limit, well inside a 2 s staleness budget.
* **Windows (`llvm-mingw`)**: compiles, links, and boots under Wine.
