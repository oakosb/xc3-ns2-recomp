# Sibling-fork audit — `MorpheusCode117/xc3-ns2-recomp` `main` @ `771da7b` against this fork

**Date:** 2026-12-17
**Scope:** the whole of `MorpheusCode117/xc3-ns2-recomp` `main` (`771da7b`, 2026-12-15) against this checkout
(`536d8a1`, 2026-12-16), *excluding the platform layer*: `runtime/src/os/**` (posix and win), `runtime/include/nxrt/os*.h`,
`runtime/tests/os*`, the OS-specific service backends (`audio_xaudio2`, `audio_sdl`, `audio_devices_sdl`, `amiibo*`,
`album_png_wic`, `haptic*`), the split-DLL packaging (`xc3/release/**`, `xc3_rt.def`, `stub_main.cpp`, `rt_stub.cpp`)
and `.ps1` scripts. Everything else — NVN replay, textures and pools, shaders and the SPIR-V pipeline, HLE services,
kernel, media, the `xc3/` game layer, setup/lift tooling, the launcher, the F1 overlay, config, CI and docs — was in scope.
**Method:** both trees exported read-only and compared file-by-file and by mechanism, not by patch applicability (the two
histories are unrelated). Eight area agents, one per subsystem; every area report is at
`docs/internal/morpheus-triage-2026-12-17/`. The load-bearing claims were then handed to two adversarial verifiers whose job
was to falsify them; that pass demoted two "take" items and corrected four "send them" items, and the corrections are
folded in below. Nothing was built or run.
**Target hardware, which drives the ranking:** Linux, **Intel Iris Xe (unified memory)** primary, AMD RADV and
NVIDIA secondary, plus the experimental Android/PowerVR port. Where a finding only bites on one of those, it says so.
**Confidence:** **[verified]** = the lead or a verifier re-read the code on both sides; **[agent]** = one analyst's finding,
evidence cited but not independently re-read.

---

## 0. Executive summary

The two projects are *siblings*, not ancestor and descendant: both are squashed forks of
`weili10000/xc2-ns2-recomp` → `Goldoire/fefw-recomp` with unrelated git histories, and they already track each other.
They took four things from us at our `8d09d1d` (the live button-prompt patcher, `texture_find_by_hash`/BC7 patching,
the SM86 `SURED` translation, the 4-slot `TpoolSnap`/`SpoolSnap`), and we took two from them (`862b760`'s 1440p
attachment scale, `df19901`'s switch-fall-through SPIR-V rewrite). This audit is the next round in that exchange.

**Their centre of gravity** is a shipped Windows/NVIDIA release (`v0.0.3`): pipeline-key seeds, live shader translation,
prompt atlases, native HDR, frame generation, DLSS robustness. **Ours** is a Linux-native cross-platform port:
ultrawide, unlocked FPS, a complete 28,785-shader cache, mods, Android. Each side therefore has real things the other
lacks, and both lists below are worth acting on.

### 0.1 Worth taking from them

| # | Action | Why it matters here | Cost | Conf. |
|---|---|---|---|---|
| 1 | **Stream-out pipeline keys must not carry the bound fragment shader** | One VS/GS pair becomes a new key under every bound FS. With `async_pipelines` on (our default) those keys are *whole* builds whose draws are **skipped** until the worker finishes, so XFB spawn writes are lost; theirs also measured 80 ms and 65 ms render-thread builds in a cutscene (#17) | S (~20 LOC) | **[verified]** |
| 2 | **Patch ten prompt-atlas cells, not four** | We patch only the face-button row: an Xbox/PS user still sees console −/+, L/R, ZL/ZR next to relabelled A/B/X/Y. Plus their warm-cell colours, the Nintendo-pad name fallback and a stoppable watcher | S–M | **[verified]** |
| 3 | **Lift `adr x30, #8; b helper` as a call** | Their recompiler patch makes hand-written code caves (the Unburger re-translation IPS) boot; our lifter raises instead, and our mods pipeline already parses `.ips`/`.pchtxt` before lifting | S | **[verified]** |
| 4 | **`[nvn] pipe_skip` target-recency deferral** | Our skip rule is only "was a frame presented in the last 1.5 s" (`frames_flowing()`, `nvn_gpl.cpp:805-807`), which arms the async whole-build and its skipped draws. Theirs adds per-target recency (`DeferPolicy`/`draw_may_defer`/`note_display_size`), so a draw into a one-shot target (probe, LUT, menu RTT) is not skipped on a frame that will never come again — plausibly the class of our open "smoke/particles alternate half-rate" note (`FINDINGS.md`) | M–L (~150 LOC) | [agent] |
| 5 | **`render_scale_min_width` default 330** | Scaled 320×180 AO masks put fine lines on rock and distant ground (their #44, seen on AMD *and* NVIDIA) | S (3 lines) | **[verified]** |
| 6 | **Run the stencil-sampler retype from our XC3 setup** | Their setup auto-runs `patch_ds_samplers.py` after prefill; ours does it only on the legacy XC2 route, so package users still face `VUID-vkCmdDrawIndexed-format-07753`, which on NVIDIA "can lose the device" | S | [agent] |
| 7 | **`[upscale] lock_render_size`: a runtime ladder lock, and fix the dead doc row** | Theirs locks the dynamic-resolution rungs inside the runtime, so the key works without a game-side render-size hook. Ours has no runtime implementation at all and `keys.tsv` points at a `xc2/src/xc2_boot.cpp` that does not exist — but our shipped `render_quality = native` pins the scene anyway, so this only bites `render_quality = console`/blank users | S (doc) / M (lock) | **[verified]** |
| 8 | **DLSS: hand an out-of-range size back to the built-in upscaler** | Their #47: below every NGX mode's range the picture freezes; we log the same warning and draw anyway. Only reachable in our mingw/NVIDIA build (our DLSS is `_WIN32`-gated) | S (~15 LOC) | **[verified]** |
| 9 | **The `[hdr] mode = native` bundle for XC3 3.0.0** | Their tone-map `Exp2` shape for the NS2 build, the patcher registration, the `feedback_clone` format guard (their device loss on the X Menu), the float16-window HUD clamp, and per-frame `hdr`/`auto_exposure`/depth polarity. We match only the Switch-1 wrapper, so `[hdr] mode = native` cannot patch XC3's tone map and the intercept is dead. Must land together | M | [agent] |
| 10 | **Film audio EOS on a returned frame, and the video-decoder batch** | Their `movie_adec` keeps `eos_pending` instead of flagging an already-read frame; our own comment records the ~35 s player timeout and their #179/#188 is a chapter-2 soft-lock. The `video_codec` half (rebuild `pend`/`fifo`, fence on the submitting thread, wake-up debt) is a lost-fence ~35 s stall and a double-delivered picture | S–M | [agent] |
| 11 | **A real game-data guard in CI** | Theirs checks magic bytes + size + folder + allowlist over `git ls-files`; ours is a filename regex in the workflow, our `check_invariants.py` never runs in CI, and `release.yml` has no guard before packaging | S–M | [agent] |
| 12 | **`play.cpp`'s `key_labels[12][16]` overrun** | Our own latent bug: rows 12–15 are written into a 12-row array, a 64-byte overrun onto `last_pad_kind`, `last_rumble_ns`, `vib` and `pad_cfg_*` atomics. Their `[16][16]` + `static_assert` is the fix. Latent today (no caller) | S (1 line) | **[verified]** |

Next tier, one line each: **`tex_prep_early_kb` 64 only together with `tex_preupload`** (their measured Torigoth entry
187–203 → 66 ms, CG2 return 265 → 103 ms — our contrary note was measured at 1024, so the two must move as a pair);
**`[nvn] vb_realign`** (unaligned vertex streams corrupt on RDNA, our AMD target); **`[nvn] feedback_loop_hw`** (AMD
gate for the in-place colour feedback that flickers XC3's wall shadows on an RX 9070 XT); **mirror page second-chance
bitmap** (we re-copy steady-state pages under the cap lock every sweep); **native ISO-C HLE overrides** (`memset`,
`memcpy`, `memmove`, `memcmp`, `strlen` exported from the host — CPU only, needs a key because of the write tracker);
**the media-key trio lies** (`movies = skip` is a no-op on the default library path, `video_decoder = off` installs the
CPU-frame decoder that gives a black picture, `video_decoder_threads = 0` clamps to 1); **MRT MaskClear parity**;
**an HCPS regression test**; **code caves into NSO segment page padding**.

### 0.2 Worth sending to them

| # | Action | Why it matters to them | Conf. |
|---|---|---|---|
| 1 | ~~**Stop disabling the pipeline cache on Intel**~~ — **withdrawn, do not send as written** | The observation stands (their Intel users get a cold cache every launch) but the *fix* is not a one-line gate removal: #49's fault is inside `igvk64.dll`'s `vkGetPipelineCacheData` on the Windows Intel driver, not a cache-size threshold, and their tree already carries the non-persisted pipeline-library cache and the compile-vs-read `shared_mutex` that the exclusion was introduced alongside. Removing the gate may simply re-open the fault for them. Needs the Windows-side root cause first | **[verified]** observation; **withdrawn** fix |
| 2 | **`tex_release` owner/borrower accounting** (frame it as hardening) | They have `TexGpu::refs` but no `released`/`owners`/`borrowers`, so a finalized texture re-acquires a live image and nothing releases it — the shape that exhausted VRAM on 8192² shadow-map sets | **[verified]** |
| 3 | **`verify_cache.py`** | Their extracted-vs-installed differ, with `--stage` harness output, turns their ~89 % cache into a mechanical check; they deleted the file | [agent] |
| 4 | **TAAU: LDR pipeline + direct write to the reconstruction output, and the 10×10 shared tile cache** | Their TAAU is what every Intel/AMD user runs every frame; ours is one pipeline fewer, halves history bandwidth and measured +3.8 fps on our Iris Xe | [agent] |
| 5 | **Frame-generation input ring: 3–4 slots, not 2** | Their `Pair pair[2]` with `cur ^= 1u` races depth/motion whenever `[gfx] frames_in_flight ≥ 2` | [agent] |
| 6 | **Wait for the GPU before destroying a per-size FSR context** | Their `~Ffx()` destroys bare; we `wait_idle()` first — device-loss class they already document for amdvlk | [agent] |
| 7 | **Reconstruction output extent from the texture's real extent** | Their `lround(ro.w * ro.sc)` gives a quarter-picture on 0.5-scaled display targets, which is XC3 handheld | [agent] |
| 8 | **`VK_KHR_dynamic_rendering_local_read` colour-feedback barriers** | We measured `bar_fb` 41.6 → 0 per frame; they never enable it. Portable GPU win, not platform layer | [agent] |
| 9 | **`VK_EXT_provoking_vertex` LAST** | NVN reads flat ids from the last vertex; they collapse to the driver default, so flat-shaded particle/material ids are wrong | [agent] |
| 10 | **Arm `NVNsync` at submit, not at replay execution** | They arm only in the replay while `api_device.cpp` returns `ALREADY_SIGNALED` when unarmed — a race with the async replay they ship by default | [agent] |

Then, terser: **per-instance divisor > 1** (they collapse to 0/1); **GLSL `FMin/FMax/FClamp` → `NMin/NMax/NClamp`**
(their min/max are NaN-undefined vs Maxwell's `FMNMX`; shows on Nopon fur, invisible in NVIDIA-only testing);
**pointer-write tracking through `OpPhi`/`OpSelect`/`OpCopyMemory`/call arguments** (a written SSBO can be classified
read-only → stale device-local copy); **the mods app-id typo** (`0100FF500E34A000` in `tools/mods/exefs_patch.py:32` vs
XC3's `010074F013262000`, so mods silently never match); **batch write-watch protection per contiguous run** (theirs is
one `VirtualProtect` per 4 KiB page, 20–40 ms/frame on Win32); **host-import memory-type scoring** (theirs takes the
lowest set bit, which on an iGPU can land on uncached memory for every pool read); **release pool imports before the
guest unmaps**; **3D render targets: `depth >> level` slices + `image_2d_view_of_3d` + `X8_D24`**; **`bf3.ard`/add-on
replace-only mod overlay** (they still handle only `bf2.*`, so loose NS2 shader overrides never reach the archive);
**the prewarm/GPL fault-forensics switches**; **our config/doc checker suite and `sys_uid` fix**; and three
**cross-references rather than patches** — see §5.4, where the main-hook-site table, the RGBX `DST_ALPHA` A/B and the
`TLSDESC` reloc are deliberately *not* presented as one-line wins.

---

### 0.3 Implementation status (2026-12-17, later the same day)

The three items that were small and self-contained enough to take immediately are in the tree on branch
`morpheus-takes`; the rest of §2–§5 is not.

* **§2.1 stream-out pipeline keys — taken.** `g_draw_xfb` is decided once in `begin_draw` before the layout is
  chosen, `build_key` leaves the fragment shader, `no_out`, `sdr_tone_map` and `uint_samplers` out of the key, and
  `normalize_xfb_record()` in `nvn_prewarm.cpp` brings older records into the same shape on load. On the rotate route
  (`dev/scripts/rotate-long.nxs`, 5,201 frames, Iris Xe) the key file went **5,117 → 4,985** records and the boot
  prewarm **5,117 → 4,985** whole builds, i.e. 132 stream-out pipelines that only ever differed by the bound
  fragment shader are gone; 0 validation errors, no device loss, and the transform-feedback draws still record.
  **Frame time did not change** (43.7 vs 42.8 fps mean over the measured window, inside the run-to-run spread), so
  the value here is the skipped draws and the smaller boot, not throughput — the 13 % that first looked like a win
  was cold-cache noise and is not claimed.
* **§2.2 prompt atlas — taken.** `xc3/src/xc3_prompts.h` now patches ten cells per atlas, draws the Menu / View /
  Create / shoulder art glyphs, uses the game's warm-cell colouring, falls back to the pad name for a Nintendo pad
  SDL reports as `Other`, and stops its watcher on the shutdown path. The cell decision is split out as
  `slot_action()`, which the offline renderer in the report's harness uses. Verified in game at 1920×1080 in three
  styles against a switch-style reference: Xbox shows the positional face letters, `＋`→Menu, `−`→View, `L`/`R`→
  `LB`/`RB` in the tab bar, `ZR`→`RT`; PlayStation shows Square / Cross / Circle and the Options bars; switch leaves
  both atlases untouched. This fork's confirm / `[pad] label_abxy` handling is unchanged — the icons still read the
  same triple as the pad mapping.
* **§2.3 `adr x30, #8; b helper` — taken.** `tools/lifter/patches/0006-adr-x30-branch-call.patch` plus
  `tools/tests/test_lift_adr_x30_call.py` (5 cases, including "a lone `b` is still a jump" and "`adr x30, #12` is not
  a call"). Re-lifting `rtld` with the patch gives byte-identical output, so vanilla lifts are unaffected.

Not taken yet from this audit: §2.4 `pipe_skip`, §2.5's remaining correctness list, everything in §3–§5.

---

## 1. What the diff actually is

### 1.1 The numbers

| | this fork | Morpheus `771da7b` |
|---|---|---|
| tracked files | 1,891 | 1,717 |
| `runtime/src` files | 464 | 430 |
| `runtime/src/os/` | posix + win backends (platform layer) | **absent** — Win32 calls in place |
| documented config keys | 408 | 395 (35 only there, 48 only here) |
| `nvn_replay.cpp` | 9,273 lines | 9,352 lines |
| `nvn_pipeline.cpp` | 2,937 | 2,277 |
| `xc3/src/xc3_boot.cpp` | 775 | 4,312 |
| shader cache | 28,785 validated `.spv`, 0 missing on our routes | ~89 % extracted + runtime collection + `live_translate` |

Direct tree diff: 347 files modified, **55 present only there**, **229 present only here**. Of the 229, the
overwhelming majority is the platform layer (`runtime/src/os/**`, 18 posix + 15 win files), the Android port, and our
mods launcher/tooling — i.e. exactly what this audit was told to ignore. Of the 55 present only there, the substantive
ones are `nvn_live_translate.cpp`, `xc3_prompts_live.h`, the three gameplay-overlay headers, `config/pipeline_keys.seed`
(4.9 MB / 15,838 records), `tools/perf/merge_pipeline_keys.py`, `tools/shader/cache/extract_xc3.py`, the game-data
guard, and their docs set.

**Read these numbers with care.** Raw churn is dominated by the platform split and by the fact that *their* tree still
carries a large XC2-era harness: `xc3_boot.cpp` is 4,312 lines there against our 775, and most of it is dead for the
binary their own profile lifts. Line count is not a proxy for capability here, in either direction.

### 1.2 Where each side is genuinely ahead

**Theirs:** pipeline-key seeds and a merge-on-update flow; live on-the-fly shader translation; a fuller prompt atlas;
native HDR for the NS2 build; a Frame Generation selector; DLSS out-of-range robustness; `pipe_skip`; `vb_realign`;
`feedback_loop_hw`; the shader-block extractor's exact HCPS/Firehawk/zstd route (ours descends from it); a shipped
Windows release process with a game-data guard and a PR check.

**Ours:** 13 verified XC3 `main` hook sites (their `sites-main.txt` has none for XC3, and their own TODO admits
re-finding them is open work); unlocked FPS and ultrawide with patched cameras; a complete shader cache and the
tooling that verifies it; the mods stack (RomFS layers, `.arh`/`.ard` overrides, DMNT cheats, launcher import); the
Android/PowerVR port with a BC decoder they do not have at all; the `nxrt::os` platform layer; 3/4-slot frame-gen rings;
TAAU direct-out; watchdog/`gpu_diag`/fiber-dump diagnostics; a real test suite for the Python tooling.

**The most useful single observation in this audit:** *they lift the same `main` binary we do* — their
`xc3/recomp/xc3/config.py` names build `D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1`, the one in our `FINDINGS.md` — but
they arm no `main` sites, so their `[xc3] fps`, `cutscene_fps`, `native_res`, `frame_boundary`, ultrawide-camera and
party code is all dormant. That is not a one-line fix for them (the addresses are data, but the handlers are ours),
which is why the main-sites item is a §5.4 cross-reference and not a headline PR.

---

## 2. Take — picture and correctness

### 2.1 Stream-out pipeline keys carry the bound fragment shader — #1, **[verified]**

A draw under transform feedback with a stream-out variant runs vertex (and geometry) only, but the pipeline **key**
still carries whatever fragment shader the game left bound. So one VS/GS pair becomes a new key under every bound FS.

* MORPH: `nvn_replay.cpp:4308`, `:4355-4360`, `:5438` decide once (`g_draw_xfb`) and leave the FS out of the key; the
  prewarm drops it from loaded records too (`nvn_prewarm.cpp:119-124`). Their `f6c26fd` measured a Colony 9 cutscene
  going from 121–216 ms worst frames to 29–36 ms on the allocation half, and the "emergency assembly" builds at 80 ms
  and 65 ms on the key half.
* OURS: the key includes the FS at `nvn_replay.cpp:4303`, `:4406`, `:4458`, although the XFB pipeline never uses it
  (`nvn_pipeline.cpp:1306`, `:1312-1331`). `grep g_draw_xfb` → 0 hits.
* **The part that makes this correctness, not just speed:** with our default `async_pipelines`, a key miss is a
  *whole* build and the draw is **skipped** until the worker finishes (`nvn_pipeline.cpp:1985`, `:2001-2012` →
  `nvn_replay.cpp:5520`). Skipped XFB draws lose their spawn writes. With async off, or with frames not flowing, it is
  a stall instead. This is also a plausible mechanism for part of our open half-rate particle/smoke note.
* **Landing:** `nvn_replay.cpp` (key build + draw-state decision), `nvn_pipeline.cpp` (the XFB layout), `nvn_prewarm.cpp`
  (drop the FS from stream-out records). ~20 LOC, no `NXPKEYS3` version bump if the FS is simply omitted from
  `key.xfb`, cache untouched. Take.

### 2.2 Prompt atlas: four cells, not ten — #2, **[verified]**

* OURS patches 4 cells per atlas (row 0, cols 4–7 — the face buttons), 8 regions for the pair
  (`xc3_prompts.h:70`, `:319-360`).
* MORPH patches 10 cells per atlas, 20 regions: adds row 0 cols 2–3 (−/+) and row 1 cols 4–7 (L/R/ZL/ZR) with the pad's
  own names — View/Menu and LB RB LT RT for Xbox, Create/Options and L1 R1 L2 R2 for PlayStation — in the game's cell
  shapes (`xc3_prompts_live.h:70-71`, `:489-531`). So an Xbox or PS user on our build gets relabelled face buttons next
  to *unrelabelled* console shoulder glyphs.
* Also worth taking from the same file: the warm atlas drawn with the game's own cream colours and the glyph in the glow
  colour at 58 % alpha (`:284-294`; ours paints an opaque brown glyph, `xc3_prompts.h:143-165`); a Nintendo pad-name
  fallback, because our `resolve_style` sends `PadKind::Other` straight to Xbox and SDL on Linux can report a Pro
  Controller as Other (`:318-321`, `:338-346` vs ours `xc3_prompts.h:179-196`); and a `g_stop`/`shutdown()` for the
  watcher, which with ours is a detached `for(;;)` that keeps touching the pad config and the NVN texture registry
  after `nxrt::shutdown()` (`:35`, `:553-555` vs `xc3_prompts.h:374-380`).
* **Not needed from them:** their `3904dfc` (re-patch the atlas when the game reloads it, drop after three failed
  writes) is already ours at `xc3_prompts.h:395-430`, and their `d3742b8` `gamepad_kind_of(i)` index bug is already
  avoided by our `gamepad_list` use (`:186-196`). The confirm-button linkage we already landed in `c4d9fb3`.

### 2.3 `adr x30, #8; b helper` — #3, **[verified]**

Compiled code has no `adr x30,#8` + `b` pair, so vanilla output is unchanged; hand-written code caves in exefs patches
call helpers that way. Lifted as a jump, the helper's `ret` leaves the cave early and the game crashes at boot — this is
what made the Xenoblade 3 Unburger re-translation IPS fail for them (#1).

* MORPH: `recomp/nxrecomp/lift/a64.py`, `funcs.py` (their patch `0005-adr-x30-branch-call.patch`), plus
  `tools/tests/test_lift_adr_x30_call.py`.
* OURS: no such rule in `tools/lifter/patches/` and none in the recompiler source — which **is** present
  (`third_party/fefw-recomp/recomp/nxrecomp/{funcs.py,lift/a64.py}`, byte-identical to their patch pre-images), so this
  is a straight port, not a re-derivation. Their `0003-a64-pointer-authentication-dp1src.patch` is the other half of the
  same dp1 decode block and is worth taking in the same pass; ours has a narrower PAC guard (`0003-xc3ns2-pac-registers`)
  plus the tier2 `i_xpaci`/`pacga` identity, so the two patches need merging rather than replacing.
* **Caveat found while verifying:** our mods tool does parse `.ips`/`.pchtxt` before lifting (`tools/mods/exefs_patch.py`),
  but our XC3 setup route does not invoke it yet, so the patch alone does not make mods work end-to-end.

### 2.4 `[nvn] pipe_skip` — #4, [agent], investigate first

Our async whole-build path skips a draw while its pipeline builds (`nvn_pipeline.cpp:2001-2012`), and the only thing
arming it is `frames_flowing()` — "was a frame presented in the last 1.5 s" (`nvn_gpl.cpp:802-808`) — so the decision is
about *time*, not about the target. Theirs (`DeferPolicy` + `draw_may_defer` + `note_display_size`, all 0 hits here)
skips only when every target of the pass was drawn in one of the last two presented frames, or is a main target, so a
pass drawn once into a one-shot target (probe, LUT, menu render-to-texture) is not skipped on a frame that will never
come again. Whether that actually costs us picture is the hypothesis, and it is the same hypothesis as our open
"smoke/particles alternate half-rate" note (`FINDINGS.md`). Measure it before paying for it: ~150 LOC, and it touches
the replay's dependency tracking. Note this and §2.1 compound — the XFB key inflation is exactly what creates extra
whole builds for the skip rule to eat.

### 2.5 The rest of the correctness list

* **`render_scale_min_width` 330** **[verified]** — ours `nvn_gpu_texture.cpp:973` default 0, theirs `:894` default 330.
  Their #44: the 320×180 occlusion masks scaled 1.5× put fine lines on rock and distant ground, on AMD *and* NVIDIA.
  Note our shipped default `render_quality = native` keeps the scene at 1.0, so this only bites users who scale
  explicitly (quality/balanced/performance). Three lines, take.
* **Stencil-sampler retype** [agent] — their setup runs `tools/shader/patch_ds_samplers.py` automatically after prefill
  (`xc3_setup.py:2538`, `:2652`); our portable setup has 0 hits for prefill/retype/ds_debug, so only the legacy
  `xc2_setup.py` path does it. Result is `VUID-vkCmdDrawIndexed-format-07753`, which their PATCHES.md says can lose the
  device on NVIDIA.
* **DLSS out-of-range → built-in upscaler** **[verified]** — our `temporal_dlss.cpp` logs "input is outside every
  mode's range" (`:206`) and then evaluates the nearest mode anyway; NGX answers invalid and the picture freezes
  (their #47). Theirs returns `false` and remembers the size (`:203-215`, `:314-315`) so the built-in upscaler draws
  until the game is back in range. ~15 LOC. Their #47 report was 4K; it is reachable wherever dynamic resolution
  undershoots. Our DLSS is `_WIN32`-gated (Linux has stand-ins), so this is a mingw-build fix.
* **`[hdr] mode = native` for XC3 3.0.0** [agent] — a bundle that must land together: the NS2 tone-map `Exp2` shape
  (we match only the Switch-1 wrapper, `hdr_tonemap_scene.cpp:136`), registering the scene patcher in `hdr_nvn.cpp:63-88`
  (without it `[hdr] mode = native` cannot patch XC3's tone map and the intercept at `nvn_replay.cpp:5182` is dead), a
  format guard on `feedback_clone` (ours copies RGBA16F→RGBA8, which is a device loss on XC3's X Menu background pass
  in HDR — their `b8ca749`), the float16-window HUD clamp in `gen_extras_shaders.py` (ours only has the 8-bit branch), and
  the per-frame `hdr`/`auto_exposure`/`pre_exposure` + projection-derived depth polarity that replaces our single `ldr`
  flag (`temporal.h:36`).
* **A 64-byte overrun in our own F1 code** **[verified]** — `play.cpp:1881-1885` writes rows 12–15 of a `[12][16]`
  array, and `:1889` reads them back. The victim is `last_pad_kind`, `last_rumble_ns`, `vib[0][0..1]` and the `pad_cfg_*`
  atomics (not `settings_epoch`, as the area report first said). Latent because nothing calls it today. Their fix is
  `[16][16]` plus a `static_assert` (`play.cpp:272`, `:1817`).

### 2.6 `[upscale] lock_render_size`, re-scoped

This started as the top finding and the verifier cut it down, correctly. What is true:

* Theirs implements the lock **inside the runtime**: `compute_attachment_scale` gives the 1216×684, 1120×632 and
  1024×576 rungs and their half-size companions the scale that makes them the top rung's size, so the upscaler's input
  stays put while the game keeps the range NGX reports (`nvn_gpu_texture.cpp:824-844`, `:872-894`). Their `96f608c`
  then fixes a real bug in it: scale by `min(w, h)` ratios, not width alone, or the 1120×632 rung becomes 3840×2167 at
  2160p — taller than the output and outside every DLSS mode's range.
* Ours has **no** runtime implementation: the only reader of the key is `play.cpp:405`, an F1-preset hint that XC3's
  `fixed_render_resolution` short-circuits, and `keys.tsv:312` / `CONFIG.md:325` name a `xc2/src/xc2_boot.cpp` that does
  not exist anywhere in the tree.
* **But** our template and our game module both default `render_quality = native`, which pins the scene at 1.0 in the
  engine (`xc3ns2_game.cpp:502`, `:508`, `:555-563`, `:592`). A user who leaves the default therefore gets a steady
  picture regardless; the dead key bites only `render_quality = console` or blank.
* **Verdict:** the doc fix is free and should be done now; the runtime ladder lock is a genuine M-port whose value is
  a user-set `lock_render_size`/`console` mode, and it brings their min-ratio rung fix with it.

---

## 3. Take — performance (beyond the two above)

* **`tex_prep_early_kb` 64 + `tex_preupload` on, as a pair** — their numbers are measured on XC3 (Torigoth first entry
  187–203 → 66 ms, the CG2 return 265 → 103 ms); our contrary "20–45 ms frames" note came from `early_kb = 1024`.
  Raising the one without the other makes the first-visit cliff worse, which is why their commit order matters. Also on
  the table from the same cluster: `tex_prep_mb` 1024, `standin_full_px` 64, promise-keeping eviction — several of which
  we already took on 2026-12-16 from the `metrist38` line, so reconcile before porting.
* **CPU-readable render-target writeback (investigate, not take)** — they generalise the 1×1 readback ring to any
  ≤4 MiB uncompressed colour target in a CPU-accessible pool (`nvn_core.h:186-199`, `nvn_replay.cpp:1296-1370`); ours
  is level 0 / layer 0 / 1×1 / ≤16 B only (`nvn_replay.cpp:1273-1284`). *Unproven for us*: "XC3 reads its save-screen
  picture from pool memory" appears only in their comment and test — our tree has no save-screen, 320×180, 240×180 or
  `.tmb` mention anywhere. Settle it with one save-session log before porting.
* **`[nvn] vb_realign`** — 150 lines that realign unaligned vertex offsets/strides (their non-NVIDIA default is 2);
  ours binds the vault offset verbatim (`nvn_replay.cpp:5878-5900`, 0 hits). RDNA corruption; relevant to our AMD users.
* **`[nvn] feedback_loop_hw`** — a vendor gate (`:2386-2392`, AMD 0x1002) for the in-place colour feedback that
  flickered XC3's wall shadows on an RX 9070 XT; ours has `fb_reuse` only. We are ahead on the small-RT exemption, so
  this is the vendor half only.
* **Mirror page second-chance bitmap** — ours releases every valid-and-used page under `g_cap_mu`
  (`nvn_gpu_pool.cpp:1096-1132`); theirs refreshes a page bound since the last sweep and releases only used-but-untouched
  ones. `pool_mirror` is on by default for us, so we re-copy steady-state pages every sweep.
* **Native ISO-C HLE overrides** — register host `memset`/`memcpy`/`memmove`/`memcmp`/`strlen` for the SDK's exports
  (`core/runtime.cpp:87-109`); `grep '"memset"' src` → 0 here. CPU-only, unmeasured, and it needs a config key because
  of the write tracker.
* **The media-key trio that lies** — `movies = skip` is a no-op on the default library path (`core/switch2.cpp:241-249`),
  `video_decoder = off` installs the CPU-frame decoder and gives a black picture (`movie_vdec.cpp:900-905`), and
  `video_decoder_threads = 0` clamps to 1 (`video_codec.cpp:1959-1963`). All three are documented in our own `keys.tsv`.
* **MRT MaskClear parity** [agent] — validation-only in our tree; low value, take it while in the area.

---

## 4. Take — process, compliance and tests

* **Game-data guard** — theirs checks magic bytes, size, folder and an allowlist over `git ls-files`
  (`tools/ci/check_no_game_data.py:20-96`, wired at `check.yml:31-32`). Our `.github/workflows/ci.yml:16-25` is a
  filename regex, `tools/ci/check_invariants.py:43-49` never runs in CI, and `release.yml` has no guard before
  packaging: a renamed dump or a root-level `foo.bdat` would ship today. For a GPL-3.0 project that must never
  distribute Nintendo data, this is the highest-value non-code item in the audit.
* **Run the tests we already have** — our 108 `tools/tests` tests and 77 launcher `#[test]`s run in no workflow, and
  `CONTRIBUTING.md` never mentions them. Their PR job runs `unittest discover` + `cargo test` with a 31-group
  known-failures file, docs-only skip, SHA-pinned actions and `permissions: read`.
* **A CMake/ctest PR gate** — ours only greps and builds `npm` on a PR; everything compiles only on a `v*` tag.
* **Code caves into NSO segment page padding** — theirs grows `.text` into padding with a boundary guard and two tests
  (`exefs_patch.py:487-501`); ours raises, and our own test pins the strictness, so IPS caves into padding are rejected.
* **An HCPS regression test** — a 73-line synthetic-HCPS fixture guards the SLCT-drift bug class that cost us the
  17,583 → 28,785 extraction work; our `tools/tests/` has 0 `hcps` hits.
* **Housekeeping found on the way:** our `tools/build/*.ps1` are XC2-era and reference a non-existent `xc2/` tree, so
  the documented local Windows package path is dead and the CI-built Windows package has not been re-tested.

---

## 5. Send — ranked

### 5.1 The three that are clearly worth their time

1. **The Intel pipeline-cache line — withdrawn.** Their `nvn_pipeline.cpp:243` still returns `vendor_id != 0x8086u`, and
   the cost is real (nothing is written, while `prepare.state` records `complete: 1`, so every launch starts from an
   empty cache). But the *reason* for the exclusion is a fault inside `igvk64.dll`'s `vkGetPipelineCacheData` on the
   Windows Intel driver, and the exclusion was introduced together with the non-persisted pipeline-library cache and
   the `shared_mutex` around compile vs read — both of which their tree already has. An earlier draft of this audit
   claimed the fault "needs a preparation-sized cache"; that was inferred and is wrong, and it has been corrected in
   our own code comment and `keys.tsv` row too. Do not send a bare gate removal: it is a one-line diff that may
   re-open a Windows-driver fault we cannot test here. Reopen only with a root cause, and then the patch is the
   guard, not the gate.

2. **`tex_release` owner/borrower accounting.** They are closer than the area report first said — `TexGpu::refs` exists
   (`nvn_gpu_texture.cpp:87`, `:728`, `:2541`) — but there is no `released` flag, no owner count and no borrower list, so
   a texture the game finalized while its pool entry still points at it re-acquires a *live* image and nothing releases it
   (`nvn_gpu.cpp:1458-1471`). Frame this as lifetime hardening, not "you have a leak": #174 is metrist38's tracker, not
   theirs.
3. **`verify_cache.py`.** Their extractor and their cache disagree by inspection and nothing tells them. Our
   `tools/shader/cache/verify_cache.py` prints extracted vs installed, `--stage` writes the missing pairs in the
   `spirv_harness --batch` layout, `--validate` runs `spirv-val`, and it exits 1 on disagreement. That is the mechanical
   path from 89 % to 100 %.

### 5.2 GPU/feature work that is portable to their tree

TAAU LDR pipeline + direct write to the reconstruction output (`taau.cpp:123-137`, `:162-166`, `:195-199`,
`api_dlss_replay.cpp:884-921`) and the 10×10 shared-tile separable-Gaussian TAAU shaders (`gen_taau_shaders.py:112-160`) —
their TAAU is the fallback for every Intel/AMD user; our Iris Xe measurement is +3.8 fps and half the history bandwidth.
Then: frame-gen ring 3/4 slots, FSR context `wait_idle()` before destroy, reconstruction output extent from the real
texture extent, `dynamic_rendering_local_read` colour-feedback barriers, `provoking_vertex` LAST, `NVNsync` armed at
submit, per-instance divisor > 1, `NMin/NMax/NClamp`, pointer-write tracking through phi/select/copy/call, prewarm/GPL
fault switches.

### 5.3 Win32/game-side items where we are simply ahead

Batch write-watch protection (theirs is one `VirtualProtect` per page); host-import memory-type scoring; releasing pool
imports before the guest unmaps; 3D render-target depth slices (`depth >> level`, `image_2d_view_of_3d`, `X8_D24`);
`bf3.ard`/add-on replace-only mod overlay (they handle only `bf2.*`); the mods app-id typo; our config/doc checker suite;
our bug-report bundler; our release automation.

### 5.4 Cross-references, not patches — and one thing to *report*

* **XC3 `main` hook sites.** Our 13 sites are the right *data* for the same build id, but they do nothing without our
  handlers, and their own main-relative offsets are a different set (69 of theirs, none of ours — e.g. frame boundary
  `0xb8eaa0` vs our `0x148d400`). Send it as "here is what we found, and here are the handlers each site needs", not as
  "this turns your features on".
* **RGBX `DST_ALPHA`.** Their `nvn_replay.cpp:4282-4294` is the same substitution we made in `6c36d39` and reverted in
  `5d9cdd0` after it made most particles disappear; the predicate and the four blend factors match. But our evidence was
  one unmeasured observation, our "the console reads spare alpha" explanation is dubious, and the same evening we logged
  an unrelated half-rate particle bug. So: **ask for a frame-matched particle A/B and a config key to turn it off** —
  not "this is broken". Their commit has a synthetic test but no escape key.
* **`R_AARCH64_TLSDESC`.** Absent from their `loader/module.cpp` (no case; `default:` at `:435` counts `unhandled`) and
  their 7-module build does load `subsdk1`, so the reloc is left unrelocated. But "their DLSS needs it" is **wrong** —
  both trees document that the console DLSS modules never run, and their DLSS is measured working. Mention as small
  hardening; do not claim a bug.
* **Switch 2 handheld 1080p.** Their `am.cpp:283-286` / `vi_nv.cpp:133-135` return 720p where ours answer 1080p on
  NS2, but their shipped config pins docked + 1920×1080 and the `[am] resolution` override wins, and our black picture
  also needed three replay fixes they lack. Their handheld path is *untested*, not proven broken — mention, do not report.
* **Give-backs they should already have:** the shared-memory clock publication and the AudRen drop gating (both taken
  here from the `metrist38` line — their `AudioRenderSystem.h:209` still gates the drop-reset on a performance manager
  and drops on the estimate alone), `[log] repeat_limit`, `gpu_diag`, the watchdog's boot threshold and stale-report
  clearing, fiber dumps, and the P-core-before-cpu0-trim scheduling fix.
* **Their `[xc3]` config table documents XC2 features.** Twelve rows (`party_switch`, `nav_*`, `voice_*`) advertise
  Pyra/Mythra chapter-2 switches and `bf2savefile.sav` under XC3, point at `.cpp` files that do not exist, and are no-ops
  in `xc3_noop_features.cpp`. Worth a heads-up as documentation hygiene.

---

## 6. Ruled out — do not spend time here

| Item | Why not |
|---|---|
| `[nvn] live_translate` (335 lines, `nvn_live_translate.cpp`) | Windows-shaped (`CreateProcessW`, SEH) and it writes into our **complete, append-only** cache during play, where we have zero misses on our routes. Their own cache is ~89 %, which is why they need it |
| `tools/shader/cache/extract_xc3.py` | The same corpus by another route, and the shared parser is byte-identical; our `ard_index` already handles zstd and our `programs.bin` matches theirs at 18,111. Their `649ede2` even *drops* zstd records we keep |
| `config/pipeline_keys.seed` (4.9 MB binary) | Their `NXPKEYS2` record layout is incompatible with our `NXPKEYS3`, and we deliberately do not ship game-derived data; our prepare is programs-based. Generate our own seed after §2.1, not theirs |
| `[xc3] party_switch` / `nav_*` / `voice_*` overlays | Disarmed stubs: `xc3_noop_features.cpp` no-ops every entry point, `xc3_party_logic.h` is unwired logic carrying XC2 party ids, `sites-main.txt` is empty and every `arm_*` sits behind `XC3_ARM_XC3_MAIN_SITES`. Making them real needs re-derived GameApplet/TargetManager/HUD addresses, not a port |
| Their `xc3_boot.cpp` (4,312 lines) | Mostly a renamed XC2-era harness, dead for the binary their profile lifts. Nothing to take wholesale; the few real defaults (`eed93d0`'s async-replay defaults) we already have unconditionally |
| `gpl_async` / `CmdLock` | `gpl_async` ≡ our `async_pipelines`; their `CmdLock` spinlock vs mutex is a non-issue because both `begin_record` paths are lock-free |
| Their replay CPU micro-optimisations (`FsScaleMeta`, support-buffer key, `BoundDynState`) | Noise on a GPU-bound iGPU |
| XeSS | It does not exist in **either** tree — only the enum and a `xess_dll` key. Nothing to port |
| Their docs set | Coherent for Windows, but adapting it is a rewrite, not a port. The one exception worth reading is `docs/INVARIANTS.md`, which we should diff against ours |
| The whole platform layer | Excluded by the audit's scope, and their tree has no `runtime/src/os` at all. It is also the bulk of the raw churn |
| Battle detection (unmerged PR #52, `50a671b`) | The *mechanism* is interesting — a 24-entry BC7 HUD-texture hash table with 6/1 hysteresis polled every 500 ms through `texture_find_by_hash`, gating `confirm_swap()`. But the hash list is empirical from two zones, it gives up to 0.5 s of wrong **input** mapping per transition, and it fails open. Our watcher already scans at 1 Hz with the same probe, so taking it means a `LivePadConfig` override plus re-derived data; it belongs on the shelf until someone wants it |

---

## 7. Experiment queue

1. **Does a one-shot render-to-texture lose draws on our build?** One scene that reaches a menu/probe target with
   `async_pipelines` on; watch for a target drawn once and never again. Settles §2.4 and possibly our particle note.
2. **Is the XFB-key fix measurable here?** Build with the FS dropped from `key.xfb` on our TSV/Colony 9-equivalent
   cutscene; count whole builds and worst frames. Expected: fewer keys, no cache change.
3. **Does XC3 read its save-screen picture from pool memory?** One save + one log pass. Settles the CPU-readable RT
   work (investigate → take or drop).
4. **`render_scale_min_width = 330` A/B** on a scaled-quality run in a rocky area: the fine-line artefact gone?
5. **Particle-heavy A/B of the RGBX `DST_ALPHA` remap** — this is what we ask *them* for, so run it ourselves first;
   if it reproduces our 2026-12-12 result, the message to them is much stronger.
6. **`[hdr] mode = native` after the tone-map bundle** — one HUD-and-sky screenshot at paper white; then the
   `feedback_clone` format guard under the X Menu.
7. **`tex_prep_early_kb` 64 + `tex_preupload` together** on a cold first-visit area; read the texprep summary's evicted
   count and stand-in count.
8. **`lock_render_size` with `render_quality` blank** — confirm today's behaviour is "nothing", then again after a
   runtime ladder lock.

---

## 8. Coverage and method

| Area | Files compared | A (take) | B (send) | Report |
|---|---|---|---|---|
| NVN replay, pipeline keys, GPL, present | 39 files, ~9.1k lines each side | 7 | 7 | `nvn-replay.md` |
| Textures, pools, VMA, attachment scale | 18 files + `mem/`, `vk_device` | 6 | 7 | `textures-pool.md` |
| Shaders, SPIR-V, extractor, pipeline seeds | 14 files + `tools/shaders`, `tools/shader` | 7 | 6 | `shaders-pipeline.md` |
| HLE services, kernel, media, diagnostics | 82 in-scope files | 5 | 9 | `services-kernel.md` |
| XC3 game layer, lift patches, setup | `xc3/**`, `tools/setup`, `tools/lifter` | 7 | 5 | `xc3-game.md` |
| GFX extras, upscalers/HDR/FG, overlay, play UI | `gfx/extras`, `gfx/play`, `games/` | 8 | 8 | `gfx-extras.md` |
| Tooling, launcher, docs, CI, packaging | everything outside the runtime | 9 | 6 | `tooling-launcher-docs.md` |
| Reverse direction and feature matrix | 33-row matrix, all cells grepped | 6 PRs (+ unmerged branches) | — | `reverse-pr.md` |
| **Verification** | 6 take claims + 6 send claims re-read on both sides | 4 confirmed, 2 partial | 3 confirmed, 3 partial | `verify-take.md`, `verify-pr.md` |

**What verification changed.** `lock_render_size` dropped from #1 to a re-scoped M-port because our `render_quality`
default already pins the scene; the CPU-readable readback dropped to "investigate" because the XC3 save-picture
premise exists only in their comment; the XFB key item *rose* to #1 because the async path skips the affected draws,
which is worse than a stall; the prompt item was confirmed at 4 vs 10 cells; our `play.cpp` overrun was confirmed but
its size and victims were corrected; the Intel pipeline cache, `tex_release` accounting and the guard/CI items survived
intact; the main-sites, RGBX, `TLSDESC` and handheld items were all downgraded with their causal sentences removed.

**Not covered:** the platform layer (out of scope), the Android tree, and a build/run of either project — every
statement here is source-level. Items marked [agent] carry one analyst's evidence and no second read.

**Raw reports:** `docs/internal/morpheus-triage-2026-12-17/` (gitignored by `docs/internal/`, as with the 2026-12-16
upstream audit). Both trees were read-only throughout; the exports used for the comparison are
`/home/oakos/Games/Xenoblade Chronicles 3/.morph-audit/{ours,morph}` — ours `main` @ `536d8a1`, theirs `main` @ `771da7b`.

---

## 9. Backlog on our side

Everything the audit leaves open for **this** repository, ranked. The three items in §0.3 are done; this is what is
left. `[verified]` / `[agent]` as in the body; the cost is the work, not the risk, and the risk is called out where
it is not obvious.

### Wave A — small, concrete, no new design (do first)

**Status 2026-12-17: done.** Every item landed in one pass, and two of them turned out differently than the audit
expected:

* **A1** `key_labels` is now 16 rows with a `static_assert` against the published block. The overrun was real (rows
  12–15 wrote 64 bytes past the array) but latent — nothing calls the function yet.
* **A2** `render_scale_min_width` defaults to 330.
* **A3** — **resolved as a negative measurement, not a port.** The audit's premise was that our setup never runs the
  stencil-sampler retype; measuring it showed the retype has nothing to do: the prologue, the field rotation, the
  menus, the cutscenes and the Wine run logged **zero** `ds_debug:` lines, so XC3 does not bind a stencil-plane float
  sampler on any route we have. The docs now give the XC3 command instead of the XC2 one, and say so; the real fix
  (retype at draw time like `uint_tex_patch`) moves to Wave B if a later area ever reports one.
* **A4** the `lock_render_size` row now names `play.cpp` and says what the key actually does (a preset hint, no runtime
  ladder lock). The ladder lock itself is still unstarted.
* **A5** DLSS hands an out-of-range size back to the built-in upscaler.
* **A6** `video_decoder_threads = 0` means half the cores again, and `video_decoder = off` no longer falls through to
  the CPU-frame decoder; the `movies = skip` row now says it only applies to titles that use the library's own player.
* **A7** the `svc_am` case asserts the Switch 2 1080p handheld answer the runtime deliberately gives; with A3's docs and
  this, the stale-test failures are gone: `svc_am` and `gfx_nvn_prewarm` pass, leaving the 9 failures that also fail on a
  baseline build (3 documented Intel headless-capture, `crash`, `watchdog`, `os`, `gfx_nvn_dlss`, `gfx_nvn_spirv_patch`,
  `gfx_nvn_texdata`).
* **A8** the 22 dead `[xc2]` rows are out of the table (and `CONFIG.md` regenerated — 384 rows), the two live ones are
  documented as legacy, the launcher writes `[xc3] ultrawide` again and no longer offers the dead `[xc2] fps` select,
  its setup gate watches the exe this project installs, the dead XC2 `tools/build/*.ps1` island is deleted, the ini
  template no longer ships `[xc2] fps = 60`, and `MODIFICATIONS.md` / the vendored README name this project.

Two defects found while doing it, both pre-existing: the `dlss.frame_gen_dll` row of the key table had been split
across two lines with a stray control byte (inherited from the base tree — the same corruption is in their
`config/keys.tsv`), and the launcher's manifest cache key watched `xc2_boot.exe` / `xc2_rt.dll`, none of which this
project installs.

| # | Item | Why | Cost | Source |
|---|---|---|---|---|
| A1 | `play.cpp` writes `key_labels[12 + a]` (rows 12–15) into `key_labels[12][16]`, and reads it back | A 64-byte overrun onto `last_pad_kind`, `last_rumble_ns`, `vib` and the `pad_cfg_*` atomics. Latent only because nothing calls it yet. Their fix is `[16][16]` + a `static_assert` | S | §2.5 **[verified]** |
| A2 | `[gfx] render_scale_min_width` default 0 → 330 | The 320×180 AO masks scaled 1.5× put fine lines on rock and distant ground (their #44, AMD and NVIDIA) | S | §2.5 **[verified]** |
| A3 | Run the stencil-sampler retype from our XC3 setup | The portable setup never runs `patch_ds_samplers.py`; on NVIDIA `format-07753` can lose the device. Their setup runs it after prefill | S | §2.5 [agent] |
| A4 | `[upscale] lock_render_size`: fix the doc row, then decide on the runtime ladder lock | `keys.tsv`/`CONFIG.md` point at a `xc2/src/xc2_boot.cpp` that does not exist. The lock itself only bites `render_quality = console`/blank today, so the doc fix is free and the M-port waits | S (doc) / M (lock) | §2.6 **[verified]** |
| A5 | DLSS: hand an out-of-range size back to the built-in upscaler | Their #47 freeze; we log the same warning and draw anyway. 15 lines, but only reachable in the mingw/NVIDIA build | S | §2.5 **[verified]** |
| A6 | The media-key trio that lies (`movies = skip`, `video_decoder = off`, `video_decoder_threads = 0`) | All three are documented and behave as something else | S | §3 [agent] |
| A7 | `svc_am` test asserts 720p while the runtime answers 1080p on NS2 | The group fails on every run for a behaviour we chose deliberately; the test needs to move with it | S | found today |
| A8 | Doc/key hygiene: the `[xc2]` rows in `keys.tsv`/`CONFIG.md` (dead keys whose `read_by` files do not exist), `tools/build/*.ps1` still referencing a `xc2/` tree, `MODIFICATIONS.md` header still saying "Xenoblade Chronicles 2 NS2E recomp project" | Readers and `--strict`-style checks are misled; the audit's own key diff had to work around it | S | §1.2, found today |

### Wave B — needs one experiment before it is worth writing code

**Status 2026-12-17: partly done; the gates were run first.**

* **B4 — taken.** The remaining delta was exactly the pair: our `tex_prep_early_kb` was still 1024 and `tex_preupload` off,
  which their comments tie together (the old combination). Both defaults now move: 64 and on. Two independent A/B pairs on
  `dev/scripts/rotate-long.nxs` (Iris Xe) give the same direction: the load-in hitch at frame ~1338 goes 176-180 → 122-134 ms
  and the one at ~870 147-149 → 109-111 ms, with 8 hitches either way and no wall-time change (103.0/103.6 s).
* **B2 — gate answered: YES, and it is user-visible.** The save screen answered it: a `.tmb` file (172,800 B = 320x180x3) is the
  save thumbnail, the two slots imported from a Switch 1 save hold a real picture (99.9 % non-zero), and **every save this port
  has written holds `f3 f3 f3 ...` — a blank thumbnail**. So XC3 does keep a 320x180 CPU-readable render target and reads it
  straight out of pool memory; our readback ring only serves 1x1 targets, so the picture handed to the game (and to disk) is a
  fill value. **Taken and verified the same day**: `texture_is_cpu_readable_rt` (their predicate) selects the target, it keeps its
  NVN size, and the end of the submission copies level 0 into a Readback buffer and `tegra::tile_level`s it into the guest storage
  (`[nvn] cpu_readable_rt`, default on). In game the slot now draws its picture and the `.tmb` written at 03:04 is a clean 320x180
  field capture, where every save written before the change has the `f3` fill. The target turned out to be **block-linear**, not
  pitch-linear as the imported file's layout suggested — the game tiles the storage and cuts the picture on the CPU.
* **B1 — implemented and measured.** `DeferPolicy` reaches `graphics_pipeline`; the replay allows a skip only when every target
  of the pass was drawn into in one of the last two presented frames, or is the window, and stamps `Texture::drawn_present` at
  pass end only when the pass recorded a draw (so a pass whose draws were all skipped unblocks itself synchronously next frame).
  With an empty pipeline key file — the case where most keys build during play — deferred draws go 1402 → 1329 and one whole
  pipeline is built at the draw (a one-shot target), with the same hitch profile and wall time (110.7 → 109.1 s). The narrowing
  cannot be shown to have fixed a visible artefact yet: it removes the class of loss rather than a repro.
* **B3 — closed on Linux the same day.** The blocker was two of our own bugs (a clamp rewrite the matcher did not accept, and a
  missing `g_kept` store), not the driver. Verified headlessly: a forced HDR mode on a headless swapchain gives HDR10, and the
  runtime's own capture decodes PQ and prints the nits. Details in the Windows-session section below.
* **B5, B6 — blocked.** Both need AMD hardware.

| # | Item | Gate | Cost | Source |
|---|---|---|---|---|
| B1 | `[nvn] pipe_skip` target-recency deferral | Does a draw into a one-shot target actually lose its draws on our build? (Their `DeferPolicy`/`draw_may_defer`/`note_display_size`; our gate is `frames_flowing()`, a 1.5 s window) | M–L | §2.4 [agent] |
| B2 | CPU-readable render-target writeback beyond 1×1 | Does XC3 read its save-screen picture straight from pool memory? Their comment claims it; our tree has no such mention | M | §3 [agent] |
| B3 | `[hdr] mode = native` for XC3 3.0.0 (tone-map shape + patcher registration + `feedback_clone` format guard + HUD clamp + per-frame `hdr`/`auto_exposure`/depth polarity) | A screenshot with the HUD at paper white and no device loss on the X Menu | M | §2.5 [agent] |
| B4 | `tex_prep_early_kb` 64 with `tex_preupload`, as a pair | Reconcile with the `metrist38` ports already in (§3 of the 2026-12-16 audit) — some of this cluster is already taken | M | §3 [agent] |
| B5 | `[nvn] vb_realign` (unaligned vertex streams, RDNA) | No AMD hardware here; needs an AMD report or a test rig | M | §3 [agent] |
| B6 | `[nvn] feedback_loop_hw` AMD vendor gate | Same | S | §3 [agent] |

### Wave C — compliance and process (highest value per hour, no code risk)

**Status 2026-12-17: done.**

* **C1** — `tools/ci/check_no_game_data.py` replaces the extension regex: names, folders, sizes and the first bytes of
  every tracked file (a renamed dump is caught), with `tools/ci/game_data_allow.txt` as the documented escape hatch and
  9 unit tests pinning the rules. CI runs it on the tree; both release package jobs run it against the assembled payload
  before it is archived, and `publish` runs it against the tree before a release goes out. The largest legitimate
  tracked file is the bundled CJK font (16.5 MB), so the repo cap is 24 MB; nothing needed an allowlist entry.
* **C2** — CI now has `guards`, `python-tests`, `launcher-tests` and a `runtime-build` compile gate, plus `runtime-tests`
  (informational until a runner baseline exists) driven by `tools/ci/ctest_gate.py`, which allows a documented
  known-failure list and re-runs an unexpected failure once so a timing-sensitive group cannot redden a PR. `build.sh`
  gained `CTEST_ARGS` so CI can build without running. **Running the tooling suite for the first time found two rotted
  tests**, which is the point of the item: `test_setup_link_stamp` exposed a `None` dereference in the legacy XC2 setup's
  shader step, and `test_party_logic` compiled a `xc2/tests/*.cpp` file from a tree this repository does not have (it
  is deleted). The suite is green: 128 tests, 3 skipped.
* **C3** — `tools/tests/test_shader_extract.py` builds a synthetic HCPS/SLCT container and pins that every block keeps its
  own code and stage and that the padding between blocks is never taken for code, plus the zstd payload round trip.
* **C4** — a code cave may grow a segment into its page padding (the Unburger re-translation's IPS does) but still may
  not reach the next segment; 4 tests in `tools/tests/test_exefs_patch_caves.py`, one of which keeps the plain
  in-segment path unchanged.

Found on the way: `gfx_platform.gamepad_hotplug_virtual_pad` asserts that no gamepad is connected at start, so it fails
on any machine with a controller plugged in (an 8BitDo Ultimate 2C here). It is in the known-failure list with that
reason; CI runners have no pads, so it passes there.

| # | Item | Why | Cost | Source |
|---|---|---|---|---|
| C1 | Game-data guard over `git ls-files` (magic bytes + size + folder + allowlist), wired into CI, plus a guard in `release.yml` before packaging | Today: a filename regex in one workflow, `check_invariants.py` never runs in CI, and nothing stops a renamed dump from being packaged. A GPL project that must never ship Nintendo data should not rely on a regex | S–M | §4 [agent] |
| C2 | Run the tests we already have (108 `tools/tests` + 77 launcher `#[test]`s) in CI, and add a CMake/ctest PR gate | They run in no workflow; the runtime only compiles on a `v*` tag | M | §4 [agent] |
| C3 | An HCPS regression test (synthetic SLCT table) | Guards the drift that cost the 17,583 → 28,785 extraction work | S | §4 [agent] |
| C4 | Code caves into NSO segment page padding | Their `.text`-growth fix; ours rejects, and our test pins the strictness | S | §4 [agent] |

### The Windows session (2026-12-17, B3 and the PRs)

**B3: the bundle was ported here; the blockers turned out to be ours, and it was closed on Linux afterwards.** Three things were
learned in this session, in this order.

* **Intel Iris Xe cannot do HDR output.** `HDR diag: surface offers HDR10 no, scRGB no` - the instance does have `VK_EXT_swapchain_colorspace` enabled, but Intel's Windows Vulkan driver lists only four SDR surface formats for the window even with Windows HDR on for the monitor. Intel's own forum says `VK_EXT_swapchain_colorspace` is not supported on Iris Xe parts, so this is the driver, not our probe. HDR10 output is untestable on this machine; what can be exercised is the HDR *scene* path shown as SDR.
* **The pipeline preparation crashes inside Intel's shader compiler.** The Windows runs that crashed after a key file existed faulted at `igc64.dll+0x14d3d10` (a read at a garbage address), called from `igvk64.dll` in a prewarm `vkCreateGraphicsPipelines`; the first, keyless run succeeded, which is the shape of the bug. IGCIT #551 is the same class (null read compiling geometry shaders; Mesa/AMD/NVIDIA are fine). `[nvn] compile_serial` did not help (it still faulted with one thread in the compiler), but **stripping the debug instructions from the modules does**: every cached module carries OpName and 6,758 carry OpMemberName, and the stripped modules compile. That is now `[nvn] spirv_strip_debug` (`auto` = on for Intel on Windows); with it, a full X Menu run and an SDR baseline run complete with the correct picture. This is worth keeping for the port regardless of HDR: on an Intel Windows machine the default was crash-on-second-launch.
* **The scene path seen so far is not a rendering bug of ours**: the dark world frames were incomplete pictures while the (cold) driver pipeline cache was still compiling; with a warm cache the same shots show the game normally.
* **The matcher does match the real shaders** (correction to an earlier note here): an offline probe that runs `spirv_hdr_tonemap_scene` over the whole 28,785-module SPIR-V cache matches eight modules, among them `00c06f6077aeb1be` - the NS2 tone map, whose coordinate chain is exactly `Fma(Exp2(Log2(FClamp(x * exposure, 0, 1)) * k), scale, bias)` per channel into one 3D sample. The earlier "never matches" reading came from a diagnostic build; the diagnostic's failure line was also unreliable (a plain global written by several compiler threads), which is why that build was thrown away rather than trusted.
* **B3 is closed on Linux (2026-12-17, later the same day): two of our own bugs, not the driver.** The first was the clamp
  rewrite (below). The second: our port of the bundle had lost `if (scene) g_kept.store(true)` from `hdr_tonemap_variant`, so
  `hdr_highlights_kept()` was permanently false - the window and the upscaler's output were never promoted to float16 and
  `keep_highlights` never acted, which is why the HDR output only stretched the 8-bit picture ("sRGB view + highlight
  expansion"). With both fixed, a headless forced-HDR run promotes the window and the upscaler output, presents "float16
  with the game's highlights", and the PQ capture statistics become the correct ones: the X Menu drops from 16.1% of pixels
  above paper white / 8.3% above 2x / 3.9% above 4x (a scaled picture) to 7.15% / 0.05% / 0.00% (genuine emissive
  accents), with the HUD at paper white in the false-colour map. `--gfx headless` with a forced HDR mode is an HDR10
  swapchain, so this needs no HDR display: the runtime's own capture decodes PQ and prints the nits.
* **The old reading (kept for the record): the blocker looked like the driver.** The scene matcher
  looks for GLSL.std.450 `FClamp`, but loading a module rewrites `FMin/FMax/FClamp` to `NMin/NMax/NClamp`
  (`nvn_shaders.cpp`, `fix_glsl_nan_minmax` - Maxwell returns the non-NaN operand). So the matcher matched the translated
  cache (the offline probe's 8 modules) and **never** matched at run time: with `[hdr] mode = native` the scene was treated
  as HDR while the game's own 8-bit tone map still ran, which is exactly the black picture seen on Windows - the driver
  crash was a second, separate problem that hid this one. With the matcher accepting both forms, the patch engages in play
  (`hdr: tone-map shader 00c06f6077aeb1be: HDR variant made (scene highlights ...)` plus seven more) and the forced-HDR
  picture is correct. Pinned by a ctest case that matches the NS2 tone map before and after the rewrite.
* **What still stops the old reading (kept for the record) is the Intel driver, not the patch.** With `[hdr] mode = native` the scene path makes new pipelines (promoted float16 targets, the HUD-clamp output pass), and on this machine the process dies in `igc64.dll` again (0xC0000374 / an access violation at a garbage address; the same fault as the first crash but later, once the HDR pipeline set is compiled). It is flaky rather than deterministic - the same binary sometimes runs to the end - and it still happens with `[nvn] compile_serial = 1` and with `[nvn] keep_highlights = 0`, so it is the pipeline set, not the tone-map patch. One screenshot from an HDR run that got far enough shows the scene rendering with the HDR path on before the crash, so the path itself works; there is no way to conclude it on an Iris Xe, and the machine has no other GPU. B3 needs a non-Intel Windows GPU (or a Linux compositor that offers HDR) for its final check.
### Wave D — found while doing the three fixes, not in the original audit

**Status 2026-12-17: D2 done, D1 instrumented.**

**D2 — the failing ctest groups.** Nine groups failed on every run; each was read to its failing check on a baseline build
and on this one, so none of them is a consequence of the Waves A–C work.

| group | failing check | what it is | action |
|---|---|---|---|
| `crash` | the in-process report case aborted | the report sections registered with `diag_add_report` were called with the GPU backend already torn down: `draw_ring_report()` went through `device()` and dereferenced null (`#0 device() #1 draw_ring_report() #2 diag_extra_reports()`). A freeze *before the back end exists* or *after it is gone* would have crashed the reporter instead of writing the report | **fixed**: the section returns nothing when the back end is not active |
| `os` | `write_watch_poll` with a one-page buffer answered true/1 where the test wanted false/2 | the poll was deliberately changed to Win32 `GetWriteWatch`'s reset form (return what fits, clear only those, caller continues) because the old form made the caller drop pages it had already cleared — a >16 MiB write burst (Event Theater thumbnails) lost everything past the first buffer | **test updated** to the shipped contract, including the continuation |
| `watchdog` | (a) the freeze never fired, (b) after that was fixed the heartbeat case failed | two deliberate rules: the boot window keeps the watchdog quiet until the first frame (5c95d8b), and only a presented frame is liveness — a worker heartbeat must not hide a frozen render thread (metrist38 ebd8bcb). The test ticked nothing and expected a fire, then expected `diag_progress()` to suppress one | **fixed in the runtime and the tests**: a pre-first-frame preparation that keeps moving now extends the boot window (a cold-cache preparation can run for minutes), `diag_progress()` is documented as not-liveness, and the test asserts the real rule |
| `gfx_nvn_dlss` | `history_reset_is_honoured`: `dev[0] > 0.2` | the TAAU path reached through the DLSS thunks on a headless device does not move the picture as far as the test expects after a history reset at 32x32 | **open**: needs a decision — the tiny size may be outside what the reference expects, or the reset is not honoured. Kept visible |
| `gfx_nvn_spirv_patch` | `spirv_init_outputs` produced 2 stores to the retained variable, the test wanted 1 | decoding the module: the XFB preparation zeroes the captured outputs at entry (`OpConstantNull %18`, a2a4b7d) and the retention pass then writes the same all-zero vector as a composite (`%20`, a369095); both land on the private variable, so the pair is redundant, not contradictory - `%18` and `%20` are the same bits | **test updated**: it pins the pair and asserts the last store is the null one; no runtime change (the duplicate is the hardened XFB init, not worth touching) |
| `gfx_nvn_texdata` | `failures_return_false_without_crashing`: `prepare_texture` no longer failed for BCn with `caps.bc = false` | the premise `there is no CPU decoder` is stale: the tree gained a software BCn decoder (bcdec, added for the PowerVR port), so the data comes out RGBA8 (`transcoded`, 4 B per texel) | **test updated** to expect the decode; the failure-detection cases around it (bad layouts, multisample, uninitialised object) still pass |
| `gfx_nvn_scene_clear` / `_state` / `_texture` | the headless capture rig does not present on this Intel/Mesa driver (documented in BUILD_AND_RUN) | environment | excluded in CI |

**D1 — the `present back pressure` stalls.** The one occurrence (18 000-frame rotate route, window visible, 2026-12-17
01:18) showed 1083 / 812 / 570 ms spent *inside* `present` on the render thread with `idle 0.0`, while the guest blocked
on `presents_pending`. The hitch line's breakdown named `acquire` 0.1 ms and `end/queue present` 0.2 ms, so the time was
in a part of the present path that had no timer: the frame bookkeeping, `movie_tick` (a film's picture handling, which
can wait on the decoder), or the transition/record/HUD pass. It does not reproduce now: every run since has only boot
(pipeline preparation) and load-in (textures, pool mirror) hitches, so there is nothing to bisect yet.

**Instrumented**: `present` now records `frame tick`, `movie` and `prepare` (transition, HUD handling, the present pass
record and the frame's batch take) as their own phases, and the hitch line prints them inside `present`. The next
occurrence names the culprit instead of leaving ~1.1 s unattributed. Hypothesis, to be checked against that line: a
`vkQueuePresentKHR`/compositor stall in FIFO (the display or compositor throttling) or a movie-decoder wait.

| # | Item | Notes |
|---|---|---|
| D1 | The `present back pressure` stalls: 0.6–1.1 s spent inside `present` on the render thread with `idle 0.0`, while the guest blocks on `presents_pending`. Seen on the **baseline** binary while the display was active; not reproduced when the screen was idle | Pre-existing, not a regression from these fixes. Worth one session: is it `vkAcquireNextImageKHR`, swapchain recreation, or the frame limiter? The instrumentation already names the parts (acquire 0.1 ms, end/queue present 0.2 ms, the rest unaccounted) |
| D2 | Triage the 10 failing ctest groups (3 are the documented Intel headless-capture failures; `crash`, `watchdog`, `os`, `gfx_nvn_dlss`, `gfx_nvn_spirv_patch`, `gfx_nvn_texdata`, `svc_am` are not) | Proven pre-existing by running the same groups on a baseline build. Some are stale tests (A7), some environment (`watchdog`/`os` timing, no NVIDIA for `dlss`), some may be real (`spirv_patch`, `texdata`) |
| D3 | The audit's send-side queue | Deferred by decision. One candidate left (02 mods app id); the rest need their Windows toolchain or their hardware to be defensible |

### Recommended order

Wave A in one sitting (A1–A4 are minutes each), then C1 (the guard is the single highest-value item in the whole
audit for a project like this), then B1's experiment, then D1. Wave B's M ports only after their gate passes; if a
gate fails, that is an answer too and it goes in the ruled-out list.
