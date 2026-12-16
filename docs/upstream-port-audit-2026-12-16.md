# Upstream port audit — `metrist38/fefw-recomp` v0.7.0-beta.1 against this fork

**Date:** 2026-12-16
**Scope:** `third_party/fefw-recomp` (this fork, XC3 NS2) against `metrist38/fefw-recomp` @ `d1c7ce4`
(2026-12-13, tag `v0.7.0-beta.1`), measured from `v0.2.0` (`4665954`, 2026-11-14) — the last upstream release
this fork was measured against.
**Method:** upstream cloned in full (`/tmp/fefw-upstream`, 1,054 commits since `v0.2.0`); blob-by-blob file
comparison of `runtime/src`; per-commit triage by eight independent agents, one per subsystem, each required to
verify every "LOCAL lacks it" claim by grep against LOCAL's source and to cite `file:line` on both sides.
Findings the lead re-checked in the source are marked **[verified]**; the rest are **[agent]** with the agent's
area. Nothing was built or run; the two trees were read-only throughout.
**Target hardware, which drives the ranking:** Intel Iris Xe (ADL GT2, Mesa 26.3.1, Vulkan 1.4.363, unified
memory) on Linux, with AMD RADV, NVIDIA and Android/PowerVR as secondary. XC3 is GPU-bound on the primary
machine, so a fix that changes the picture or the VRAM footprint outranks a render-thread CPU saving, and a
dGPU-only optimisation ranks below an iGPU one.

---

## 0. Executive summary — the twelve things worth doing first

| # | Action (upstream commit) | Why it matters for XC3 | Cost | Conf. |
|---|---|---|---|---|
| 1 | **Texture image borrow leak** — `83538ad`: a finalized texture that shares a live texture's image takes a counted reference that is never given back | LOCAL carries the exact pre-fix code. The image outlives its texture for as long as the guest's pool entry lives → VRAM/RAM climbs until an allocation fails (upstream: ~7 GB of 8192² shadow maps, then device lost), plus stale content on a re-used id. XC3 remakes its targets on every resolution rebuild, which is exactly this pattern. | M (~40 lines + test) | **[verified]** `nvn_gpu_texture.cpp:766-777`, `nvn_gpu.cpp:1414-1431` |
| 2 | **Texture-array copy and readback correctness** — `95e127b` (partial block extents on layered copies) and `b1bd900` (missing `gpu_written` guard + no size check before `tegra::tile`) | Silent wrong pixels in the small mips of every layered texture, and a potential out-of-bounds write into guest memory on a readback of an image the GPU never wrote. | S (~15 lines) | [agent] textures |
| 3 | **`[nvn] compute_shadows = auto` — off on unified-memory GPUs** (`5dfc016`) | LOCAL hard-defaults it on for every GPU. On an iGPU the pool mirror is already disabled (`mirror_cap` → 0), so *every* compute binding takes the shadow path: up to 16 MiB copied in and out per dispatch for a copy between two views of the same system RAM. Pure overhead on the primary machine. | S (~10 lines) | **[verified]** `nvn_replay.cpp:2893` + `nvn_mirror_cap.h` |
| 4 | **Host-import memory-type scoring** (`0ac03d1`, `nvn_vendor_policy.h`) | LOCAL picks the *lowest set bit* of `VkMemoryHostPointerPropertiesEXT::memoryTypeBits` for every pool import. Upstream scores `HOST_CACHED`/`HOST_COHERENT` and penalises AMD's `DEVICE_UNCACHED`. The game's pools come in this way, so an uncached pick makes all GPU pool reads crawl — an un-diagnosed cost that fits "iGPU is slower than its fill rate says". | S (header + 10 lines) | **[verified]** `nvn_gpu_pool.cpp:172-173` |
| 5 | **Tracked dispatch barriers** (`d4e3410` + `10e0b76` + `a7df953`) | LOCAL records a full `ALL_COMMANDS→ALL_COMMANDS` memory barrier **after every dispatch**, then `invalidate_bound_state()` + `g_dirty = kAllDirty`. Independent dispatches can never overlap on the GPU, and every following draw rebinds everything. | M | **[verified]** `nvn_replay.cpp:7003-7007` |
| 6 | **`CmdLock`** (`1105d68`): a spinlock instead of `std::mutex` on the command buffer | LOCAL takes `CommandBuffer::lock` (a `std::mutex`) for every recorded command — 39 `unique_lock<std::mutex>` sites in `api_cmd_work.cpp` alone, at ~45k commands/frame by LOCAL's own comment. Upstream measured 3.9% of the main thread for the same pattern. | S (~40 lines) | **[verified]** `nvn_cmd.h:289`, 39 sites |
| 7 | **Fixed-function alpha test as a fragment variant** (`a19248d` + `34de7be` + `7a18653` + `2c6bd09`) | LOCAL decodes the NVN alpha state and throws it away: `nvn_replay.cpp:4422` logs "alpha test is enabled by the game: not implemented (needs a shader variant)", and the translator harness hard-codes `AlphaTestOp.Always` (`StaticGpuAccessor.cs:245-248`), so every cached module has it off. If XC3 uses it (foliage/fur are the usual cases), whole draws render un-cutout — opaque leaves, solid fur cards. | M | **[verified]** local warning + harness constant |
| 8 | **Per-draw GPU breadcrumbs** (`nvn_checkpoints.cpp`, `6801ad0`, `05ee95e`, `dc6aab6`) | XC3's worst failure mode is "device lost / black screen with no name". LOCAL has only three coarse `cmd_checkpoint` sites and no AMD path. **This machine's ANV exposes `VK_AMD_buffer_marker`** (verified with `vulkaninfo`), so upstream's marker path works on Intel: the report can name the pass *and the draw* that killed the device. | M | **[verified]** extension present; [agent] diag-ui |
| 9 | **Shared-memory clock is published pre-fix** (`b66e698`, `684660b`, `ef97984`) | LOCAL writes `ContinuousAdjustmentTimePoint{multiplier=1, offset=tick0_ns}` (`services/time.cpp:245-251`), i.e. an SDK reader lands on the raw counter instead of the corrected steady clock: wrong in-game time/date. The date is never refreshed when the host clock moves, so a laptop that suspends and resumes shows a stale date until restart (TSC and `CLOCK_MONOTONIC_RAW` freeze; `CLOCK_REALTIME` jumps). | S–M | [agent] mem-kernel; local lines re-read |
| 10 | **AudRen voice drops on the console estimate alone** (`45c9c80`) | LOCAL resets the drop state only when a performance manager exists (it does not for XC3), so `if (_voiceDropEnabled)` drops voices whenever the *estimate* says the DSP is behind — audio thinning under load. Upstream drops only when the host DSP really is behind, and logs the percentage. | S | [agent] services |
| 11 | **4K first-visit texture prep** (`523706b` promise-keeping eviction + `be942fd`/`361b310` early start + `tex_prep_mb` 1024 + stand-in sizes) | LOCAL is at upstream's **pre-2026-11-11** texprep state: `tex_prep_mb` 512, `tex_prep_early_kb` 1024 (upstream 64), a hard-coded 5 s wait in `take()`, promised results evicted by `schedule_locked`, `standin_full_px` 256 (upstream 64 — upstream's own note: "256 put 5 to 10 s of transcoding into one frame"). XC3 at 4K on a cold area is exactly the load-in this bundle targets. | M | [agent] textures |
| 12 | **Diagnostics cheapies** — present counting (`16da634`), boot watchdog threshold (`5c95d8b`), memory in freeze dumps (`12c357c`), freeze-report clearing (`ebd8bcb`), first-Vulkan-failure tracker (`gpu_diag.cpp`) | LOCAL counts a present before checking the result, so a black window reports 60 fps — precisely the "60 fps but black" report. A slow first run writes a false `_freeze.txt`; a recovered freeze leaves a stale one attached as evidence; a freeze dump has no memory section, so OOM looks like a deadlock. | S each | [agent] diag-ui; present count re-read |

Ordering note: 1–4 are the ones I would take in one sitting. 5–8 are the next week's work. 9–12 are "while you
are in there" items — each is small and each removes a class of wrong report.

**Implementation status (2026-12-16).** Wave 1 is in the tree and builds: §2.1 (`83538ad`), §2.2/§2.3
(`95e127b`, `b1bd900`), §2.10 (`f6cb60e`), §3.2 (`0ac03d1`), §3.5 (`1105d68`), §3.7
(`9a02cd1`/`676819f`/`ff5d0b1`), §3.8 (`6bea9fd`), and from §5 the present counting (`16da634`) and
`[log] repeat_limit` (`ab56dd1`/`efc9a79`). Wave 2 followed: §2.7 (`b66e698`, `684660b`), §2.8 (`45c9c80`),
§2.9 (`bf6f3c0`), and the safe half of §3.9 (`523706b`'s promise-keeping, `tex_prep_mb` 1024, `standin_full_px` 64).
Each carries the upstream hash in a comment at the changed site and an entry in
`third_party/fefw-recomp/MODIFICATIONS.md`.

**How far the runs go.** The scripted field/menu rotation (`dev/scripts/rotate-long.nxs`, 3300-frame window,
Iris Xe, Mesa 26.3.1) builds, passes and produces steady frame times, and it exercises the GPU-side ports (texture
upload/readback, pool imports, compute shadows, VMA). It does **not** exercise audio (no renderer is opened before
a cutscene), the clock publication (nothing reads the shared-memory clock on this route) or the teardown path (the
scripted exits skip `nxrt::shutdown()`), so §2.7–§2.9 are built and reviewed but not yet observed in play; the
`OpenAudioRenderer ... voice drop` line and one cutscene are what would confirm §2.8.

**What the runs then ruled out.** The same route settled four of the open questions in the opposite direction to
the guess:

- **§2.5 alpha test — not taken.** The game never enables the NVN alpha test: 0 non-`ALWAYS` states in a full run,
  so the warning at `nvn_replay.cpp:4422` never fires and no cached module needs the variant.
- **§3.6 incremental `GraphicsKey` — not taken.** `nvn.rstats` puts `key + lookup` at **0.29 us/draw** (830 keys a
  frame, 0.24 ms of a ~20 ms frame), below the 0.5 us/draw the plan set as the threshold.
- **§3.3 tracked dispatch barriers / §3.4 scoped memory barriers — not taken.** The scene issues **1 dispatch per
  frame** against ~150 memory barriers and ~1,600 draws; two barriers around one dispatch is not where the cost
  is. The barrier work would need a compute-heavy scene to justify itself.
- **§3.1 `compute_shadows` auto — reverted.** With the copies off the long run measured **22.88 ms** mean against
  **22.61/22.64 ms** with them on, i.e. the copies pay slightly even on unified memory (the pools are
  `VK_EXT_external_memory_host` imports). A 550-frame route first suggested a 12 % difference in the other
  direction; it did not reproduce, which is why `dev/scripts/rotate-long.nxs` exists. The default stays `true`.

**The device-loss hunt (same day, not an upstream item).** A 16 GB-cap run produced a real `i915` GPU hang, which the new
per-draw GPU markers (ported from `6801ad0`/`05ee95e`, `VK_AMD_buffer_marker`, ANV included) named as one draw at frame 1836.
Bisecting by `[nvn] skip_shaders`, `lean_draws`, `push_uniforms` and a forced full push showed the cause is this fork's own
`lean_draws` **delta-push** shortcut, not the shader: skipping "unchanged" set-0 bindings left a stale descriptor and the driver
hung on it. The delta is now `[nvn] lean_push_delta`, default off, with the missing invalidation still to be found; two full
rotation runs at the 16 GB cap pass with no device loss. The same work added §5's first-Vulkan-failure tracker (`6801ad0`), the
`host memory` dump section (`12c357c`) and this fork's own `[gfx] exit_on_device_lost`; the per-draw markers are now **off** by default,
being a diagnostic that costs a GPU command inside every render pass. Recorded in `MODIFICATIONS.md`. §1.1's file counts predate
`runtime/src/diag/gpu_diag.cpp`: with it the tree is 464 files, 68 of them only here.

**Wave 3, on this hardware.** §4.7's reserved sampler (`ba21f5b`) is in, as are two diagnostics from §5 (`5c95d8b`'s boot window,
`ebd8bcb`'s stale-report clearing). The rest of §4 cannot be judged here: §4.2 (`astc_bc`) only applies where a transcode happens
(NVIDIA, no native ASTC), §4.4's RADV frame-generation fix needs AMD, and §4.5's Streamline vendor gate needs a bare-instance probe
plus a Windows run - all three stay documented rather than shipped unverified. §4.7's compute-side int retype is left out: nothing in
the corpus or the runs shows XC3 needs it, and patching compute modules would trade a real risk for a speculative gain.

**Later the same day.** §2.11 (`4320645`), §2.12 (`fb8155a`) and §2.6 (`ebdb5a1`) are in as well, and §2.4 was checked and
left out: no run here ever logged the BC5 cache-gone message, and the BC7 cache is not populated on this machine, so the path is
unproven for this title.

Still open below: §3.9's other half (early start + `tex_async`), the §3.11 small CPU items, the §5 diagnostics leftovers,
§3.10's free split-submission A/B, and everything in §4 that needs other hardware.

---

## 1. How this was measured, and what the diff actually is

### 1.1 The numbers

| | local | upstream `d1c7ce4` |
|---|---|---|
| files in `runtime/src` | **463** | **442** |
| common files | 396 | 396 |
| byte-identical | **215** | 215 |
| different | **181** | 181 |
| only here / only there | **67 / 46** | — |
| documented config keys | 413 | 519 (210 upstream-only) |
| test `.cpp` files | 170 | 180 |

`UPSTREAM.md` recorded 238/158/29/43 at 2026-11-30; the lines have drifted apart slightly (identical down 23,
different up 23, only-local more than doubled). It also records "v0.2.0: 394 files in `runtime/src`"; the tag
itself has **415** — a counting slip, not a fork fact. Total divergence between the two trees in `runtime/src` is
**59,623 changed lines** across those 181 files; the ten worst are `nvn_replay.cpp` (9,086), `nvn_gpu_pool.cpp`
(4,073), `play_ui.cpp` (2,941), `nvn_gpu_texture.cpp` (2,858), `nvn_pipeline.cpp` (2,591),
`nvn_spirv_patch.cpp` (1,863), `taau_shaders.inc` (1,845), `fs_romfs.cpp` (1,757), `extras_shaders.inc` (1,689),
`overlay.cpp` (1,681).

`nvn_replay.cpp` is 9,135 lines here against 7,723 upstream (4,763 at `v0.2.0`). **No upstream hunk in the big
replay file applies textually.** Everything below is therefore judged by *mechanism*, not by patch
applicability, and each item is labelled with how it would land.

### 1.2 The corpus that was triaged

- 1,054 commits upstream since `v0.2.0`; **431 touch `runtime/src`**, 338 of them non-merge.
- 46 upstream-only files, 18,312 lines — of which 9,409 are the GPU ASTC transcoder and its checked-in
  SPIR-V, 1,328 is the Windows haptics stack, 755 the command-recording worker, 732 the DLL mod loader.
- 210 upstream-only documented config keys: 75 `[nvn]`, 39 `[fefw]`, 34 `[gfx]`, 18 `[hdr]`, 8 `[dlss]`,
  6 `[diag]`/`[prof]`, 3 each `[display]`/`[fs]`/`[kernel]`/`[mouse]`, 2 each `[log]`/`[sched]`, and nine
  single keys. Section counts are exact (both `CONFIG.md` key tables were parsed); see appendix C.
- Eight areas, **239 scored items**: PORT 60, PORT-PARTIAL 55, ALREADY-HAVE 29, SUPERSEDED 8,
  NOT-APPLICABLE 71, INVESTIGATE 16.

### 1.3 The three port modes

Every recommendation names one:

- **Drop-in** — a self-contained new file or an isolated fix in code that does not otherwise differ
  (e.g. `nvn_checkpoints.cpp`, `nvn_vendor_policy.h`, a `region_destroy` hunk). Hours.
- **Adapt** — the same function exists on both sides but LOCAL's surroundings differ; the idea travels, the
  patch does not (e.g. dispatch barriers in a 9,135-line replay). A day.
- **Re-implement** — LOCAL's architecture differs enough that only the design is reusable (e.g. residency,
  the replay worker). Days, and only for high value.

### 1.4 Corrections this audit makes to the project's own records

1. **`layout_cache` *is* here.** `UPSTREAM.md` credits LOCAL with porting it (`916068c`), and the code agrees —
   under another name: `pl_cache`, a 64-entry direct-mapped render-thread cache in front of `prog_layout`'s
   mutex + `std::map` (`nvn_replay.cpp:5296-5308`, with the comment "avoids mutex + map on shader switches").
   Upstream uses 256 slots. A grep for `layout_cache` alone reports zero hits, which is how an agent first
   mis-filed it; the symbol is the evidence, not the upstream key name.
2. **`MODIFICATIONS.md` has no row for any `metrist38` commit.** Of the three ports named in `UPSTREAM.md`,
   `layout_cache` and `TlCounts` are present in code (`pl_cache`; `include/nxrt/tl_counts.h`), but the third —
   the `opt.py` register-localisation experiment — cannot be verified here: `third_party/nxrecomp` in this
   checkout is a later recompiler generation with no `opt.py` at all, so that claim belongs to the older
   `nxrecomp` line and is stale rather than missing. The change log records only leitoga and MorpheusCode ports
   either way; if this audit's items are taken, each needs its `MODIFICATIONS.md` row with the upstream hash —
   that is the file GPL-3.0 §5(a) notice depends on.
3. **The divergence table in `UPSTREAM.md` needs a refresh** to the numbers in §1.1 before any sync attempt, as
   that file itself asks.
4. **`nvn_shaders.h:231-234` is misleading**: it says the alpha test is "baked into the shader from the graphics
   state". It is not — the translator harness hard-codes `AlphaTestOp.Always`, and the replay's own warning says
   the opposite. Anyone reading that comment will conclude the feature exists.

---

## 2. Tier 1 — correctness: wrong picture, crash, leak

### 2.1 Texture image borrow leak — `83538ad` **[verified present]**

Upstream: a finalized texture whose pool entry stays registered is still drawn through the image of a live
texture on the same storage. It took a *counted* reference to that image after its own release had run, so
nothing ever gave the reference back: the image outlived the live texture for as long as the stale entry did
(issue #174: 8192² shadow maps remade over the same storage, ~7 GB on an 8 GB card, allocation failures, device
lost). The fix makes the released texture a *borrower*: `TexGpu::owners` counts unreleased holders,
`borrowers` holds the rest, and the last owner's release takes the image from every borrower; a borrower with
nothing else holding it is dropped by the next `tex_or_null`.

LOCAL: same algorithm, pre-fix.

```cpp
// nvn_gpu_texture.cpp:766-777 (LOCAL)
if (Ref<Texture> alias = texture_registry_find_alias(t)) {
    TexGpu* ag = alias->gpu;
    if (ag && !ag->failed) { t->gpu = ag; ++ag->refs; ... }
}
// nvn_gpu.cpp:1414-1431 (LOCAL), release_texture_gpu:
if (!x->destroyed.load() || !x->gpu) return;
TexGpu* img = x->gpu; x->gpu = nullptr; pool_texture_remade(x); destroy_texture_gpu(img);
```

There is no `released` flag, no owner count and no borrower list. A texture that the game finalized but whose
pool entry still points at it can therefore re-acquire the image of a newer texture on the same storage and
never release it. XC3's resolution-rebuild stage machine (`MODIFICATIONS.md`, 2026-12-08 rows) remakes render
targets over the same storage repeatedly — the same shape as #174.

**Landing:** `nvn_core.h` (`released` flag), `nvn_gpu_texture.cpp` (`TexGpu::owners`/`borrowers`, `tex_release`,
`tex_or_null`), `nvn_gpu.cpp` (`release_texture_gpu`), `nvn_gpu_internal.h`; the upstream test
(`test_nvn_shaderint.cpp`) ports to LOCAL's `runtime/tests/gfx/`.
**Cost** M, **risk** medium (lifetime bookkeeping — take the upstream test), **measurement** beforehand:
`nvn.textures_live` + `nvn.textures` gauges over 10 minutes with two resolution-scale changes; a monotonic climb
confirms the leak is live in XC3 today.

### 2.2 Compressed texture-array copies lose the last block column — `95e127b` [agent: textures]

Upstream: a copy of a compressed texture array was described as one multi-layer region per level spanning the
full extent, so partial block extents on the small mips dropped the final block column. LOCAL has the same
construction at `nvn_gpu_texture.cpp:2193-2195` and the same in `download_texture` (`:3018-3021`). XC3 uses
texture arrays for everything layered (terrain, shadows, effect sheets), and the bug is exactly where mips get
small. **Landing:** those two sites. **Cost** S (~8 lines), **risk** low.

### 2.3 `download_texture` reads back images the GPU never wrote, and can write out of bounds — `b1bd900` [agent: textures]

Upstream added the `gpu_written` check the comment already promises and a size guard before `tegra::tile`.
LOCAL's comment at `nvn_gpu_texture.cpp:2989-2991` claims the check; the code at `:2994-3005` does not do it, so
`nvnTextureReadTexels`/`InvalidateTexels` do a full `finish()` plus readback for images that were never written
(a GPU sync per call), and `tegra::tile` at `:3033` is reached without a size check. **Cost** S, **risk** low.

### 2.4 A texture whose BC7 cache entry is gone fails *black* — `0a216d4` [agent: textures]

Upstream remakes a BC5 image when it is rewritten with uncached ASTC content and keeps the flags. LOCAL fails at
`nvn_texdata.cpp:704` ("the image is BC5 but its cache entry is gone") and then `nvn_gpu_texture.cpp:2160-2172`
clears the image — a black texture with a log line only. LOCAL has no generic remake-on-format-change at all.
**Cost** M, **risk** medium; **gate** on the measurement in §7 (count `.bc7` entries whose header says BC5, and
grep the log for the message).

### 2.5 The alpha test is decoded, then dropped — `a19248d`/`34de7be`/`7a18653`/`2c6bd09` **[verified present]**

Upstream implements NVN's fixed-function alpha test as a fragment-shader variant: `spirv_alpha_test` inserts a
load of output 0's alpha, a compare against a reference and `OpKill` before each return of the entry point; the
pipeline key carries `alpha_func`, and the reference is a **fragment push constant** (putting the value in the
key made 53 draws defer while the game swept it 1→0 in a dissolve). A derived `alpha_layout` adds the 4-byte
range, and `resolve_stage_modules` picks the variant per draw.

LOCAL:

```cpp
// nvn_replay.cpp:4422
if (S.color.alpha_test != 0 && S.color.alpha_test != NVN_ALPHA_FUNC_ALWAYS)
    log_once("alpha-test", "alpha test is enabled by the game: not implemented (needs a shader variant)");
```

`S.alpha_ref` is stored (`nvn_replay.cpp:8185`, `Op::SetAlphaRef`) and read only by the draw-state trace line
(`:5544`) — never by a shader. Every module in the cached corpus was translated with the test off.

Two integration facts decide the effort: LOCAL already has the variant machinery (`hdr_fragment_module`,
`no_output_module`, `dual_source_module`, `producer_module`) and a push-constant range for generated stages
(`ProgLayout::push_stages`/`push_bytes`). Upstream's `alpha_layout` *gives up* when a program already uses push
constants (`if (base.push_bytes || base.alpha_push) return &base;`); LOCAL should instead place the alpha range
at a higher offset, or its programs with generated push constants keep the unimplemented behaviour.

**Cost** M (one day), **risk** medium, **gate** on the measurement in §7 (count non-ALWAYS alpha states per
frame over 10 minutes of a wooded area and a fur cutscene — the corpus scan cannot answer it because no recorded
XC3 run reaches gameplay draws).

### 2.6 `DescriptorBinding::written` misses pointers that travel — `ebdb5a1` [agent: shaders]

Upstream follows `OpPhi`, `OpSelect`, `OpCopyMemory`, `OpImageTexelPointer` and pointer arguments through
function calls when deciding whether a storage buffer is ever written. LOCAL does follow chains, copies and
texel pointers — `OpAccessChain`/`OpPtrAccessChain`, `OpCopyObject` and `OpImageTexelPointer` all feed
`ptr_root`, followed up to 64 hops (`nvn_shaders.cpp:416-500, 541-548`) — but it has no case for `OpPhi`,
`OpSelect`, `OpCopyMemory` or a pointer passed as a function argument. A buffer written only through a selected
pointer or a helper function is therefore classified read-only, and with `pool_mirror` on it is served from the
stale device-local copy — a wrong picture, silently. On the primary machine this is latent (mirror is off on
iGPUs); on NVIDIA/AMD dGPUs it is live. **Cost** S–M, **risk** low.

### 2.7 The shared-memory clock — `b66e698`, `684660b`, `ef97984` [agent: mem-kernel, lines re-read]

LOCAL publishes `Adjust{clock_offset = tick0_ns, multiplier = 1, divisor_log2 = 0}`
(`services/time.cpp:245-251`) and only rewrites the shared block when the guest changes something. Upstream
publishes the corrected steady clock and refreshes the contexts when the host clock moves. Two consequences:
the SDK's shared-memory reader lands on the raw tick rather than `steady_total_ns()` (wrong in-game time), and
after a suspend/resume or an NTP step the in-game date stays stale until restart — on native Linux, not only
under Wine. `ef97984` also adds `kernel::with_shared_memory_host`, a host-side lock against `UnmapSharedMemory`;
LOCAL has no such guard and its HID sampler thread writes the whole Npad block through the shared mapping every
5 ms (`services/hid.cpp:664-669`), so an unmap racing that write is an unclaimed fault.
**Cost** S–M, **risk** low; take the clock first (visible, testable), the lock second.

### 2.8 AudRen drops voices on the estimate — `45c9c80` [agent: services]

LOCAL's `AudioRenderSystem.h:209-213` resets the drop state only inside `if (_performanceManager != nullptr)`
(absent for XC3), and `:235` drops whenever `_voiceDropEnabled`. Upstream drops only when the host DSP is
genuinely behind and logs `voice drop %s`. **Cost** S. **Gate:** add upstream's log line to LOCAL's
`OpenAudioRenderer` summary and play one busy cutscene — the line also answers whether XC3 enables dropping at
all.

### 2.9 Workers survive a failed init — `bf6f3c0` [agent: mem-kernel]

LOCAL's `core/runtime.cpp:85-88` sets `ok = false` when `mem::init()` fails and then starts `svc_init`, the
starvation guard, memguard, watchdog, hitch timer and sampler anyway (`:89-108`); `shutdown()` returns early on `!g_up`
(`:143`), so those threads outlive the failed init and turn a clean error into a crash or hang. **Cost** S.

### 2.10 Frame generation rings are one slot short — `f6cb60e` [verified: 2-slot rings]

Upstream moved the framegen rings from 2 to 3 slots to match the maximum `[gfx] frames_in_flight` (3). LOCAL
still has `Pair pair[2]` (`gfx/extras/framegen.cpp:82`) and `TrackedImage bb[2]` (`gfx/nvn/nvn_framegen.cpp:19`)
with `cur ^= 1`, while `vk_renderer.cpp:670-678` clamps `frames_in_flight` to **1..3** and honours the config.
With FG on and `[gfx] frames_in_flight = 3`, the CPU recycles a depth/motion image the GPU may still read.
**Cost** S (3 lines × 2 files), **risk** low, **probability** low (default is 2) — take it as insurance.

### 2.11 sRGB `EXTENDED_USAGE` is checked only for the UNORM partner — `4320645` [agent: textures]

Intel 7th–10th gen refuse `SRGB` images with `EXTENDED_USAGE`; LOCAL checks only the non-sRGB format
(`nvn_gpu_texture.cpp:718-724`), so a texture can be created with a usage the driver rejects.
**Cost** S. (Iris Xe is 12th gen and unaffected; older laptops are not.)

### 2.12 Guarded pages are not released on region destroy — `fb8155a` [agent: mem-kernel, downgraded]

Upstream's `region_destroy` releases pages that are `prot || guard`; LOCAL's loop (`mem/write_watch.cpp:566-575`)
keys on `prot` alone. I checked the invariant the agent's crash claim depends on: `guard()` requires
`all_set(r->prot)` first (`:701`), `unguard_locked` clears the guard bit and leaves `prot` alone (`:235-247`),
and both `before_os_write`/`forget` unguard before they release — so a guard-only page looks unreachable today.
**Verdict:** take the three-line hardening (destroy on `prot || guard`) because it costs nothing, but this is
**not** a demonstrated crash; rank it below 2.1–2.9.

---

## 3. Tier 2 — performance for an iGPU (Iris Xe first)

### 3.1 Stop copying compute buffers on unified memory — `5dfc016` **[verified]**

LOCAL:

```cpp
// nvn_replay.cpp:2893
bool compute_shadows_on() { static const bool on = config_get_bool("nvn", "compute_shadows", true); return on; }
```

The comment above it explains the reason: pools are host memory, so a compute shader reaches them "over PCIe"
(9 ms per dispatch measured on an RTX 3080). That reason does not exist on an iGPU — and LOCAL goes further than
upstream ever did: because `mirror_cap()` returns 0 for `VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU`
(`nvn_mirror_cap.h:24-31`, "the copies would only cost RAM there"), the `compute_direct` fast path is unavailable
and **every** dispatch binding takes the `g_shadows` path: a copy in of up to 16 MiB, a copy out, and a full
barrier each. On XC3's exposure histogram, cluster prep and simulation passes that is redundant work on every
frame, on the machine this fork is developed on.

Take upstream's `auto` (`!igpu`), keep `true`/`false` as overrides. **Cost** S. **A/B**: `[nvn] compute_shadows
= 0` today, comparing `gp:report`/GPU ms and the `compute out` line — the key already exists, so this can be
measured before any code changes.

### 3.2 Pick a cached memory type for host imports — `0ac03d1` **[verified]**

```cpp
// nvn_gpu_pool.cpp:172-173 (LOCAL)
uint32_t ty = 0;
while (!(hp.memoryTypeBits & (1u << ty))) ++ty;
```

The lowest set bit is whatever the driver lists first, which can be `DEVICE_UNCACHED` (AMD) or a type with no
`HOST_CACHED` bit. Upstream's `nvn_vendor_policy.h` scores the candidate types: `HOST_CACHED` and
`HOST_COHERENT` preferred, AMD's `DEVICE_UNCACHED_AMD` heavily penalised, and the choice logged. This is the
single cheapest line in the audit with a plausible effect on every pool read XC3 does. **Cost** S — take
`nvn_vendor_policy.h` whole (it also holds `should_drop_top_mip`, `lean_barriers_vendor_supported` and
`gpl_cold_auto_enabled`, used by items below).

### 3.3 Dispatch-level barrier and state coalescing — `d4e3410`/`10e0b76`/`a7df953` **[verified]**

Per dispatch, LOCAL records `memory_barrier(F->cb)` (ALL_COMMANDS→ALL_COMMANDS), then
`invalidate_bound_state(); g_dirty = kAllDirty; g_vb_dirty_mask = 0xFFFF;` (`nvn_replay.cpp:7003-7007`). There
is no notion of an open compute scope at all (`cs_open`/`CsSet` do not exist here). Upstream keeps a dispatch
open across draws that share nothing with it, compares image levels and layers instead of sizes, and skips
size-only query bindings. **Cost** M (adapt: LOCAL's `g_pending`, `pass_scope` and `barrier_keeps_pass` are
different machinery), **risk** medium-high (a missed dependency is a corruption bug). **Measure first:** count
memory barriers per frame (`[nvn] replay_stats` already prints `barriers %.1f` in the `nvn.rstats` line, `g_gauge_barriers_mem`); if barriers are not
roughly 2× dispatches, the win is small.

### 3.4 Memory barriers are always full-pipeline — `e8c6f3c` [agent: replay-cpu]

LOCAL narrows **image** barriers (`layout_scope`, `nvn_gpu.cpp:753-795`) and can keep a pass open
(`barrier_keeps_pass`), but every *memory* barrier is `ALL_COMMANDS→ALL_COMMANDS` (`nvn_gpu.cpp:807`). Upstream
replaced the broad ones across clears, copies, UBO updates and graphics→compute transitions with scoped
stage/access masks — measured 59–61 → ~17 full barriers per frame, and on AMD a further −14..−25% GPU time via
`lean_barriers`. **Cost** M, **risk** medium; compose with 3.3 (they touch the same dependency tracking).

### 3.5 A mutex per recorded command — `1105d68` **[verified]**

`CommandBuffer::lock` is a `std::mutex` (`nvn_cmd.h:289`) taken for every recorded command (39
`unique_lock<std::mutex>` in `api_cmd_work.cpp`, 13 in `api_cmdbuf.cpp`), at ~45k commands/frame by LOCAL's own
comment. Upstream replaced it with a spin lock and measured 3.9% of the main thread. LOCAL is single-recorder in
the normal path, so the mutex is almost always uncontended — but an uncontended `std::mutex` is still two atomic
RMWs per command. **Cost** S, **risk** low. This is the best CPU-per-line item in the audit.

### 3.6 The incremental `GraphicsKey` — `c06cb6a` [agent: replay-cpu]

LOCAL builds the whole key per draw (`build_key`, ~1,100 keys/frame), hashes it in a 41-step chain of dependent
multiplies, `memcmp`s 328 bytes on the 256-slot fast table and again per bucket. Upstream splits the dirty bits
so only changed fields are written, hashes incrementally with a split compute/graphics path, and flattens the
table. **Cost** M (re-derive: LOCAL's key carries `tess[2]`, `uint_samplers`, `sdr_tone_map`,
`binding_instance[]` divisors and a different int-attribute rule), **risk** medium, **measure first**: the `nvn.rstats` line
prints `pipe split: key/lookup/bind us/draw`; if key+lookup is under ~0.5 µs/draw, skip.

### 3.7 VMA never sets a preferred block size — `9a02cd1`/`676819f`/`ff5d0b1` [agent: pools-vram]

LOCAL never sets `preferredLargeHeapBlockSize`, so VMA uses its 256 MiB default and strands memory in dead block
space; upstream sizes 32/64/128 MiB by heap and measured 1–5 GiB stranded on small cards. **Cost** S
(`video_alloc_stats.h:41-47` has the final policy), **risk** low, **measure** with LOCAL's own
`vma.block_mb` vs `vma.alloc_mb` gauges (`vk_device.cpp:358-377`).

### 3.8 Off-thread `defer_destroy` can free what a queued submission uses — `6bea9fd` [agent: pools-vram]

LOCAL is byte-identical to the pre-fix code (`nvn_gpu.cpp:133-135, 168-190, 673-681`): the serial a deferred
destroy needs is captured when the *queue drains*, not when it is enqueued, so an off-thread caller
(`nvn_gpl.cpp:156`, pool chunks `:644/653`) can free an object a submission still references. **Cost** S,
**risk** low (it is a latent race, not a reproducible crash).

### 3.9 The 4K first-visit texture cliff — texprep bundle [agent: textures]

LOCAL reproduces every condition upstream fixed, and in two places is behind its own fork point:

| LOCAL | upstream | effect |
|---|---|---|
| `tex_prep_mb` 512 (`nvn_texprep.cpp:383`) | 1024 | budget exhausted earlier → more evictions |
| `tex_prep_early_kb` 1024 (`:385`) | 64 | jobs start far later |
| `take()` waits a hard-coded 5 s (`:503`) | job-driven | a stand-in waits on the render thread |
| `schedule_locked` evicts promised results (`:158-190`) | `523706b` keeps them | a promised result is thrown away and redone |
| cache lookup before the provisional decision (`nvn_texdata.cpp:678` vs `:842`) | `210c741` | a stand-in still pays disk latency |
| `standin_full_px` 256 (`nvn_texdata.cpp:941`) | 64 | upstream's note: "256 put 5 to 10 s of transcoding into one frame" |
| no `tex_async`, `standin_encode_px`, `standin_rows`, `standin_copy`, `tex_prep_wait_ms`, `keep_promised` | all exist | — |
| no stand-ins under `tex_prep_min_kb` for ASTC (`de43813`) | yes | XC3's thousands of small ASTC UI textures get none |

**Landing:** `nvn_texprep.cpp`, `nvn_texdata.cpp`, `nvn_texup.cpp`. **Cost** M for the cluster, but it must be
taken **together** — raising `tex_prep_early_kb` without promise-keeping eviction makes the cliff worse (the
agent's explicit warning, matching upstream's own commit order).

### 3.10 A free finding: LOCAL's submission overlap does not run in XC3

`split_maybe()` returns immediately unless `[nvn] split_draws > 0` (default **0**) and, unless `force_split_draws`
is set, when `mirror_capture_on()` (`nvn_replay.cpp:1151-1154`). So the whole split-submission path
(`split_draws`, `split_us`) is off for XC3 as shipped, and the GPU is never given a partial submission to start
on while the render thread keeps recording. Upstream's equivalent (`split_submit_ms`, default 4 ms, on by
default since `0e10804`) reports exactly that overlap as a win, and LOCAL already has the mechanism — it is a
config away. **Before** porting any of upstream's split work, measure LOCAL's own: `[nvn] split_draws = 64`,
`split_us = 4000`, against `split_draws = 0` (on this machine capture is already off, because `mirror_cap`
returns 0 for integrated GPUs). An hour, and it decides whether the bigger item is even wanted.

### 3.11 Smaller CPU items, in value order

- `03336fb` — dedup `VkDescriptorSetLayout`s and key the set cache per set-layout: unless set 0 is pushed,
  LOCAL mixes the whole `pl.layout` into the key (`nvn_replay.cpp:3405`), so identical texture sets of different
  programs never hit each other. M.
- `0c04e18` — `out_memo_dirty`: a changed-slot list on top of LOCAL's bound-mask walk. S.
- `742d778` — track `CopyTextureToTexture`/`Downsample` destinations as `TRANSFER_DST` writes instead of the full
  barrier LOCAL records after each (`:7517`, `:7606`). S–M.
- `916068c`'s remaining half — widen `pl_cache` from 64 to 256 slots (upstream's size). S.
- `5959e68`/`03336fb` — LOCAL's `pool_lookup` is 64-way (`nvn_objects.cpp:70`) against upstream's
  2048×2-way, and has no lookup/miss counters. S.
- `13cd825`/`62a508e` — pass labels name dispatch-group counts, frame traces name copies. Low, S.

---

## 4. Tier 3 — features: honest goes and no-gos

### 4.1 GPU ASTC transcoding — `nvn_astc_gpu.*` — **NO for this machine, later for NVIDIA**

LOCAL has no GPU ASTC path at all: its compute shaders are the GOB untile only, and `gpu_untile_impl`
explicitly refuses ASTC/transcoded/layered textures (`nvn_gpu_texture.cpp:1928-1937`). On Intel, ASTC is a
natively supported format — LOCAL rejects ASTC outright when `textureCompressionASTC_LDR` is missing
(`vk_device.cpp:1036`) and otherwise samples the game's ASTC directly — so **the feature is not needed on the
primary machine**: no transcode happens there at all. It matters for NVIDIA desktop users, where the CPU transcode
costs ~9–27 s per 4096² texture. Cost is L/XL (8–12 days): 9,409 lines arrive as checked-in SPIR-V (copyable, no
toolchain), but the budget/band-rate machinery, the start-up self-test with fallback, and the rewrite of LOCAL's
prepare-mode selection are the real work. Upstream itself documents `astc_gpu` as "untested on AMD or Intel" and
`auto` = CPU on "other integrated GPUs" — Iris Xe is exactly that.
**Verdict:** keep on the shelf; revisit only if an NVIDIA user reports load-in stutter.

### 4.2 ASTC→BC1 storage — `astc_bc` — a VRAM lever, but only where a transcode already happens

Upstream stores a texture that an alpha scan proves opaque as BC1 instead of BC7 — half the bytes per texel,
2,566 → 1,750 MB of ASTC-derived VRAM in their hub, with no visible difference and a 5× cheaper encode — and
keeps the rest at BC7. It needs `nvn_astc_alpha.cpp` (standalone) and `nvn_bc1.cpp` (fetch `rgbcx`).
**Important for this fork:** it only changes how a *transcoded* texture is stored, and LOCAL only transcodes when
the GPU has no native ASTC (`vk_device.cpp:1036`, `[gfx] astc_upgrade_*`). On Iris Xe the game's ASTC stays ASTC,
so this buys nothing on the primary machine; it is an NVIDIA/AMD-targeted saving. **Cost** M, **risk** medium
(visual: BC1 is 5:6:5 with 1-bit alpha, hence the alpha scan), **verdict:** take it only together with a decision
to serve NVIDIA better.

### 4.3 Residency / demotion — `gfx.residency*`, `nvn_residency.*` — **NO on this machine**

Upstream demotes idle, never-GPU-drawn, CPU-filled textures by remaking their image from ≤256-texel levels
(1/64 memory), driven by SPIR-V pool-index marks and OS VRAM pressure, requiring isolated VMA pools so the
memory can actually be returned. It is ~1,600–1,800 lines across eight files, rewrites every pool-indexing
shader's SPIR-V, and carries a high risk of a wrong picture. On an iGPU there is nothing to demote *to* — the
"VRAM" is system RAM, and LOCAL already disables the pool copies for that reason. Upstream's own premise is
FEFW-specific ("our textures cost 2.7–4× ASTC because they are stored as BC7"), which is not XC3's situation on
Intel. **Verdict:** do not port. If VRAM pressure ever becomes the limit on an NVIDIA/AMD target, take §4.2
first — a quarter of the code and none of the exposure; on an iGPU there is no equivalent lever, because the
textures are already stored at the game's own ASTC size.

### 4.4 FSR 3 frame generation and FFX plumbing on AMD — `21d75ae`, `1d53ec7`, `6124522`

Three real defects in LOCAL's FSR path, all AMD/NVIDIA-facing, none on the Iris Xe path:
FG requires four queues in the graphics family, which RADV does not have, so **FSR 3 FG is off on every AMD
Linux box** (`framegen_ffx.cpp:469-476`); FFX is handed the device's proc address directly with no memory-type
filter and no `ENABLE_HIGH_DYNAMIC_RANGE` (`framegen_ffx.cpp:419`, `:519` `allowAsyncWorkloads=false` while a
queue is set but unused); and there is no MangoHud async-compute guard. Upstream's `nvn_framegen_select.h` +
`ffx_files.cpp` are the support files. **Note:** do **not** port `bb4f815` (its own fix, enabling
device-coherent memory, made things worse: 12.6 ms and 150–488 ms stalls).

### 4.5 Streamline / DLSS on a non-NVIDIA machine — `3a2cd08`

`streamline_preinit()` is called unconditionally (`vk_device.cpp:437`); if the DLSS files are present (the
launcher fetches them) the loader is swapped for Streamline's interposer on a machine with no NVIDIA GPU. Upstream
gates it on the adapter vendor and retries natively on `-7`, via a small portable `streamline_policy.h`.
On Linux/Intel the interposer is usually absent, so this is mostly Windows robustness — but it is 30 lines.

### 4.6 `float16_scene` — `79ef6af`+`8a4fcc9`+`7b1458e`+`14e3d9d` — HDR precision, not bandwidth

Upstream promotes R11G11B10F scene and post targets to RGBA16F so the HDR10 output stops banding in skies. XC3
does use R11G11B10F targets (`nvn_format.cpp:153`), and LOCAL already has the promotion machinery
(`promoted_view_format`). But it doubles bytes per texel on those targets, which on a shared-memory iGPU is the
wrong trade, and the gain is only visible in HDR. **Verdict:** investigate only if HDR banding is reported; make
it `auto` (HDR only).

### 4.7 Two small correctness/feature wins that need no decision

- **`reserved_sampler`** (`ba21f5b`, ~20 lines): `nvnDeviceGetTexelFetchHandle` returns sampler id 0
  (`api_device.cpp:159`) and LOCAL's `dummy_sampler()` is nearest-only (`nvn_gpu_texture.cpp:2550`), so a handle
  sampled with filtering gives 7–9 px blocks. Upstream's reserved linear sampler fixes it.
- **Compute-side integer sampler retyping**: LOCAL's `uint_tex_patch` is fragment-only (`nvn_replay.cpp:2659`);
  extending the existing format-driven retype to compute is the only residue of `daf17a6` worth having.

### 4.8 XeSS — **NO**

LOCAL has placeholders only (enum, `xess_dll` key, docs saying "read but not used"); no implementation. Upstream's
is 700 lines and Windows-shaped (`LoadLibraryExW`), needs instance/device-creation cooperation, and costs ~1.6 ms
a frame more than TAAU on a 4070 Super. LOCAL already offers TAAU and vendor-neutral FSR 3.1 on Intel. Not worth
a device-creation dependency.

### 4.9 Code mods — the `.ips`/`.pchtxt` applier, not the DLL loader

Upstream's Mod API 4/6 (`mods_dll.cpp`, `mod_interfaces.cpp`) is a Windows DLL loader plus upstream's own lift
pipeline. LOCAL's data-mod stack (layered RomFS, `.arh`/`.ard` overrides, option layers, DMNT cheats) is deeper.
The one thing XC3's community would use is an **exefs patch applier** for `.ips`/`.pchtxt` (no such string exists
in LOCAL) feeding LOCAL's existing `.text` write path. **Cost** M, **value** community-dependent — a product
decision, not a port.

---

## 5. Tier 4 — diagnostics (cheap, high leverage on XC3's failure modes)

| Item | Upstream | LOCAL today | Cost |
|---|---|---|---|
| Per-draw GPU breadcrumbs | `nvn_checkpoints.cpp` + `[diag] gpu_checkpoints`, NV checkpoints **or AMD buffer markers**, draw arguments in a ring, named in the device-lost report | 3 coarse `cmd_checkpoint` sites (`nvn_replay.cpp:1499, 6993, 7559`), NV only, no arguments | M — **works on this machine** (`VK_AMD_buffer_marker` present on ANV) |
| First Vulkan failure | `diag/gpu_diag.cpp`: two slots, call + thread + frame, NVN submit summary | only `DEVICE_LOST` is recorded (`vk_device.cpp:1299`), so an earlier OOM leaves no trace | S–M |
| Present counting | `16da634`: count only presents that reached the display, and say what a broken shader cache costs | `presents` incremented before the result is checked (`vk_renderer.cpp:983`, `nvn_present.cpp:134`) → "60 fps but black" | S |
| Watchdog | `[diag] watchdog_boot_seconds`, `diag_long_op_*`, recovered-freeze clearing (`ebd8bcb`), memory in the dump (`12c357c`) | no boot threshold, `_freeze.txt` never removed, dump has no memory section | S–M each |
| Log | `[log] repeat_limit` (~60 lines) | per-call-site throttling absent; the log can flood from one site | S |
| Texture census | `25cfd2c` `nvn.tex.*`: image memory by kind, the ASTC it would replace, what no draw sampled | gauges only, no per-kind accounting | S–M |
| ftrace | `21a101e`: write outside the names lock (33–46 ms frames every 60 presents while tracing) | same bug (`ftrace.cpp:73-97` holds `g_mu` while writing) | M |
| Misc | `288f068` session stamp, `768a15a` extensions + mods folder at start, `099b927` scene_runner waits for the PNG, `e278869` OOM slot in crash reports, `b7ba43f` trap details | none of these | S each |

Not worth it here: `[log] async` (LOCAL's synchronous writer plus explicit `log_flush` on the crash paths is what
*guarantees* the tail of a crash log — async would trade that away for throughput nobody has measured);
`update_check` (WinHTTP-only, and the Tauri launcher owns updates); `menu_i18n`/RTL (no XC3 locale files exist;
LOCAL's CJK handling is already ahead); `render_status`/`vk_layer_filter` (FE/Overwolf-specific).

---

## 6. Ruled out — do not spend time here

| Item | Why not |
|---|---|
| `2d1fa38` native float atomic add | XC3's corpus has **5** `OpAtomicCompareExchange` in 28,785 modules and none near an `OpFAdd` (full instruction-stream scan). Zero sites; 213 lines plus a new device extension for nothing. |
| `ed26e72`/`bbef5bc` fp64 lowering | **0** of 28,785 XC3 modules declare `OpTypeFloat 64`. LOCAL already strips the unused `Float64` capability (`nvn_pipeline.cpp:534-550`), which is the part that matters on Intel. |
| `daf17a6` `int_fetch_retype` | SUPERSEDED: LOCAL's `uint_tex_patch` is draw-time and format-driven, so it cannot misfire on a genuinely-float texture the way upstream's fetch+bitcast heuristic can. |
| `0fc708d` `writes_storage` | ALREADY-HAVE, and more conservative than upstream. |
| Upstream's translator `spirv-call-args.patch` | LOCAL's is ahead (112 vs 56 lines, with `HasSideEffects`/`CanPropagate`). Taking upstream's would be a regression. |
| `gfx.residency*`, `pageable_memory`, `budget_detail_gib` | Unified memory on the primary machine; see §4.3. Also `igpu_compat` must not be ported without residency (upstream lost a device on Intel Arc with it). |
| `memory.heap_lazy_commit`, `7e5ce48` | LOCAL already lazy-commits the heap per 64 KiB chunk with an eager 1 GiB prefix — strictly more than upstream — and already reports 10.5 GiB for any Switch 2 title. |
| `efc9a79` async log | See §5. |
| `replay_threads = 2` / `nvn_cmdq.cpp` | Upstream keeps it **off** (`PERF_NOTES.md` §3: −18% render thread, but +0.6–0.8 core for +1.5–3.8% fps; "stays at 1"). LOCAL has 4 couplings that would each need a `Direct` scope (split submission, pool-set waits, mirror capture, and its extra recorders). L effort for a GPU-bound title on an iGPU. |
| `b78cdde` `render_place = reserve` | LOCAL's `apart` already reserves a physical core for `nvn-render`; on a 4C/8T laptop, removing that core *and* main's SMT sibling from the guest pool is likely a net loss. INVESTIGATE only. |
| `531d0ed` `starvation_lean`, `27f34a9` `spin_threads` | SUPERSEDED: LOCAL reads per-thread `/proc` with cached fds and a 4 ms reuse window, never a whole-PC snapshot; its spin knobs are off by default and measured neutral. |
| XAudio2 work (`939430b`, `579d585`, `564a3d4`), haptics (`haptic.cpp` + 9 commits), `pad_diag`/`pad_volume`, `26f1574`, `cce4329` | Windows-only backends (XAudio2, `renhdrum.dll`, WASAPI, SetupAPI). LOCAL is SDL3-first. The haptics line alone is 1,328 lines of Win32. |
| `6801ad0`'s unregistered-GPU-thread dump, `b680fbc` DLL-detach, `b86e282` SEH/VEH | No DLL boundary in LOCAL (`add_library(nxrt STATIC)`); POSIX fault handling is `os/posix/os_fault.cpp`. The *hardening* half of `b86e282` (a re-entrancy guard in `render_throw_report`) is 15 lines and worth taking. |
| `fefw.*`, `mouse.*`, `menu_pointer*`, FE HUD/map/cursor, `b190892` pause family, launcher/Decky/installer, `update_check`, `menu_i18n`/`rtl_text` | Game- or product-specific to Fortune's Weave / Windows / the upstream launcher. |
| `b14478f`'s frame-pacing half, `b14478f`/`2f6a18c` full zero-copy rewrite | LOCAL's own clock pacer is further along; take only the off-lock `dav1d_close` and the refcounted-picture idea (see the services report, appendix A). |

---

## 7. The experiment queue (each entry settles one decision)

1. **Is the texture-image leak live?** 10 minutes of play with two resolution-scale changes; sample
   `nvn.textures_live` and `nvn.textures`. A monotonic climb promotes §2.1 from "present code" to "present bug".
2. **Does XC3 enable the NVN alpha test?** Count non-`ALWAYS` alpha states per frame at `nvn_replay.cpp:4422` for
   10 minutes of a wooded area plus a fur cutscene. Zero → §2.5 stays a correctness insurance port.
3. **What does `compute_shadows = 0` do here?** A/B on the dev machine in one hub scene: GPU ms, `compute out`
   line, frame time. This is the cheapest possible confirmation of §3.1 and needs no code.
4. **Are the dispatch barriers expensive?** `nvn.rstats`' `barriers/frame` against dispatches/frame. Below ~2×, skip
   §3.3/§3.4 until after the CPU items.
5. **Is the pipeline key hot?** `nvn.rstats`' `pipe split: key/lookup/bind us/draw`; > 0.5 µs/draw justifies §3.6.
6. **Does the split-submission path run at all?** `NXRT_NVN_MIRROR_CAPTURE=0` + `split_draws=64 split_us=4000`
   against the default, 60 s area streaming. See §3.10.
7. **BC5 black textures:** count `.bc7` files whose header says `BC5_UNORM` and grep the log for "the image is
   BC5 but its cache entry is gone". Non-zero promotes §2.4.
8. **Cold-4K visit cost:** empty the BC7 cache, enter one new area with `NXRT_NVN_TEX_PREP_LOG`; read the texprep
   summary's evicted count and `texture_standins`; repeat warm. The delta is §3.9's whole value.
9. **Voice dropping:** add upstream's `voice drop %s` to LOCAL's `OpenAudioRenderer` summary (one line) and play a
   busy cutscene — also tells you whether `_isDspRunningBehind` ever latches.
10. **Save corruption:** flip one byte in the slot XC3 loads first. Crash or hang → port `0dc1dc9`'s hook and
    write an XC3 header check; clean message → drop it.
11. **GPU breadcrumb cost:** one scene with `[diag] gpu_breadcrumbs=true`; the ms/frame it adds decides whether
    the feature ships always-on or as a diagnostic switch.
12. **Residency pre-check** (only if §4.3 is ever reconsidered): 20 minutes at 4K with three area transitions;
    if settled-hub sampled textures are < 40% of handed-out VRAM, residency cannot pay for itself.

---

## 8. Sequencing

**Wave 1 — one sitting, all S, all low risk (a day):**
§2.1 leak · §2.2 array copies · §2.3 readback guards · §2.10 frame-gen rings · §3.1 `compute_shadows = auto` ·
§3.2 host-import scoring · §3.5 `CmdLock` · §3.7 VMA block size · §3.8 `defer_destroy` · §5 present counting and
`[log] repeat_limit`.
Every one is a drop-in or a small adapt; none touches the replay's dependency tracking.

**Wave 2 — a week, medium:**
§2.5 alpha test (after experiment 2) · §2.7 clock + shared-memory host lock · §2.8 voice drop · §2.9 teardown ·
§3.3/§3.4 barriers (after experiment 4) · §3.6 key (after experiment 5) · §3.9 texprep cluster · §5 GPU
breadcrumbs.
This is where the machine gets faster and the next black-screen report gets a name.

**Wave 3 — decide with data:**
§4.2 ASTC→BC1 (an NVIDIA/AMD-targeted saving; measure picture quality first) · §4.4 FSR 3 FG on RADV ·
§4.7 reserved sampler and compute-side int retype · §4.8/§4.9 product decisions. §4.1 ASTC GPU and §4.3
residency stay on the shelf unless the target hardware or the VRAM ceiling changes.

**Bookkeeping with every port:** a `MODIFICATIONS.md` row naming the upstream hash and the local files, as
`UPSTREAM.md`'s porting contract requires. `UPSTREAM.md`'s divergence table has been refreshed with the §1.1
row alongside this audit.

---

## 9. Appendix

### A. Coverage

| Area | Commits scored | PORT | PARTIAL | ALREADY | SUPERSEDED | N/A | INVEST. |
|---|---|---|---|---|---|---|---|
| Replay, command buffers, barriers, pipeline keys | 37 | 9 | 7 | 10 | 1 | 6 | 4 |
| Textures: ASTC, texprep/texdata, upload | 34 | 15 | 5 | 1 | 0 | 11 | 2 |
| Pools, VMA, VRAM, residency | 31 | 4 | 8 | 3 | 0 | 14 | 1 |
| Memory, kernel, sched, time, core | 30 | 5 | 7 | 4 | 1 | 6 | 2 |
| Shaders, SPIR-V, translator | 20 | 4 | 0 | 1 | 1 | 5 | 1 |
| Upscalers, FG, HDR, post | 35 | 11 | 3 | 5 | 3 | 7 | 1 |
| Services: audio, fs, movies, input, mods | 41 | 2 | 12 | 3 | 1 | 11 | 3 |
| Diagnostics, crash, UI | 39 | 10 | 13 | 2 | 1 | 11 | 2 |
| **Total** | **267** | **60** | **55** | **29** | **8** | **71** | **16** |

The raw reports are on disk at `docs/internal/upstream-triage-2026-12-16/` — one file per area, plus the shared
brief and `manifest.tsv` (per-file state and line counts). That path is `.gitignore`d by the project's own policy
(`.gitignore:44`), so they are local notes, not part of the tree; `git add -f` them if they should be kept. They
are the unedited agent output — where this audit and a raw report disagree, this audit is the corrected version
(their README lists the corrections).

### B. Upstream-only files (46, 18,312 lines) and where they point

| File | Lines | Area | Verdict |
|---|---|---|---|
| `nvn_astc_gpu_shaders.inc`, `nvn_astc_gpu.cpp/.h`, `nvn_astc_alpha.cpp`, `nvn_bc1.cpp`, `shaders/{astc_decode,bc1_encode,bc7_encode}.comp` | 9,409 | textures | §4.1/§4.2 |
| `gfx/haptic.cpp` | 1,328 | services | ruled out (Win32) |
| `nvn_cmdq.cpp/.h` | 802 | replay | ruled out (§6) |
| `services/mods_dll.cpp`, `mod_interfaces.cpp` | 838 | services | §4.9 |
| `extras/temporal_xess.cpp` | 591 | upscalers | ruled out (§4.8) |
| `core/rtl_text.cpp` | 430 | diag/UI | ruled out |
| `nvn_shadow_plan.h`, `nvn_resid_select.h`, `nvn_resid_pressure.h`, `nvn_residency.cpp/.h` | 1,143 | pools | §4.3 (no) / shadow plan inside residency |
| `nvn_desc_bind.h` | 142 | replay | adopt with §3.11 set dedup |
| `nvn_vendor_policy.h` | 104 | pools | **adopt (§3.2)** |
| `nvn_checkpoints.cpp/.h` | 277 | diag | **adopt (§5)** |
| `render_throw_veh.h` | 322 | diag | hardening half only |
| `diag/{gpu_diag,cpu_info,boot_timeline,update_check}.cpp` | 879 | diag | gpu_diag adopt (§5); others no/low |
| `extras/{ffx_files.cpp,.h,ffx_device_proc.h,framegen_ffx_queues.h,streamline_policy.h}` | 634 | upscalers | §4.4/§4.5 (policy header adoptable) |
| `gfx/{menu_i18n.cpp,menu_i18n_ui.cpp,render_status.cpp,vk_layer_filter.cpp/.h,video_alloc_stats.h,pad_diag,pad_volume}` | 1,264 | diag/UI | ruled out; `video_alloc_stats.h` policy half in §3.7 |
| `nvn_framegen_select.h` | 140 | upscalers | §4.4 |
| `texture_upload_readiness.h` | 9 | textures | with §3.9 |

### C. The 210 upstream-only config keys, by section (exact counts)

| Section | n | What they cover |
|---|---|---|
| `[nvn]` | 75 | replay hot paths (`lean_*`, `out_*`, `batch_ubo_updates`, `feedback_levels`, `depth_ro_sticky`, `stat_counters`), dispatch/game barriers, `replay_threads`/`replay_batch`, `split_submit_ms`, push uniforms, pool upload/backlog/mirror, shader pack, GPL, prewarm, texprep/stand-ins (`tex_async`, `tex_prep_*`, `standin_*`), `alpha_test`, `int_fetch_retype`, `float_atomic_add`, `reserved_sampler`, `untile_import` |
| `[fefw]` | 39 | Fortune's Weave game settings: mouse/cursor, map and menu pointer, crowd/NPC detail, ultrawide HUD/images, reflections, cloth, frame fixes, file cache |
| `[gfx]` | 34 | `astc_gpu*` (10), `residency*` (10), `igpu_compat`, `texture_detail`/`texture_eco`, `float16_scene`, `pressure_detail*`, `budget_detail*`, `amd_*`, `ui_font`/`ui_language`, `gpu_checkpoints`, `trace_key` |
| `[hdr]` | 18 | grading, wide gamut, `ui_nits`, dither, bloom, sharpen, vignette, compare split |
| `[dlss]` | 8 | `frame_gen_*` (6), `xess_jitter_scale`, `xess_mv_sign` |
| `[diag]`/`[prof]` | 6 + 2 | boot timeline, dispatch ring, GPU breadcrumbs, load/RAM census, `watchdog_boot_seconds`, `gpu_stats`, `hitch_ms` |
| `[display]`/`[fs]`/`[kernel]`/`[mouse]` | 3 each | `gpu`, `astc_bc`, `borderless_only`; `romfs_cache`, `romfs_files`, `dll_mods`; `spin_threads`, `lock_spin_threads`, `wait_spin`; `jc2_capture`, `jc2_speed`, `jc2_wake` |
| rest | 9 | `[memory]` 4 (`scale_limits`, `test_ram_gb`, `heap_lazy_commit`, `freeze_table`), `[media]` 4 (movie/video decoder pacing), `[log]` 2 (`async`, `repeat_limit`), `[sched]` 2, `[applet]`, `[audio]`, `[update]` |

The full key-by-key diff was done from both trees' `runtime/docs/CONFIG.md` tables; LOCAL's has 413 rows,
upstream's 519, 210 upstream-only and 104 local-only.

### D. Where the two lines diverge most (churn, top 10 of 181)

| File | churn | local / upstream lines |
|---|---|---|
| `gfx/nvn/nvn_replay.cpp` | 9,086 | 9,135 / 7,723 |
| `gfx/nvn/nvn_gpu_pool.cpp` | 4,073 | 2,900 / 3,665 |
| `gfx/play/play_ui.cpp` | 2,941 | 2,154 / 1,489 |
| `gfx/nvn/nvn_gpu_texture.cpp` | 2,858 | 3,156 / 4,730 |
| `gfx/nvn/nvn_pipeline.cpp` | 2,591 | 2,937 / 2,444 |
| `gfx/nvn/nvn_spirv_patch.cpp` | 1,863 | 2,088 / 1,639 |
| `gfx/extras/taau_shaders.inc` | 1,845 | 1,542 / 553 |
| `services/fs_romfs.cpp` | 1,757 | 1,567 / 1,174 |
| `gfx/extras/extras_shaders.inc` | 1,689 | 3,828 / 3,905 |
| `gfx/overlay.cpp` | 1,681 | 2,462 / 1,505 |

### E. What this audit did not cover

Recompiler-side commits were out of scope for every agent, with one hand-off from the shaders analyst:
upstream's `2c6bd09` also fixes `opt.py` flag liveness (ADCS/SBCS/NGCS read the carry flag before writing it, so
a function whose first flag use at entry is a carry-in never got its safe-flags mode). That file does not exist
in this checkout's `third_party/nxrecomp` (a later, tier2-based recompiler generation), so it needs a separate
comparison against the `nxrecomp` revision this project actually pins. Likewise the launcher, the Android tree
and `tools/` were not triaged.
