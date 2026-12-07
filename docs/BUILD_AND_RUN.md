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

`third_party/nxrecomp/` is git-ignored; all five patches it requires over upstream `e7a5a54`
(including XC3's register PAC/AUT handling, `extra_function_ranges` for SDK JPEG SIMD callbacks,
and the `xc3ns2` game profile) are tracked in `tools/lifter/patches/0001..0005`.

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
  and symlinks the shared SPIR-V shader cache at `build/shader_cache/` (~17,585 `.spv` files plus
  `spirv.preload.pack`; SPIR-V is API-agnostic across Linux and Windows).
* Save data defaults to `~/.local/share/Xenoblade3NS2RecompPC/save` on Linux.

## 4. Scripted test runs

`dev/run.sh` wraps `./run.sh native` with the runtime's test-script harness (`[test] frame_source = tick`,
since XC3 has no `sites-main.txt` frame hook yet):

```bash
dev/run.sh dev/scripts/menu1.nxs menu1          # title -> main menu
dev/run.sh dev/scripts/prologue2.nxs prologue2  # title -> New Game -> skip opening -> prologue gameplay
```

Outputs (trace, screenshots, `result.json`) are written under `dev/out/<name>/`.

## Verified on the development machine (Arch Linux, Intel Iris Xe, Mesa 26.3)

* **Linux native**: boots through title, menus, and opening cutscene into prologue gameplay (~37.6 fps in
  prologue at 1080p; 60 fps on title).
* **Linux CTest (`./build.sh tests`)**: **142 of 145** groups pass (78/78 core `nxrt_tests`, 64/67
  `nxrt_gfx_tests`). The 3 failing groups (`gfx_nvn_scene_clear`, `gfx_nvn_scene_state`,
  `gfx_nvn_scene_texture`) use a 64×48 headless capture rig that does not present on this Intel driver;
  the game's own screenshots work.
* **Windows (`llvm-mingw`)**: compiles, links, and boots under Wine.
