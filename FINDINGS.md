# XC3 Nintendo Switch 2 Edition — Technical Reference & Bring-Up Findings

Project root: `xc3-ns2-recomp/` on branch `main`, forked from `weile10000/xc2-ns2-recomp` @ `80620fe`.
Paths below are repository-relative (the older `repo/` prefix from the two-tree layout is gone).

## 1. Current State

Xenoblade Chronicles 3 – Nintendo Switch 2 Edition (`v3.0.0`) builds and runs **natively on Linux (x86-64 ELF)**
and as a **Windows PE (`llvm-mingw`) under Wine** from a single cross-platform runtime tree (`nxrt::os`; see
[docs/PLATFORM_LAYER.md](docs/PLATFORM_LAYER.md) and [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md)).

The earlier Windows-only strategy and `port-native/` `windows.h` shim have been replaced by the native
`nxrt::os` platform layer (`src/os/win/` and `src/os/posix/`).

* **Boot progress**: reaches title screen, menus, opening cutscene, and **prologue gameplay** natively on
  Linux (~37.6 fps at 1080p on Intel Iris Xe / Mesa 26.3). No gameplay testing beyond the prologue yet.
* **Host runtime & bridges**:
  * `xc3_boot` enters `nn::init::Start` (`sdk+0x1374a0`), which runs `nnosInitialize` and `nninitStartup`
    before invoking the host-supplied `DT_INIT` callback across `sdk`, `subsdk3..0`, `main`, then `nnMain`.
  * `nvnBootstrapLoader` routes NVN/NVN2 calls to the Vulkan replay backend.
  * Shared SDK 21.4.4 bridges (`xc3/src/sdk_audio.cpp`, `xc3/src/sdk_opus.cpp`) provide
    `nn::audio` OutputStream and software Opus decoding.
  * Host movie decoding uses `libvpx` (VP9/VP8), `dav1d` (AV1), and `libvorbis` (audio), with XC3's
    movie-clock hook (`movie_timestamp_return_offset = 0xf9d01c`, `movie_clock_ready_offset = 811` in
    `games/xc3ns2/xc3ns2_core.cpp`).
* **XC3 NVN defaults** (set in `xc3/src/xc3_boot.cpp` unless overridden):
  * `[nvn] gob_switch1 = 1` (Maxwell block-linear byte order, including 3D colour LUTs)
  * `[nvn] front_face_mode = 2` (preserves XC3 front-face winding under upper-left viewport replay)
  * `[upscale] render_quality = native` and `[am] resolution = 1920x1080` (`xc3_boot.cpp` sets both when the
    ini does not), to avoid a driver stall compiling XC3's 1080p→4K tensor shader on Intel Iris Xe. The
    resolution is only the 16:9 fallback: for a non-16:9 window `[xc3] ultrawide = auto` (the default)
    derives `[am] resolution` from the window instead. `run.sh` itself sets neither; it only forwards the
    `NXRT_*` environment overrides.

## 2. Game Dump (`xc3_sw2.nup`, 32 GB)

Plaintext `.nup` container (format 1): `0x80` superblock, TOC at `0x80` (`TOC\x01`), package rec `0x40` B,
dir rec `0x18` B, file rec `0x50` B, u32 children array, string pool. Extracted to `../xc3_sw2_extracted/`.

| pkg | kind | title id | version | contents |
|---|---|---|---|---|
| 0 | 1 (update) | `040074F013262001` | 786432 | `program/1/{exefs,control,logo,romfs}` |
| 1..4 | 2 (addon) | `010074F013263001..4` | | DLC |
| 5 | 2 (addon) | `010074F013263009` | | Main game assets (27.4 GB, 352 files: `bf3.ard`/`bf3.arh`, `sound/`, `movie/`, `dlc01..04/`) |

**Notes:**
* There is no separate base package; package 0 supplies the Switch 2 program ExeFS + update RomFS, and
  package 5 (add-on content 9) supplies the main game assets (`run.sh` mounts all add-on packages under `dlc/`).
* Package 0's ExeFS lives at `program/1/exefs` (not at package root).
* `main.npdm` (1,844 B, Switch 2 META):
  * Program ID `040074F013262001` (`ACI0` offset `0x570`), Title ID `010074F013262000` (`ACI0` offset `0x5c4`).
  * Main thread stack `0x100000` (1 MiB, `+0x1c`), `SystemResourceSize` reads `0` (`+0x10`, overridden to
    `0x1e000000` in `xc3ns2_core.cpp` so `VammManager` initializes).
  * `control.nacp` DisplayVersion `"3.0.0"`, `SupportedLanguageFlag` `0x190bd` (in `nxrt::Language` bit order:
    Japanese, French, German, Italian, Spanish, Korean, British English `en-GB`, Simplified/Traditional Chinese).
* **Python gotcha**: `tools/analysis/dis.py` shadows the Python stdlib `dis` module when invoked with
  `tools/analysis/` on `sys.path`; always invoke analysis scripts from another working directory.

## 3. Modules, Build IDs & Lift Results

All seven modules are Switch 2 `NSO0` (`flags 0x3f`, LZ4-compressed). SDK is **NintendoSDK 21.4.4 "Ounce"**
(`NintendoSDK_NVN-21_4_4-Release`, `NintendoSDK_movie-21_4_4-Release`, `NintendoSDK_DLSS-21_4_4-Release`).
Game strings show `C:\Monolithsoft\BFUG3\prog\application\BF3\Ounce64\Rom_Master\BF3.nss` and Wwise audio
(`D:/wwise/SDK/`, `Ounce/AkSink.cpp`).

| idx | module | base | mapped extent | NSO bytes | build id (first 20 B) | vs XC2 3.0.1 | lifted fns | instructions |
|---|---|---|---|---|---|---|---|---|
| 0 | `main` | `0x7100000000` | `0x2300000` | 14,267,725 | `D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1` | different | 86,106 | 5,227,704 |
| 1 | `sdk` | `0x7500000000` | `0x1060000` | 7,767,216 | `41D4DE4A3B78214AD20C896960DF0E5EA0ED595F` | same ID | 45,922 | 2,148,015 |
| 2 | `subsdk0` | `0x7600000000` | `0xd0000` | 431,421 | `593524E167FECD3C7A42A184C9DA3963B207F7C4` | same ID | 2,033 | 97,245 |
| 3 | `rtld` | `0x7700000000` | `0x20000` | 10,508 | `D7A368B573CE3DEF3C8EF1ADEBE16D91DC45608F` | same ID | 46 | 2,408 |
| 4 | `subsdk1` | `0x7640000000` | `0x2ba0000` | 42,367,412 | `E07DB55579B1943E3CD867967ED9A05A309BF2CD` | different | 2,154 | 242,204 |
| 5 | `subsdk2` | `0x7680000000` | `0x1450000` | 6,319,577 | `9A28F421C8E4E9FDA325FDCD963C93F9AA05E12B` | different | 9,970 | 604,622 |
| 6 | `subsdk3` | `0x76C0000000` | `0xe0000` | 531,967 | `07E685D1C23A77A389FD205288AE904C34E059A0` | same ID | 1,533 | 131,216 |
| | **total** | | | | | | **147,764** | **8,453,414** |

* **0 untranslated instructions** across all 714 lifted shards (~540 MB in `build/lift/`), using the five
  lifter patches in `tools/lifter/patches/0001..0005`.
* **`main` is stripped**: `.dynsym` has 540 entries (only 27 sized `FUNC` symbols in `.text`, all toolchain/entry
  symbols such as `nnMain`, `nninitStartup`, `nvnLoadCProcs`, `malloc`/`new`). Discovery runs on `.eh_frame`
  FDEs alone (85,634 FDEs, 0 disagreements). `tools/analysis/symat.py` cannot name game functions in `main`.
* **Same SDK build ID does NOT mean identical offsets**: hardcoded non-symbol offsets from XC2's `sdk` land
  in unrelated functions in XC3's `sdk`. Always resolve SDK addresses from XC3's own `.dynsym`.

## 4. Verified Addresses & Hook Sites

### Entry points & loader globals (`xc3/src/xc3_boot.cpp`)

| Symbol / Role | Address | Notes |
|---|---|---|
| `nnMain` | `main+0xf9f7c0` | Thin shim checking `[0x7101ae9258]` then tail-calling `main+0x13260` |
| `nn::init::Start` | `sdk+0x1374a0` | Size `0x64` |
| `nn::os::detail::UserExceptionHandler` | `sdk+0x172998` | Size `0x630` |
| `rtld` startup callback | `rtld+0x1c64` | Passed in `x2` to `nn::init::Start` |
| Boot parameter block ptr | `sdk+0xe75408` | Allocated by `xc3_boot`; main thread handle written via `sites-sdk.txt` hook |
| OS state block ptr | `sdk+0xe753a0` | Allocated by `xc3_boot` (`nnosInitialize` memsets `0x508` B) |
| `nn::ro` intrusive list head ptr | `sdk+0xe75460` | Allocated self-referential empty list head so `ProtectRelro` returns early |

### Active lifter hook sites (`xc3/sites/`)

* `sites-sdk.txt`:
  * `0x7500170030` — `nn::os::detail::ThreadManagerImplByHorizon::ThreadManagerImplByHorizon` (writes main thread handle into boot parameter block)
  * `0x750016dcc0` — `nn::os::detail::VammManager::AllocateAddressRegion` (calls `VammManager::InitializeIfEnabled` at `sdk+0x16daa0` once before first use; `XC3_NO_VAMM=1` disables)
* `sites-rtld.txt`:
  * `0x7700001470` — shrink-wrapped helper mid-FDE (`0x1460..0x14dc`, rooted via `extra_entries`); sets `[rtld+0x3000] = 1` and returns. (Note: `rtld`'s actual PLT0 stub is `rtld+0x2710`.)
* `sites-main.txt`:
  * `0x710148d400` — main-thread per-frame loop body (called in `while (f_710148d400())` inside `f_7101481500` ← `f_7100013260` ← `nnMain`). Drives play mode (`GamePlay::frame_update`), cross-platform mouse-to-right-stick camera (`GamePlay::mouse_right_stick`), and the test tooling's `frame_source = hook` (`GameProbes::install_hooks`). (0 of XC2's 71 main sites transfer; XC3's sites are derived independently.)

### Extra lifted function ranges (`xc3/recomp/xc3ns2/config.py`)

* `sdk`: 16 JPEG SIMD callbacks in `0x5BF50..0x5EE04` (referenced from relocated SDK table `0xe74ef8..0xe74f77`,
  no unwind records or function symbols). Supported via patch `0004-xc3ns2-extra-function-ranges.patch`.

### Verified XC3 `main` movie hook (`third_party/fefw-recomp/runtime/games/xc3ns2/xc3ns2_core.cpp`)

* `movie_timestamp_return_offset = 0xf9d01c`
* `movie_clock_ready_offset = 811`

## 5. Shader Cache & Open Items

* Local translated SPIR-V cache lives at `build/shader_cache/` (**28,785** `.spv` entries + `spirv.preload.pack` + `programs.bin` with 18,111 paired programs), built from Switch 2 archive extraction (`05_addon_010074F013263009/romfs/{bf3.ard, dlc01..04/bf3_dlc01..04.ard}`) and prefill passes using `build/xc3-shader-tools/` (Ryujinx `spirv_harness`). Treat the shader cache as **append-only**.

### Open technical items

1. **Gameplay & cutscene coverage beyond Everblight Plain**: in-engine cutscenes, later chapters, and *Future Redeemed* remain to be visually verified.
2. **Field vs. menu context & in-game button prompts**: all XC3 keyboard/mouse bindings currently live in
   `[bindings.all]` (`games/xc3ns2/xc3ns2_game.cpp`); detecting in-game menu state and patching XC3's
   button-prompt atlases (Xbox/PlayStation/KB+M glyphs) remain to be wired up.
3. **Game-internal camera / resolution / ultrawide hooks**: XC3 Switch 2 Edition natively targets 60 fps;
   reversing XC3's internal dynamic-resolution, ultrawide, and camera hooks in stripped `main` is open work.

### Known issue: the Event Theater can wait on "Loading..." forever with an imported Switch 1 save (2026-12-12)

A save whose slot header says format 9 (Switch 1 `V1.3.0`) or 10 is read in place: the game upgrades a save only when it
*writes* one, and it never writes at boot. With such a slot where the title screen reads it, the Event Theater's event load
never starts: the game shows "Loading..." forever while `main` keeps polling inside `GamePlay::frame_update` (~80k
`SleepThread`/s), no file or archive read is issued, the movie is never opened (`MediaExtractor::Initialize` absent) and
the guest task-system fiber is never handed the job. **One in-game save of that slot fixes it** (it rewrites the slot as
format 11); a copy of the same save that had been saved over in game (as on Windows) plays.

Evidence, one binary, one ini, one run dir, only `bf3game00a.sav` swapped:

* slot 0 = the imported 100% save (format 9): 0 film reads, 0 VP9 decoders, spinner forever;
* slot 0 = a format-11 slot of the same account: 953-982 film reads, VP9 3840x2160 decoder created, the cutscene plays;
* the `76e5264` binary (before `f171d59`) stalls identically, so this is not a regression from the December commits.

Why the two trees looked different: `xc3-old` has no `nxrt.ini`, so it read `~/.local/share/Xenoblade3NS2RecompPC/save`
(format 11), while `xc3-ns2-recomp/build/run-native/nxrt.ini` sets `save_dir = save` (the imported format-9 save). A
commit bisect between the trees cannot see that difference. `xc3_boot` now warns at start-up about every legacy slot.

Diagnostic added: the freeze / `dump_threads` report lists every guest fiber (entry, LR/SP, state). `fiber_dump()` existed
with no caller, so a load job that was queued but never dispatched was invisible.

### Smoke/particle flicker: the mirror is not the cause (2026-12-12)

A cutscene's volumetric smoke (and other effects) alternate between drawn and not drawn on consecutive frames. The
mirror settings only move the symptom: `mirror_gfx_storage_writeback = 1` fixes the smoke but makes other effects flicker
(write-back clobbers pages the CPU updated for the next frame); with `present_ahead = 0` the extra flicker goes but the
smoke returns; and with `mirror_capture = 0` (no mirror at all, so nothing can be stale) **both flicker**. The effects
therefore run at a half-rate cadence and nothing temporally accumulates them for us; the console's DLSS (or the game's
own accumulation) covers it. `[dlss] history_weight` does not change it and flipping the jitter/motion-vector signs makes
it worse. This belongs to the parked particle/effects work, not to the mirror, and the runtime defaults stand.

### The RGBX DST_ALPHA substitution was wrong for the console (2026-12-12)

Mapping `DST_ALPHA` to `ONE` and `ONE_MINUS_DST_ALPHA` to `ZERO` on 3-channel colour targets (commit `6c36d39`) made
**most particles disappear** in play, so the console does not read a constant 1.0 there: it reads the target's stored
spare alpha, which is what the runtime did before. The fix was reverted in `5d9cdd0`; the measurements that seemed to
support it (XC3's 3-channel targets are `R11G11B10F`, no substitution observed in the cutscene) were incomplete - the
particle passes do use those factors, and the substitute broke them. Do not re-apply it without a frame-matched test of a
particle-heavy scene.

### Colour: the SDR swapchain was missing the console's sRGB encode (2026-12-12)

The game's window texture is NVN `RGBA8`, which the runtime maps to `VK_FORMAT_R8G8B8A8_UNORM`, and the present copied
those bytes to a `VK_FORMAT_B8G8R8A8_UNORM` swapchain ("the SDR path copies the bytes unchanged, as the console does").
That is only right when the window holds display-referred bytes. NVN's window surface holds **scene-linear** values and its
`SRGB_NONLINEAR` colour space makes the display engine encode them at scanout; a host compositor instead treats a UNORM
swapchain as display-referred, so the picture was shown linear: darker and oversaturated, the UI included (the Event
Theater menu measured mean RGB 39/38/56). An `_SRGB` swapchain makes the GPU do the console's encode (Vulkan encodes
writes to an sRGB attachment): `[nvn] present_srgb = srgb` gives the same menu 93/94/123, with the panels, header and
thumbnails reading as the game intends. The key defaulted to `off`, and that turned out to be right: a no-save boot reaches the "PRESS ANY BUTTON" title scene
without a save's settings, and its colours match a 1920x1080 Switch capture of the same screen almost exactly (sky
148/186/231 vs 148/186/235, snow 116/157/193 vs 120/160/199), so the SDR present path is already correct and the
`srgb` swapchain (mean RGB 93/94/123 on a screen that is dark by design, i.e. washed out) is not the fix. The remaining
difference in the cutscene comparisons was therefore save-side: with a different save (its own settings) the same code
draws the cutscene as the reference does. Not a transfer the renderer gets wrong. `present_srgb` stays as an opt-in
diagnostic, default `off`.

### Shader cache: install gaps, and how they are verified (2026-12-12)

The cache is built in two halves: the archives are mined into `build/xc3-shaders` (`code_<hash>.bin` +
`ctrl_<hash>.bin` per shader) and the translated `<hash>.spv` files are installed into
`build/shader_cache/spirv`. A block can be extracted and validated but never installed, and nothing says so
until the game asks for it: `nvnProgramSetShaders` then reports "no translated shader for block <hash>;
program not linked" and every draw of that program is skipped ("missing geometry or a black scene, with the
UI still drawn"). Ten shaders of the "Scars of War" Event Theater cutscene were in that state (extracted on
2026-12-04, absent from the cache):

```
06f50613f560871f  27b33d7728f07e14  34355490490c4922  3db3869d8a83e82e  4a50c472bdb9e58c
dc7138dd648b8f80  e98079b15504fb25  ead71bc7157ec149  f213561ee852102d  fc2d9404ceeee187
```

They were dumped with `[nvn] dump_missing` (`NXRT_NVN_DUMP_MISSING`), translated with
`build/xc3-shader-tools/bin/spirv_harness code_<hash>.bin ctrl_<hash>.bin -o <hash>.spv`, validated
(10/10 `spirv-val`) and installed; the same cutscene then reports 0 missing shaders and 0 unlinked
programs. This is also why an effect can vanish while the shaders that *draw* it are present: the skipped
program is one stage of the effect, and the early-cutscene appearance of the same effect proves its shaders
exist.

The "22 untranslatable blocks" turned out not to be shaders at all. Every real block in the archives starts
with a four-byte header whose first byte is 0x81/0x82, third byte 0x0c and fourth 0x00/0x02 (sampled over 5000
of them); the 22 start with `00 00 00 00`, `1b b0 df b3` or `00 04 00 00`, and the decoder's "unknown opcodes"
was it disassembling that data. They are delimiter false positives of the full-archive scan
(`build/xc3-shaders/work-full`), 446 in total, never requested in any run, so the game (and the console) does
nothing with them. `is_shader_code` in the verifier now separates them from real blocks, and a complete cache
reports 0 missing.

`tools/shader/cache/verify_cache.py` compares the two halves in one command: it prints extracted vs
installed and the gap by extraction work dir, `--stage DIR` writes the missing pairs in the
`spirv_harness --batch` layout, and `--validate` runs `spirv-val` over the cache. Exit code 1 means the
extraction and the cache disagree. It would have caught the ten before a run.

### Resolved items (2026-12-06)

* **Everblight Plain performance optimization (`30–33 fps` → `57.4–58.6 fps`, `16.6–16.7 ms` median on i7-12700H + Intel Iris Xe)**:
  * **Linux `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN` write-watch (`os/posix/os_write_watch.cpp`)**: replaced the legacy `/proc/self/pagemap` soft-dirty backend on Linux 6.7+ kernels with `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN(PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC)`, matching Win32 `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` continuous-tracking semantics with zero userspace faults (fixes `mirror_capture` capturing 0 KiB and severe flashing on Linux).
  * **Linux `memfd` dual-VMA isolation for `write_watch` reservations (`os/posix/os_memory.cpp`, `nvn_gpu_pool.cpp`)**: backed `write_watch` reservations with a 1 TiB sparse `memfd` and added `os::write_watch_private_view()` + lazy host `userptr` imports under `mirror_capture`, so Intel `i915`/`xe` `VK_EXT_external_memory_host` `mmu_notifier` invalidations and `hmm_range_fault(WRITE)` never share PTEs with `UFFD_WP` (cut `vkQueueSubmit2` stalls and dropped Everblight Plain capture volume 4.6× and guest `present` back-pressure 10× from `4.6 ms` to `0.46 ms`).
  * **Lifted C++ `-O2 -march=x86-64-v3` (`build.sh`)**: upgraded lifted module compilation from `-O1` SSE2 to `-O2 -march=x86-64-v3` (preserving `-ffp-contract=off` for exact AArch64 rounding), replacing 282 object files' `libm` `fmaf@plt`/`fma@plt` calls with 1-cycle hardware `vfmadd213ss`/`vfmadd213sd` + AVX2/BMI2/F16C/POPCNT (`guest_other` `20.5 ms` → `16.0 ms`).
  * **NVN replay/pipeline overhead (`nvn_pipeline.cpp`, `nvn_replay.cpp`)**: gated `pl.has_storage_writes` on `(d.stages == COMPUTE || b.written)` for `STORAGE_IMAGE` (eliminating ~20 redundant `earlyz_mask` pass splits + dispatches/frame on `OpImageRead`-only fragment shaders), avoided clearing `tsr_cache` / dirtying UBO descriptors on non-UBO `do_write_memory` (`ReportCounter`/`ReportValue`/`SignalEvent`), and added per-reason `end_pass` breakdown to `nvn.rstats`.
  * **XC3 boot defaults (`xc3/src/xc3_boot.cpp`)**: enabled `mirror_capture = auto`, `snapshot_instances = auto`, `present_ahead = auto`, and automatic `pool_mirror_mb = 2048` on integrated GPUs with >= 16 GiB shared device-local memory so plain `./run.sh native` overlaps guest CPU and render thread out of the box.
  * **Linux hybrid P-core scheduling & `perf`-guided render-thread fixes (`os_process.cpp`, `sched.cpp`, `nvn_replay.cpp`, `nvn_gpu_pool.cpp`)**: fixed `os::processor_cores(nullptr, 0)` returning `0` on Linux (`if (n >= cap) break`), added `/sys/devices/cpu_core/cpus` + `/sys/devices/cpu_atom/cpus` P/E classification, and moved hybrid P-core filtering ahead of `cpu0` trimming in `sched.cpp` so 6 P-core laptops keep `guest-83` and `nvn-render` strictly on P-cores (`0xfff`) instead of 3.5 GHz E-cores (cutting command recording `rec` ~40% from `25–39 ms` to `16.8–17.3 ms`). Upgraded `TpoolSnap`/`SpoolSnap` to 4-slot LRU caches (eliminating the #1 render-thread hotspot `TpoolSnap::sync` at 4.79% P-core CPU, cutting per-draw `head` from `0.76–1.50 us` to `0.39–0.51 us`) and short-circuited unused `m.gpu_wr`/`m.want` page loops in `note_gpu_write` under `mirror_capture` (#2 hotspot at 4.06%).
* **Everblight Plain missing shaders (148 → 0) & full DLC shader extraction**:
  * `bf3.ard` stores 29,779 `xbc1` version-3 **zstd** records alongside 63,114 version-1 zlib records (previously skipped by `ard_index.py`/`extract_embedded.py`). Added zstd support (reading up to 132 KiB for zstd's 128 KiB max block probe) in `tools/shader/cache/{ard_index,extract_embedded}.py`.
  * XC3 shaders live in **`HCPS` (`SPCH`)** containers (indexed by `SLCT` control/code tables, where inter-`SLCT` padding caused naive contiguous scanning to drift) and **Firehawk `ARC\0`** `.wipac`/`.wiefxa` archives containing both uncompressed shaders (`ctrl + ((f0 + f1 + 7) & ~7)`) and 42,666 **`cmp\0zlib`** compressed `BlShaderArchive` streams (which held all 146 missing Everblight Plain shaders). Added exact `HCPS`/`SLCT` and Firehawk `ARC\0` + `cmp\0zlib`/`cmp\0zstd` extraction to `extract_embedded.py`, expanding the cache from 17,583 to **28,785** validated `.spv` shaders across base game + `dlc01`–`dlc04`.
  * **SM86 `SURED` (`0x59f`)**: the two rejected startup compute shaders (`be38679c314933f6` and `5f722ce1044057c7`, XC3's 12-bin auto-exposure luminance histogram passes) used Ampere SM86 `0x59f` (bound surface reduction, `imageAtomicAdd` with discarded return). Implemented `SURED` in `tools/shaders/ampere/{decoder/SassDecoder.Tex.cs,frontend/AmpereEmit.cs}`, rebuilt `spirv_harness`, and validated & packed both shaders.
* **Everblight Plain runtime rendering/log warnings**:
  * `earlyz_mask_plan` (`nvn_replay.cpp`): gated on `P.color_fmt[0] == VK_FORMAT_R32G32_UINT` and a `VK_FORMAT_R32_UINT` storage image (matching `earlyz_mask_rebuild()`), eliminating 6 false `not in earlyz_fs` warnings on XC3's `OpImageRead`-only float fragment shaders (0 fragment shaders across all 28,785 XC3 `.spv`s use `OpAtomic*`).
  * `spirv_outputs_to_uint` / `fs_int_output_module` (`nvn_spirv_patch.cpp`, `nvn_pipeline.cpp`): zero-output/no-op fragment shaders (like `e66bea550a81c984`) now pass through as already integer-attachment-compatible instead of warning and falling back to a float-alias render pass.
  * `storage image: ... has no storage view` (`nvn_replay.cpp`): rate-limited per `(shader, binding, texture)` via `first_time_key` and tagged with shader hash + binding name (eliminating 3,003× log spam on unused BC7 sRGB texture slots).

* **Frame & play-mode hooks (`main+0x148d400`)**: traced `nnMain` → `main+0x13260` → `main+0x1481500` →
  `main+0x148d400` (main-thread per-frame loop). Added `xc3/sites/sites-main.txt`, `nxrt_game_xc3ns2`
  (`games/xc3ns2/xc3ns2_game.cpp`) with `GamePlay::frame_update = 0x148d400`, cross-platform
  `GamePlay::mouse_right_stick` camera, 40 XC3 default bindings + F1 labels (`defaults_rev = 4`), and
  `GameProbes::install_hooks` (`frame_source = hook`).

* **Six-colour-target graphics pipelines (`-13`)**: `spirv_add_xfb` had placed narrowed `OpTypePointer Output %v3float`
  declarations before `OpFunction` (after `%v3float`) while leaving the rewritten `OpVariable`s earlier in the
  module, violating SPIR-V def-before-use ordering. Deferring rewritten `OpVariable`s to immediately after `decls`
  before `OpFunction` brought prewarm failures from 69–76 down to **0** (1,282+ built ahead, 0 failed).
* **`subsdk1` (`dlss.nss`) relocation type `1031` at `0x962698`**: identified as `R_AARCH64_TLSDESC` (`sym=0`,
  `addend=0`), used by `subsdk1+0xbf680` (the thread-local progress-callback trampoline passed by
  `NVSDK_NGX_VULKAN_EvaluateFeature_C` at `subsdk1+0xbf650`). Implemented static `R_AARCH64_TLSDESC` handling
  in `loader/module.cpp` (`slot[0]` = `__nxrt_tlsdesc_return` HLE resolver, `slot[1]` = TP-relative offset past
  the 16-byte Variant I TCB). All 7 modules now link with `unhandled 0`.
