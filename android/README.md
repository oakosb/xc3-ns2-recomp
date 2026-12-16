# Android / ARM64 port (PowerVR bring-up)

This directory carries an experimental Android port of the XC3 NS2 runtime. It was brought up on a Pixel 10 Pro
(`blazer`, Android 17 / API 37, arm64-v8a, **PowerVR D-Series DXT-48-1536 MC1**, Vulkan 1.4). Desktop builds are
untouched: the Android target has its own lift (`build/lift-android/`), its own object tree (`build/obj-android/`)
and an SDL3 Android app shell.

**Status (2026-12-16):** the app boots through title, NEW GAME, difficulty, the **4K VP9 opening movie**, and the opening
in-engine cutscene/gameplay **with full-colour 3D** (title sky / statue / clouds included). After the first performance
pass the title menus run about 17-25 fps and the opening/movie about 6.2-7.5 fps (baseline was 13-14 / 4.4-4.8 fps; see
[Performance](#performance-2026-12-16)). Treat this as a bring-up build, not a finished port.

Captures of the title screen, the opening movie and the opening in-engine cutscene were taken during bring-up. They are
game imagery and are kept out of the repository (on the developer machine under `docs/internal/android-screenshots/`,
which is ignored); take your own with `adb exec-out screencap -p > shot.png`.

## Build

Prerequisites: Linux host, Android NDK r27c, Android SDK build-tools/platforms, adb. `android/env.sh` discovers the
NDK (`ANDROID_NDK_HOME` or `~/.config/nx2android/toolchains/android-ndk-r27c`) and the SDK (`ANDROID_HOME` or
`~/Android/Sdk`).

```bash
# 1. Lift all seven modules with the Android-safe bases (main 0x4000000000, sdk 0x4400000000, ...).
#    This also translates the hook-site list in xc3/sites/ to the Android bases and writes
#    build/lift-android/sites/sites-*.txt. Without that translation the Android lift has NO
#    entry/inline hooks: no play frame hook (so no controller input) and no VAMM-init hook.
XC3_DUMP_DIR=/path/to/xc3_sw2_extracted ./lift.sh --android

# 2. Build SDL3 for Android (shared lib + Java glue) into build/android-deps/sysroot and build/android-deps/java.
./android/build_deps.sh

# 2b. Build libvpx (VP9/VP8) + libvorbis/libogg for arm64 into the same sysroot (downloads the sources into build/deps-src).
./android/build_media.sh

# 3. Build runtime + lifted objects + libmain.so (what SDLActivity loads) and the xc3_boot PIE test executable.
./build.sh android            # add --skip-lift after the first time; --jobs N
# ./android/build.sh --runtime-only / --skip-lift also work; ./build.sh android forwards to it.

# 4. Build the debuggable APK.
./android/build_apk.sh         # -> build/android/xc3-ns2.apk (package org.nxrt.xc3ns2, minSdk 30, targetSdk 36)
```

`android/build_apk.sh` uses `~/.android/debug.keystore`, `aapt2`, `d8`, `zipalign -P 16` (16 KiB page alignment) and
`apksigner` (v3). `extractNativeLibs=true`, `sensorLandscape`. The APK is about 185 MB and contains only the engine
(`libmain.so` ~309 MB uncompressed + SDL3), never game data.

The native lift (`build/lift/`) and desktop caches are not modified by `./lift.sh --android`.

## Device data

The app reads everything from its external files directory (no shell-owned symlinks are followed by the app, so AOC is
kept as app-owned symlinks in internal storage created by `Xc3Activity`):

```
/sdcard/Android/data/org.nxrt.xc3ns2/files/xc3/
    dump/                 extracted game dump, expected to contain
                          00_update_040074F013262001/program/1/{exefs,romfs}   (the app uses the romfs/ of the upgrade)
    shader_cache/
        spirv/            ALL 28k .spv files + results.tsv (NOT just spirv.preload.pack!)
        spirv.preload.pack (optional; ignored while NXRT_NVN_SHADER_PACK=0)
    run/                  logs, watchdog dump, press_a debug file
```

Copy the dump and the full `build/shader_cache/spirv` directory into those paths. The full SPIR-V set matters: the
preload pack only carries the boot/title shaders. When a shader is absent the runtime logs
`no translated shader for block ...; program not linked` and skips the draw (`draw without a vertex shader skipped`),
which showed up as a black world after NEW GAME. The portable way to get the full set onto FUSE storage (28k tiny
files) is:

```bash
tar -C build/shader_cache/spirv -cf /tmp/spirv.tar .
adb push /tmp/spirv.tar /data/local/tmp/spirv.tar
adb shell 'cd /sdcard/Android/data/org.nxrt.xc3ns2/files/xc3/shader_cache/spirv && tar -xf /data/local/tmp/spirv.tar'
```

Then apply the shader patch (see below). Internal files (`files/run/save`, `files/run/dlc`, `pipeline_cache.bin`) live
under `/data/user/0/org.nxrt.xc3ns2/files/run/`; `run-as org.nxrt.xc3ns2` can read them on a debuggable build.

### Required shader patch (exposure NaN)

PowerVR makes the game's auto-exposure fragment shader `53676352b864aaed` store **NaN** into its second 1x1 R16F output
(`t159`, the exposure texture) even though the translated SPIR-V contains an `OpIsNan` guard. The scene composite
`00c06f6077aeb1be` samples that texture as `exposure = t159.x` and divides by it; `scene * NaN` poisons the 3D LUT and
the whole 3D layer becomes transparent/black while the 2D HUD/title logo still draws. On desktop NVIDIA the guard / float
path works, so this is a PowerVR-only workaround. `docs/powervr/` of the PowerNative project (a separate PowerVR port)
documents the same "dark frame from the eye adaptation" NaN family and was the lead that pointed to the exposure chain.

**No shader bytes are shipped in this repository or in the APK.** `android/apply_shader_patches.sh` takes the user's
own locally-generated `build/shader_cache/spirv/53676352b864aaed.spv`, disassembles it with `spirv-dis --raw-id`,
changes exactly one instruction (`OpStore` of the second 1x1 R16F output — the exposure value — to the float constant
`1.0` that the shader already contains for its alpha/w channel), reassembles it with `spirv-as`, and pushes **only that
patched module** into the app's device cache. The script itself contains no game shader data, and the original
`build/shader_cache/` is left untouched because the desktop build shares it. The composite shader `00c06f6077aeb1be`
is NOT patched (it was only inspected/diagnosed; it reads this exposure value and divides by it).

```bash
./android/apply_shader_patches.sh [adb-serial]    # needs spirv-dis / spirv-as (SPIRV-Tools) on the host
# or: ./android/apply_shader_patches.sh --out /tmp/patched.spv   # only generate the patched module
```

`Xc3Activity` sets `NXRT_NVN_SHADER_PACK=0` by default so the runtime reads the individual `.spv` files and sees the
patch. If you override `NXRT_NVN_SHADER_PACK` back to a pack, rebuild/patch the pack too, or the old shader is used.

### App defaults (`Xc3Activity`)

| env | value | why |
| --- | --- | --- |
| `XC3_WORKDIR` | external `.../xc3/run` | writable log / dump / debug files |
| `NXRT_FS_ROMFS` | external `.../dump/.../romfs` | upgrade RomFS |
| `NXRT_FS_SAVE_DIR` | internal `files/run/save` | first-run save dir |
| `NXRT_AOC_DIR` | internal `files/run/dlc` | symlinks to DLC stored externally |
| `NXRT_NVN_SHADER_CACHE` | external `.../shader_cache/spirv` | full SPIR-V cache |
| `NXRT_NVN_PIPELINE_CACHE` | internal `files/run/pipeline_cache.bin` | Vulkan pipeline cache |
| `NXRT_NVN_SHADER_PACK` | `0` | read patched `.spv` files, not the prebuilt pack |
| `NXRT_NVN_MIRROR_CAPTURE` | `1` | copy-only pool fallback (no `VK_EXT_external_memory_host` on PowerVR) |
| `NXRT_NVN_POOL_MIRROR_MB` | `6144` | mirror budget (all game pools fit) |
| `NXRT_NVN_POOL_IMPORT_GRANULE_MB` | `256` | XC3 title/gameplay binds ranges > 32/44 MiB; with the default granule they escaped the mirror and every large draw got the dummy buffer (the original "nothing renders, only text") |
| `NXRT_NVN_MIRROR_BIND_MAX_MB` | `1024` | bind cap matching the larger granule |
| `NXRT_MEMORY_VAMM_WRITE_WATCH` | `0` | UFFD write-watch is unavailable in the app sandbox; mirror_capture tracks alias windows through its own page protection |
| `NXRT_NVN_PRESENT_AHEAD` | `0` | copy-only mirrors need the game to wait for the replay |
| `NXRT_NVN_TRANSFORM_FEEDBACK` | `0` | PowerVR driver crashes in `vkCmdEndRenderingKHR` after a stream-out draw (see below); particles/stream-out effects are skipped |
| `NXRT_NVN_AUTO_PREPARE` | `0` | use the uploaded shader cache |
| `NXRT_SCHED_RENDER_PLACE` | `off` | Android scheduler handles placement |
| `NXRT_UPSCALE_RENDER_QUALITY` | `performance` | 3D scene 960x540 (50% of 1080p; XC3's DLSS network rejects less than 0.5x). Was `native` (1920x1080). |
| `NXRT_AM_RESOLUTION` | `1920x1080` | output/reconstruction/UI target size; 1080p is the lowest output height XC3 survives on this phone (720p dies in the title→new-game transition). Was auto 2416x1080. |

Intent extras for bring-up: `--es env "K=V,K=V"` (overrides the defaults above), `--es args "--gfx headless --max-seconds 20"`,
`--es base /data/local/tmp/xc3`.

## What had to change / be worked around

* **Android lift bases + hook sites.** Bionic/ART/Scudo reserve the desktop bases, so `lift.sh --android` lifts at
  0x4000000000/0x4400000000/... (`nxrt/memory.h`). `xc3/sites/sites-{main,sdk,rtld}.txt` list absolute desktop
  addresses; `lift.sh --android` now translates them into `build/lift-android/sites/`. Missing this meant the play
  frame hook never fired (no gamepad/keyboard input), and the SDK VAMM-init/scene-size entry hooks were absent.
* **Controller input.** `PlaySource`/`PlaySource::poll` path only runs from the frame hook; once the translated hook
  sites were lifted the 8BitDo pad arrived (`play: pad 2: sdl buttons 0x1 ...`). `press_a` in `XC3_WORKDIR` is a debug
  helper that holds guest A for 8 frames (used to drive menus in automated tests).
* **Mirror-capture copy-only fallback.** PowerVR exposes no `VK_EXT_external_memory_host` / `VK_EXT_map_memory_placed`.
  `nvn_gpu_pool.cpp` now imports pools logically, serves every bind from device-local mirror copies, and leaves the
  real chunks unimported; `mirror_capture` CPU write tracking feeds the copies. `write_watch` allows alias-window
  regions with `VAMM_WRITE_WATCH=0`. `NXRT_NVN_POOL_IMPORT_GRANULE_MB=256` / `MIRROR_BIND_MAX_MB=1024` keep the large
  XC3 binds inside one mirror chunk (with the defaults they escaped to the unimportable pool → dummy buffer).
* **BCn textures.** PowerVR D-Series does not sample BC1/3/6H/7. `nvn_texdata.cpp` now software-decodes BC1–BC5/BC7 to
  RGBA8 and BC6H to RGBA16F (`bcdec.h`, MIT/Unlicense) when `!caps.bc`; `create_texture_gpu` creates the fallback image
  and `promoted_view_format` maps BC views onto it. BC6H is required for the sky/ambient HDR maps (the first title
  attempt logged `BPTC_UFLOAT: no software decoder`); with it the title artwork appeared.
* **Transform feedback.** PowerVR's driver faults at `IMG_vkCmdEndRendering2KHR+40` after a stream-out pass even with
  all shaders cached. XFB is off by default (`NXRT_NVN_TRANSFORM_FEEDBACK=0`); this removes stream-out particle
  effects. The crash persisted with and without counter buffers, so it is not a counter bug.
* **Exposure NaN / black 3D.** See the shader patch above.
* **Movie decoding on Android (VP9).** `android/build_media.sh` cross-builds libvpx 1.17.0 (VP9/VP8, high-bitdepth) plus
  libvorbis 1.3.7 / libogg 1.3.6 for arm64 into `build/android-deps/sysroot`. `cmake/media_deps.cmake` has an Android
  branch that uses those explicit static archives (the NDK toolchain's find_library had picked the host `/lib/libvpx.so`);
  `android/build.sh` links `libvpx.a libvorbis.a libogg.a` after `libnxrt`. With `NXRT_HAVE_LIBVPX=1` and
  `NXRT_HAVE_VORBIS=1` the XC3 opening `mv01005100.webm` opens: `VP9 decoder 1 created (3840x2160 max) on libvpx 1.17.0`
  and `first picture 3840x2160 (VP9, 4 threads)` (~25 ms after the first packet). `video_codec.cpp` needed one
  libvpx-only guard around `d.av1` (dav1d is off on Android). `dav1d`/the Switch 2 movie library (`movie_vdec.cpp`) is
  still not built, and `xc3ns2_data.cpp` keeps `movie_fail_at_open = true` as the fallback for decoder-less builds.
* **MapPhysicalMemory leak at movie start (svcBreak 0xD401).** Starting the movie maps a 37 MiB range via the game's
  VAMM; it failed at granule `0x2381090000` with `MapPhysicalMemory: ... is not host-free` — the first 4 KiB was free
  but the other 60 KiB was still a `rw-s /memfd:nxrt_ww` mapping from an earlier 64 KiB MapPhysicalMemory granule whose
  first page had been unmapped. `UnmapPhysicalMemory` is page-granular, so `vm_decommit` turned the base of that
  granule into a free `g_segs` record (alloc_base 0); when the remaining pages were later unmapped and `g_phys` reached
  zero, `os::vm_release(g)` looked up the free record, found no reservation and `munmap`ped only 4 KiB, leaking the other
  60 KiB. Fixed in `os_memory.cpp` `vm_release`: if the segment at the address is a free record, look up the enclosing
  reservation in `g_reservations` and release the whole range. `granule_free` also accepts a granule split into
  several free records when every page is free.
* **Swapchain/rotation.** The Android surface reports `ROTATE_90`; `vk_renderer.cpp` uses an IDENTITY preTransform
  (compositor rotates) and ignores `VK_SUBOPTIMAL_KHR` (with IDENTITY PowerVR returns SUBOPTIMAL every frame; the old
  code recreated the swapchain each frame). Screenshot output is upright.
* **OS/Android plumbing.** `os_fault.cpp` aarch64 ESR parsing + unblocking SIGUSR1/SIGUSR2 per thread (Android app
  threads start with them blocked; the runtime's suspend/fault machinery needs them); `os_named.cpp` temp dirs under
  app temp; `os_process.cpp` executable path via `dladdr`, logcat forwarding, message box via log; `watchdog.cpp` and
  `dump_threads` use `XC3_WORKDIR`; `log.cpp` warnings/errors go to logcat; watchdog dump file is
  `run/xc3_boot_freeze.txt`.
* **64 MiB boot-thread stack.** `xc3_boot.cpp` runs the whole boot on a 64 MiB pthread (SDLActivity's Java thread
  stack is too small). On Android `xc3_boot.cpp` defines `xc3_main_body`; `libmain.so` exports `SDL_main`, the PIE
  target has a normal `main`, desktop still has its own `main`.
* **Lift hook-sites are Android-only.** `lift.sh` only translates sites for `--android`; desktop lift is unchanged.

## Performance (2026-12-16)

`Xc3Activity` now defaults to `NXRT_UPSCALE_RENDER_QUALITY=performance` (3D scene 960x540) and `NXRT_AM_RESOLUTION=1920x1080`
(output/UI targets 1080p), from the first iteration on frame rate. Measured on the Pixel 10 Pro (2410x1080 window) from the
`nvn.gprof` / `hitch` log lines at the title menu and the opening scene, same states:

| config | title | opening / movie | opening frame breakdown |
| --- | --- | --- | --- |
| original defaults: `native`, auto output 2416x1359 | ~13-14 fps | **4.4-4.8 fps** | frame 210-226 ms; present 184-197, replay 180-194, rec 39-50 ms; 14k cmds/frame |
| + `render_quality=performance` (output 2416x1359) | 19-20 fps | **5.6 fps** | frame 173-180 ms; present 138-143, replay 136-141, rec 47-55 ms |
| + `AM_RESOLUTION=1920x1080` (adopted defaults) | **17-25 fps** | **6.2-7.5 fps** | best run frame 133-135 ms, present 101-109, replay 97-107, rec 35-46 ms; a later run (possibly warmer) was 158-162 ms, present 114-121, replay 106-119, rec 55-60 ms; 14k cmds/frame |

What changed:

* **Lower internal size.** `[am] resolution` 1920x1080 lowers the 3D scene to 960x540 with `performance` and the UI /
  reconstruction targets from 2416x1359 to 1920x1080. The log line is `xc3ns2: fixed primary scene 960x540 (performance),
  output 1920x1080`. Title menus went from ~13 to ~19-25 fps and the opening from ~4.5 to ~6.2-7.5 fps (about 1.4-1.7x; measurements vary with device thermal state).
* **Batched write-watch re-arming.** XC3's prologue writes ~3220 4 KiB pages per frame; `mirror_capture_begin` re-armed
  each page with its own `mprotect`, costing 20-40 ms per frame on the render thread (`write-watch arming`). It now sorts
  the pages and arms contiguous runs with one `mprotect` (falling back per page only where a page cannot be armed):
  `write-watch arming` is now ~1-3 ms per frame. The frame rate stayed at ~6-7.5 fps because the removed render-thread
  time was offset by `write-fault handler` (15-45 ms/frame) and the render replay (~97-119 ms) becoming the critical path.
* **Tried and not adopted.** `NXRT_NVN_PRESENT_AHEAD=1` (with the existing mirror cap) raised the title to ~25 fps but the
  opening was 6.6-7.1 fps (guest and render replay slow each other down) — left at 0. Keeping rewritten capture pages
  writable/copy-every-frame ("hot" pages) only caught ~70-500 pages (the written set changes every frame), faults fell
  from ~3220 to ~2700 per frame and the opening was 6.9-7.2 fps — reverted.
* **Resolution floor.** `NXRT_AM_RESOLUTION=1600x720` (title 23.7 fps, replay 11 ms) and `1280x720` both kill the app
  during the title→new-game transition (`am_proc_died`, no tombstone); 1920x1080 is the lowest safe output height tested.

Remaining bottleneck (next target): the copy-only GPU pools on PowerVR need page-protection write watching.
`write_faults` is still ~3220 per frame, its SIGSEGV handler 15-45 ms/frame (the `write-watch queries failed` counter is
0; `pagemap` is readable but its soft-dirty bit stays 0 in this Android kernel and UFFD `PAGEMAP_SCAN` ioctl is denied,
so `vamm_write_watch` cannot use the kernel tracker). The render replay of ~14k commands/frame is ~97-107 ms, and the
guest records ~35-46 ms. See `nvn.gprof`, `hitch: per frame ... write-fault handler / write-watch arming`, and
`nvn.pool: mirror_capture time, last 10 s ... at replay start` for the breakdown.

## Handheld mode (2026-12-16)

`NXRT_AM_OPERATION_MODE=handheld` is the console's 1080p handheld mode, not the Switch 1 720p one: the panel, the
`nn::vi` display size and XC3's own target sizes are 1080p (`[am] resolution` and `nn::vi::GetDefaultDisplayResolution`
answer 1920x1080 for a Switch 2 title; `[vi] buffer_max_resolution` stays 1). The app picks the render mode from the
launch intent:

* **docked** (no mode extra): `render_quality=performance`, scene 960x540, output 1920x1080 — the defaults above.
* **handheld**: `render_quality=console`, i.e. the game's own dynamic resolution with the output still at 1080p. The
  console's handheld mode renders ~468p internally and reconstructs to the 1080p panel, and letting the guest size its
  own targets is what reproduces that.

Measured on the Pixel 10 Pro, same build, launched with
`adb shell am start -n org.nxrt.xc3ns2/.Xc3Activity --es env "NXRT_AM_OPERATION_MODE=handheld"`:

| state | docked (pinned 960x540) | handheld (game dynamic resolution) |
| --- | --- | --- |
| title menu | ~19-25 fps | ~50-60 fps |
| opening movie / cutscene | 6.2-7.5 fps | ~9 fps |
| in-game field | not retested after the fix | ~19-23 fps |
| memory footprint at 30 s | ~2.0 GB | ~1.7-2.0 GB |
| process survival | ok | ok (3+ min) |

Two bugs made handheld render nothing but black before this:

* **Pinning the scene in handheld is not safe.** With `render_quality=performance` in handheld the guest rebuilds its
  targets forever (rebuild stage 1-2-3-1-4 every frame in `NXRT_XC3_RES_TRACE=1`), the footprint grows to **8.9 GB in
  30 s** and Android kills the process (no tombstone, `am_proc_died`); the same run on desktop reaches 7.9 GB. The app
  therefore defaults handheld to `console`, and a hand-set fixed quality in handheld is a known-bad combination.
* **A scaled display target has to be filled as a whole.** Handheld XC3 creates its window textures at 3840x2160 and
  draws them scaled to a 1920x1080 image, and its reconstruction network writes 1920x1080 into that image. The runtime
  used to unscale such a display target when a shader bound it as a storage image (4096x2160 again, the network's
  1920x1080 result in the top-left quarter - black), and it produced the temporal result at `region x scale` = 960x540
  for the same reason. `nvn_replay.cpp` now keeps display textures at their scaled size for storage use and lets the
  game's 0794 upscale compute be bypassed into a scaled display target, and `api_dlss_replay.cpp` takes the output
  extent from the texture's image (capped to the network's output) instead of `region x scale`.

`render_quality=console` in **docked** mode is unaffected: it renders the game's own dynamic resolution at whatever
output `[am] resolution` names (1920x1080 by default), which is the mode the 2026-12-08 fix made work.

## Bring-up debugging

* Log: `/sdcard/Android/data/org.nxrt.xc3ns2/files/xc3/run/xc3_boot.log`; also logcat (`adb logcat | grep nxrt`).
* Thread dump: `adb shell touch /sdcard/Android/data/org.nxrt.xc3ns2/files/xc3/run/dump_threads`.
* Input test: `adb shell touch .../run/press_a` (guest A for 8 frames). For the real pad, check `play: pad ...` lines
  with `--es env "NXRT_PLAY_INPUT_LOG=1"`.
* `NXRT_NVN_TRACE_SEC=N` traces the first frame presented N seconds after the first draw and, on Android, dumps every
  colour/depth target to `run/trace/trace_t<id>_<format>.png` with min/max/mean/nonzero stats. That is how the
  exposure NaN (`t159`: `min 1e+30 max -1e+30`) and the black composite target (`t44`) were found; `trace_dump_tex`
  dumps prepared CPU texture data. All trace options are in `nvn_replay.cpp` (grep `config_get_...`).
* `NXRT_NVN_PASS_LOG=1` logs passes; `NXRT_FS_TRACE_FILES=1` logs file opens.

## Known limitations / next steps

* **Performance** is still the main open problem, though the first pass (see [Performance](#performance-2026-12-16)) cut the
  opening from ~210-230 ms/frame (~4.5 fps) to ~135-162 ms/frame (~6.2-7.5 fps) and lifted the title to ~17-25 fps. The opening
  and 4K movie still replay ~14k commands/frame; write-watch still faults ~3220 pages/frame (15-45 ms/frame in the
  handler), and the render replay is ~97-107 ms. The CG frames advance and are readable, but playback is very choppy.
  Further gains need a cheaper way to track the copy-only pool writes (or fewer/different mirror copies) and less
  per-command replay cost; not solved here.
* Transform feedback is disabled (particles missing; enabling it crashes the PowerVR driver).
* Movie decoding is VP9/VP8 through libvpx only. AV1 (`NXRT_DAV1D=OFF`, the Switch 2 `movie_vdec.cpp` path used by
  other games) is not built for Android. The XC3 extractor reports one video track (`video/x-vnd.on2`), so the opening
  film appears to be video-only; the game's SDL audio sink runs at 48 kHz, but movie audio has not been validated.
* Audio output in general has only been lightly checked (SDL3 sink runs; no movie-audio track was seen).
* Auto exposure is bypassed by the `53676352b864aaed` patch (fixed 1.0). The opening night scene is dark; a real fix is
  to find why `t158`/`t159` produce non-finite data on PowerVR (likely stale pool texture CPU writes or the guard's
  `isnan` path on this driver), rather than forcing 1.0.
* The first frame(s) after starting a new game take several seconds of shader/pipeline builds; `pipeline_cache.bin` is
  warmed as you play. The APK is debug-signed and debuggable.
* Data setup is manual; there is no installer for the dump/shader cache yet.
