# Xenoblade Chronicles 3 (Switch 2 Edition) — Static Recompilation

Ahead-of-time (static) recompilation of **Xenoblade Chronicles 3 – Nintendo Switch 2 Edition** (`v3.0.0`, Title ID `010074F013262000`, Program ID `040074F013262001`) to x86-64 + Vulkan, forked from [weile10000/xc2-ns2-recomp](https://github.com/weile10000/xc2-ns2-recomp).

Both **native Linux (ELF)** and **Windows x86-64 (PE, via llvm-mingw)** build from the same cross-platform runtime tree (`nxrt::os`) with no Windows compatibility shim.

> **No game data is stored in this repository.** The lifted C++ (`build/lift/`), compiled objects (`build/obj*`), translated SPIR-V shader cache (`build/shader_cache/`), and extracted dump (`../xc3_sw2_extracted/`) are generated locally from the user's own copy of the game.

## Current Status

* **Linux native (`build/native/xc3_boot`)**: playable through title screen, FMV cutscenes (A/V synced), prologue (including Chain Attacks), open-world gameplay (**Everblight Plain** / **Millick Meadows**), save/load, and **Future Redeemed** DLC launch.
* **Windows cross-build (`build/mingw/xc3_boot.exe`)**: compiles and links cleanly with `llvm-mingw`, maps all seven modules, and boots under Wine.
* **Android ARM64 (PowerVR, experimental)**: boots through title, NEW GAME, the 4K VP9 opening movie and the opening in-engine cutscene with full-colour 3D; see [android/README.md](android/README.md). Needs a PowerVR-aware lift, a full SPIR-V cache and the exposure shader patch there. **Handheld mode** (`NXRT_AM_OPERATION_MODE=handheld`, the 1080p panel) now renders with the game's own dynamic resolution — the console's handheld path — and holds ~9 fps in the opening and ~19-23 fps in the field in this mode; docked is still pinned to the `performance` 960x540 scene (~6-7.5 fps opening/movie, ~17-25 fps menus).
* **Graphics & Upscaling**:
  * Full Vulkan NVN2 replay including GS stream-out (`VS -> GS -> XFB`) particles, 6-target pipelines, `earlyz_fs = auto`, and `mirror_capture` + `present_ahead`.
  * Built-in **TAAU** (with box-normalized clip rejection & MV-edge ghosting suppression), **FSR 3**, and **DLSS** (NVIDIA).
  * **Shader cache (`build/shader_cache/`)**: **28,785** validated SPIR-V shaders packed into `spirv.preload.pack` (covering `bf3.ard`, `HCPS`/`SLCT`, Firehawk `BlShaderArchive`, `dlc01`–`dlc04` / *Future Redeemed*, and `SURED` auto-exposure compute shaders), plus `--prepare-shaders` / `[nvn] auto_prepare`.
* **PC Port Features**:
  * **Ultrawide / 16:10 (21:9, 32:9, 16:10)**: automatic post-swapchain window aspect detection (`[xc3] ultrawide = auto|off`, or explicit `NXRT_AM_RESOLUTION=2560x1080`), `ScnObjCam` aspect patching, 16:9-centered 2D HUD, and edge-to-edge present crop.
  * **Unlocked FPS (>60 fps / variable timestep)**: real wall-clock `dt` hook (`[xc3] unlocked_fps = 1`) with automatic 30/60 Hz pacing during fixed-step cutscenes.
  * **Live Button Prompts**: hot-swappable **Switch / Xbox / PlayStation / Auto** face-button icons from **F1 → Controls → Controller / Prompts** (zero external assets; lossless BC7 block swap for Xbox + self-contained BC7 Mode 6 SDF glyphs for PlayStation).
  * **Mouse Camera Look & Keyboard/Mouse**: right-stick mouse camera capture + rebindable controls via the F1 overlay (`controls.ini`).
  * **Mods & Atmosphère DMNT Cheats**: `[fs] mods` RomFS overlays and DMNT cheat support wired in the runtime.
  * **Hybrid CPU Scheduling**: defaults `NXRT_SCHED_RENDER_PLACE=apart` to keep `nvn-render` on P-cores (plus yielding spinlock HLE and native `std::memmove` fast path).

### Remaining Unverified Areas

* Later chapters beyond Prologue / Millick Meadows, full *Future Redeemed* playthrough, and long-session endurance testing.

## Quick Start (One-Command Installer)

```bash
./install.sh --dump /path/to/xc3_sw2_extracted --launcher --desktop
```

`install.sh` checks prerequisites, downloads the pinned `e7a5a54` nxrecomp tree and applies `0001..0005` (`third_party/nxrecomp`), validates your Switch 2 Edition dump, lifts all 7 NSO modules, builds `build/native/xc3_boot`, prepares the Vulkan shader cache, and optionally builds the **Tauri 2 GUI launcher** (`build/xc3-launcher`) + Linux desktop entry.

## Android (experimental)

The ARM64 / PowerVR port lives in `android/`. Build with `./lift.sh --android`, `./android/build_deps.sh`,
`./build.sh android` and `./android/build_apk.sh`; device data, the required exposure shader patch and the PowerVR
workarounds are documented in **[android/README.md](android/README.md)**.

## Manual Commands

```bash
./lift.sh                    # lift all 7 NSO modules from ../xc3_sw2_extracted into build/lift/
./build.sh native            # build runtime + lifted code + build/native/xc3_boot
./build.sh native --skip-lift  # rebuild runtime & relink xc3_boot using existing build/obj-native/
./build.sh mingw --skip-lift   # cross-build build/mingw/xc3_boot.exe (llvm-mingw)
./build.sh tests             # build and run the runtime's CTest suite
./run.sh native              # launch the native Linux build
./run.sh mingw               # launch the Windows build under Wine
./build/xc3-launcher         # launch the Tauri 2 GUI launcher (built with --launcher)
dev/run.sh dev/scripts/prologue2.nxs prologue2  # scripted headless/windowed test run
```

See [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md) for prerequisites, `nxrecomp` setup, and configuration details, and [FINDINGS.md](FINDINGS.md) for the XC3 Switch 2 Edition technical reference.

## Repository Layout

| Path | Role |
|---|---|
| `lift.sh`, `build.sh`, `run.sh` | Top-level lift, cross-platform build, and launch drivers for XC3. |
| `xc3/` | XC3 boot harness (`src/xc3_boot.cpp`), live prompt patcher (`src/xc3_prompts.h`), lifter profile (`recomp/xc3ns2/config.py`), and verified hook sites (`sites/sites-{main,rtld,sdk}.txt`). |
| `third_party/fefw-recomp/runtime/` | Cross-platform `nxrt` OS/HLE + NVN→Vulkan runtime (`src/os/{win,posix}/`), and the XC3 game module (`games/xc3ns2/`). |
| `tools/lifter/patches/` | Patches (`0001..0005`) applied on top of the pinned `e7a5a54` `nxrecomp` tree (`third_party/nxrecomp/`, git-ignored; `install.sh` downloads it). |
| `dev/` | Scripted run helper (`dev/run.sh`), `.nxs` input/screenshot scripts (`dev/scripts/`), and local throughput helpers (`bench.sh`, `ab.sh`, `profile.sh`, `band.py`; not part of the build). Output goes to `dev/out/` (git-ignored). |
| `docs/` | [BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md), [PLATFORM_LAYER.md](docs/PLATFORM_LAYER.md), and [INVARIANTS.md](docs/INVARIANTS.md). |
| `FINDINGS.md` | Verified XC3 technical reference: dump layout, 7-module table, build IDs, symbols, hook sites, and runtime notes. |
| `build/` | Local build outputs and caches (git-ignored): `native/`, `mingw/`, `lift/`, `obj-native/`, `obj/`, `deps-src/`, `shader_cache/`, `run-native/`, `run-mingw/`. |

## License

See [LICENSE](LICENSE) (GPL-3.0-or-later) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
