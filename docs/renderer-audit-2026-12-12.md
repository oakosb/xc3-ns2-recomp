# Renderer audit — XC3 NS2 recomp vs the Switch 1 recomp

**Date:** 2026-12-12
**Scope:** the Vulkan/NVN renderer of this repo (`xc3-ns2-recomp`, runtime `third_party/fefw-recomp/runtime`) and the
Switch 1 recompilation (`xc3-recomp/src`), plus external research on XC3's rendering.
**Method:** nine independent agents (five on our renderer, three on the Switch 1 project, one on the web), each required
to cite `file:line` or quote code, mark confidence, and end with a concrete next step. Findings the coordinator re-checked
in the source are marked **[verified]**; the rest are **[agent]** with the agent's confidence.
**Symptoms under investigation:** (1) particles have the wrong count/position/movement, and some effects (the blue bullets
at 11–12 s of "Scars of War") are missing; (2) volumetric smoke alternates drawn / not drawn on consecutive frames;
(3) colour — already resolved as a save-file setting, not a renderer bug.

---

## 0. Executive summary — the five things worth doing first

| # | Action | Why | Cost |
|---|---|---|---|
| 1 | Fix counter 13's query selection (`cw_ready(cw, true)` → derive `want_xfb` from the window, or use `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`) | **A regression from this session's `5097200`.** Windows with indirect/CallCommands draws but no `BeginXfb` now report 0 generated primitives; the game sizes its particle draw from that word. | ~10 lines, 1 run |
| 2 | Stop the transform-feedback binding from being written back wholesale (`mirror_gfx_storage_writeback` does not apply to XFB) | Every submission copies the whole particle buffer over the pool after the guest wrote the next frame's spawn data → lost bursts (blue bullets), wrong positions. High confidence, `nvn_replay.cpp:5434` + `nvn_gpu_pool.cpp:1483`. | ~10 lines, 1 run |
| 3 | Apply the Switch 1 project's five translator-correctness patches and re-translate | Our Ryujinx-based translator lacks the side-effect guards: atomics/RED with unused results and trailing `else` bodies (discards, atomics) can be **removed** during IR optimization. Particle emitters are exactly the code that uses those. | hours (build + re-translate + A/B) |
| 4 | Make the TAAU honour the game's bias mask as a *bias*, not a history kill | `hw *= 1 − mask` gives reactive pixels zero history → a half-rate effect alternates, and `history_weight` cannot help (matches the observed test). One-line A/B. | ~5 lines, 1 run |
| 5 | Write the samples-passed count into the game's counter buffer on the GPU | The Switch 1 project's commit `61e8e00` does this so same-submission consumers (XC3's volumetric cloud and atmospheric fog shaders) read the current frame's count, not a stale/zero one. Our own comment already names "flames, smoke and water reflections flickering in and out". | moderate (query + copy), 1 run |

The single most important **diagnostic** question, before more knob-turning: is the smoke draw *issued* on the frame it
is missing? `[nvn] draw_log_vs=<smoke VS hash>` answers it without guessing. Every previous experiment (mirror, writeback,
present_ahead) moved at least two variables at once.

---

## 1. Translator correctness — the highest-leverage item

Our shader translation uses Ryujinx's translator, built from `third_party/ryubing` with local patches
(`build/xc3-shader-tools/shaders/harness/translator/Ryujinx.Graphics.Shader.csproj` lists them). The Switch 1 project
carries ten patches for its copy (`xc3-recomp/src/tools/xlate/patches/`). **Five of the correctness ones are absent here**
[verified]:

| NS1 patch | What it prevents | Our tree |
|---|---|---|
| `0003-keep-side-effect-assignments-in-the-ast-optimizer.patch` | An atomic/call/image-atomic with an unused result (Maxwell `RED`, `ATOM` to `RZ`) was propagated to its use or **deleted entirely** — "the reduction kernel lost its atomicMin". | no `HasSideEffects` (`AstOptimizer.cs:26`) [verified] |
| `0002-keep-live-call-sources-when-removing-dead-node.patch` | Enqueues a dead node's producer for removal without checking side effects (`Optimizations/Optimizer.cs:387`) | unguarded [verified] |
| `0004-no-else-if-flattening.patch` | Flattening an `if/else-if` chain drops the trailing `else`: "lost three loops with an atomic max (a feedback write) and a discard … 12 variants losing atomics and 83 changing discards". | flattening present (`AstOptimizer.cs:132`) [verified] |
| `0010-no-propagate-mutable-loads.patch` (commit `6106b05`) | A mutable load propagated past a store "clobbered the VS's previous position every frame". | absent [verified] |
| `0006-initialise-unlinked-vertex-outputs.patch` | Unlinked vertex outputs read garbage → wrong attributes/positions. | no `NextStageKnown` [verified] |

Why it matters for symptom 1: XC3's particle emitters are vertex/geometry shaders that update state through `RED`/`ATOM`
and feedback reads. If the optimizer removes an atomic whose result is unused, the emitter stops updating — wrong count,
frozen or missing particles — while the shader still validates and renders. This is exactly the class of bug that is
invisible to `spirv-val`.

**How to land it:** copy the five patches into `build/xc3-shader-tools/shaders/harness/translator/`, add the matching
`<ShaderPatch Include="…" File="…"/>` items (the build applies each patch to a copy of one file), rebuild, then re-translate.
Re-translation is fast (the batch log shows ~1 500 modules/s), but changes the whole cache — do it into a *separate* cache
directory, validate, and A/B the cutscene before adopting. The three `AstOptimizer.cs` patches must be applied in order
(0002 touches `Optimizer.cs`, 0003/0004/0010 touch `AstOptimizer.cs`); their context may need a small rebase because our
tree already carries `spirv-call-args.patch` on the same file.

---

## 2. Symptom 1 — particle count / position / missing effects

### 2.1 Counter 13 is read from the wrong query for some windows — **[verified]**, high confidence
`nvn_replay.cpp:8099` calls `cw_ready(cw, true)` with `want_xfb` hard-coded; `counter_window_has_gpu_draw` (7517) counts
plain indirect draws and `CallCommands` as "GPU counted". A window whose GPU draws are not under `BeginXfb` therefore
reads the transform-feedback stream query, which the Vulkan spec updates **only while feedback is active** → 0 (or a
partial sum). The documented "pipeline statistics otherwise" fallback (`MODIFICATIONS.md:496`) does not exist: `g_xq_pool`
is declared and never used. **Fix:** pass whether an XFB section opened inside the window (or use
`VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`, whose count is incremented with or without feedback), and add a first-per-window
log of `{type, is_xfb, raw {written, needed}}`.

### 2.2 The XFB binding is written back over the whole buffer every submission — **[verified]**, high confidence
`nvn_replay.cpp:5434` passes `write=true` for every `S.xfb[i]` bound through the mirror, regardless of
`mirror_gfx_storage_writeback`; `nvn_gpu_pool.cpp:1483` then records the **whole binding**, and `mirror_capture_end`
copies it back before the serial signals. With `present_ahead = auto` (=1 for XC3) the guest has already written frame
N+1's spawn records into the same buffer, so those writes are overwritten by frame N's GPU bytes — lost bursts, wrong
positions. **Fix:** record the XFB binding as *not* written (it is GPU-owned; the next submission reads it through the
copy), or range-scope it. Test with the 10 s `mirror_capture, last 10 s … in-flight GPU bytes left out` line.

### 2.3 `DrawTransformFeedback` silently draws zero vertices when the section never began — **[verified]**, agent medium
`nvn_replay.cpp:6468-6472` returns with a `TRACE` (not visible at default log level) when `g_xfb_slot_written` is false.
`vkCmdBeginTransformFeedbackEXT` is skipped when `key.xfb == 0` (no XFB variant) or no stream-out buffer resolved. This
is a whole-effect-disappears path with no line in the log. **Fix:** `note_unsupported(...)` so it is counted, plus a
per-section `xfb_trace` line.

### 2.4 `DrawTransformFeedback` derives its vertex count from a guessed stride — **[verified]**, agent medium
`nvn_replay.cpp:6480` uses `S.stream[g_key_binding[0]].stride` (the first vertex-input stream), while the exact
bytes-per-vertex is already computed at `:4113` (`xfb_stride()`). Agent 5 checked the 172-byte layout against 14 XFB
(vs, gs) pairs in `pipeline_keys.bin` and found it correct today, so this is latent rather than the current bug — but the
guess can pick a different stream. **Fix:** use `xfb_stride(xfb_stage, topo)` and log both numbers once.

### 2.5 Per-instance step rate (divisor > 1) is discarded — **[verified]**, agent medium
`nvn_replay.cpp:4056` reduces the divisor to a boolean; `nvn_pipeline.cpp:1560` fills a `VkVertexInputBindingDescription`
which has no divisor, and no `VkVertexInputBindingDivisorDescription` exists anywhere. An emitter packing several
instances per record steps record `instanceID` instead of `instanceID / divisor` → wrong positions and movement, and reads
past the buffer near the end. The Switch 1 project has the same gap but logs it. **Fix:** log non-0/1 divisors first (one
line), then pass the real divisor through the key and `VkPipelineVertexInputDivisorStateCreateInfo` in both pipeline paths.

### 2.6 The transform-feedback control buffer is never written into guest memory — **verified**, agent medium
`g_xfb_counter` is a private device buffer ("never writes into guest RAM", `nvn_replay.cpp:429-432`). On the console the
`control` address the game passes to Begin/End holds the GPU-written count, and games read it to size a follow-up pass.
**Fix:** bind the resolved guest range of `p.control` as the counter (one u32 per buffer at 8-byte strides) so the count
lands where the game expects it.

### 2.7 Other drop paths worth counting, all currently silent
- **Indirect CPU conversion** (`nvn_replay.cpp:6370/6378/6390`): drops the whole multi-draw when args/count/indices are
  GPU-written and not "settled" — timing-dependent, so it can alternate per frame [agent]. Fix: instrument per frame, then
  use the same device copy the GPU path uses.
- **`DrawTransformFeedback` of QUADS/polygon/line-loop** (`6473`): refused with `note_unsupported`, no conversion even
  though the indirect path already converts primitives [agent].
- **`snapshot_instances`** (`6017-6036`): memcpy's per-instance streams from guest RAM with no GPU-write check, and its
  `auto` is **on exactly when `mirror_capture` is off** (`6012`) — which is the configuration in which the effects got
  worse [agent]. Test `[nvn] snapshot_instances = 0` / `1`.
- **`backend_unsupported_report()`** (`nvn_gpu.cpp:1459`) is written but never called; every skipped command is invisible
  [verified]. Call it at shutdown and in the freeze report.

---

## 3. Symptom 2 — the smoke alternates

### 3.1 The mirror is not exonerated yet
`mirror_capture = 0` does **not** remove the mirror (`pool_mirror` stays on; `resolve_read` still serves the copy) and it
**silently sets `present_ahead = 0`** (`nvn_gpu.cpp:1339-1341`) [agent]. That experiment changed two variables, so
"both got worse" does not rule the mirror out. The decisive run is `mirror_capture = 1, mirror_gfx_storage_writeback = 1,
present_ahead = 0`: with no lead, no write-back can be in flight at the next capture — check the 10 s line says
`in-flight GPU bytes left out 0 KiB`. If the smoke still alternates there, no mirror data can be stale and the cause is the
game's cadence or conditional culling.

### 3.2 Conditional rendering: opposite default to the console — **[verified]**, high
`conditional_render_enabled` (6929-6935) returns **true** whenever either counter word is unknown; a query-backed report
is explicitly `kReportUnknown` (6897), and any other address is read straight from guest memory with no staleness check.
XC3 gates most of its `ClearColor` commands with this (the Switch 1 project's own note, `nvn_api_cmd.c:638-639`), and
`Op::SetRenderEnable` gates clears as well as draws (`6960`). A wrongly-evaluated condition therefore wipes or preserves a
render target on alternate frames — the exact drawn/not-drawn signature. Console semantics: a report from an unfinished
submission counts as 0. **Fix:** resolve conditions at the point of use (not once and cached), treat unknown as 0 in the
same way, and log `{address, mode, a, b, decided, known}` for the first ~100.

### 3.3 Samples-passed is written CPU-side, so same-submission consumers read a placeholder — high value
`report_from_query` writes `{0, timestamp}` into the pool and only later completes it by GPU copy; the Switch 1 project's
`61e8e00` writes the exact 64-bit count into the counter buffer **on the GPU** precisely so XC3's volumetric cloud and
atmospheric fog shaders read the current frame. Our own comment (`nvn_replay.cpp:6733-6737`) already names the symptom:
"flames, smoke and water reflections flickering in and out". **Fix:** write the query result into the counter buffer in the
same submission (a small compute/copy from the query pool) and make conditional consumers read that.

### 3.4 The TAAU kills history exactly where the effect is — **[verified]**, medium-high
`scripts/gen_taau_shaders.py:192`: `hw *= 1 − clamp(mask)`; the mask is the game's `nvnDlssParametersSetBiasCurrentColorMask`
(`api_dlss_replay.cpp:763`). Any pixel the game marks gets **zero** history, so a half-rate effect shows its drawn frame
and a history-free frame in between — and `[dlss] history_weight` cannot fix it, which is exactly what the test showed.
**Fix:** use the mask as a bias (`a = max(a, mask)` / partial history) rather than zeroing, or drop it for an A/B.

### 3.5 The TAAU ignores the game's LDR flag — medium
XC3 passes `flags 0x3` (`kDlssFlagLdr`) but `TaauFrame` has no `ldr` field (`extras/taau.h`), so the shader always runs
the HDR tonemap-based neighbourhood statistics (`gen_taau_shaders.py:72,126`) on display-referred input. Clip distances
tuned for linear values reject more pixels than intended → extra flicker on high-contrast effect pixels, with no gamma
error. **Fix:** carry `ldr` into `TaauFrame` and skip/neutralise the tonemap when set.

### 3.6 Feedback snapshot reused across draws and submissions — **[verified]**, medium
`fb_reuse` (2249-2256) makes every self-sampling draw after the first reuse the snapshot taken *before* the first draw, and
`g_fb_valid` is not scoped to a submission (swept only every 128 submissions). A pass that accumulates into a target it
also samples shows only the first draw's contribution, and can sample a previous frame's copy. The comment says this
matches console texture-cache semantics for 96 ground decals, so it is deliberate — but it is a candidate for an effect.
**Cheap test:** `[nvn] fb_reuse = 0` on the cutscene (config only).

### 3.7 One-shot passes and target identity (Switch 1 lessons)
The Switch 1 project never *loses* a one-shot draw: a draw into a target that was not rendered in the previous presented
frame **waits** instead of being skipped (`vk_exec.c:591-631`, `vk_exec_draw.c:3157-3160, 3246`), and it carries the
GPU-written content of a live image into a re-created descriptor (`vk_texture.c:90-93, 283-291, 780-905`) because XC3
re-creates ~90 transient textures per frame. Our pipeline drops instead (`nvn_pipeline.cpp:1976`) and a re-created target
starts empty, so a half-rate effect's off frame can sample black. Both are worth porting if the diagnostic says the draw is
issued but the target is wrong.

### 3.8 Engine cadence and temporal upscaling (research)
Monolith's engine runs parts of the simulation on a 30 Hz tick independent of the present interval
([nxnative frame-rate notes](https://github.com/seedds/nxnative/blob/main/docs/reference/frame-rate.md#monoliths-native-frame-interval));
community reports say XC3 particles disappear at 60 fps and stay gone. The NS2 edition is temporally upscaled
([Digital Foundry](https://www.digitalfoundry.net/reviews/xenoblade-chronicles-3-how-the-most-demanding-series-entry-flies-on-switch-2)),
so a runtime that does not replicate the temporal stage exposes sub-frame-rate effects. Cheap test:
`NXRT_NVN_PRESENT_INTERVAL_HZ=30` vs `60`.
A same-pass feedback read is a documented XC3 cause of *every-frame* alternation (brightness flips;
[nxnative](https://github.com/seedds/nxnative/blob/main/docs/reference/rendering.md#same-pass-feedback-read-through-a-snapshot)),
which our `fb_reuse`/feedback handling is the analogue of.

---

## 4. Switch 1 techniques worth porting (beyond the patches)

| Technique | Where it lives | Why |
|---|---|---|
| Per-target render history + one-shot wait | `vk_exec.c:591-631`, `vk_exec_draw.c:3157-3160, 3246` | never lose a first-frame/late-pipeline effect |
| Carry a live image's content on descriptor re-creation (`alias_copy`), never clear pool-aliased images | `vk_texture.c:90-93, 283-291, 780-905` | XC3 re-creates ~90 transient textures per frame |
| Per-range GPU→guest write-back at submission end + drop the submit-time uniform snapshot for that range | `vk_exec_draw.c:826-840`, `vk_memory.c:1162-1181`, `vk_usnap.c:1-21` | replaces our all-or-nothing `mirror_gfx_storage_writeback`; it is the fix for "writeback=1 fixes smoke, breaks others" |
| XFB counters in the game's control buffer, one u32 per buffer at 8-byte strides | `vk_exec_draw.c:2031-2103` | the game reads that buffer; ours is private |
| Feed the upscaler the game's particle/transparency reactive mask and reset history on cuts | `vk.h:119`, `vk_exec_draw.c:2393-2398, 2615-2645`, `vk_tup.c:1199-1243, 1781` | the mask is *reactivity*, not "no history"; cuts otherwise blend two shots |
| Replace the game's 2×2 reconstruction with FSR3/DLSS/CMAA2 using its motion vectors/jitter/depth, with a cutscene TAA bypass | `vk_tup.c:5-13, 1199-1243, 1437-1455` | the console's temporal stage is what hides half-rate effects |

---

## 5. Experiment queue (cheapest first)

**Config-only, one run each**
1. `[nvn] fb_reuse = 0` — does the smoke stop alternating? (rules the feedback snapshot in/out)
2. `mirror_capture = 1, mirror_gfx_storage_writeback = 1, present_ahead = 0` — confirm `in-flight GPU bytes left out 0 KiB`;
   if it still alternates, no mirror data can be stale.
3. `capture = 0, present_ahead = 1` (pinned) — isolate the mirror at equal timing; the earlier run was confounded.
4. `[nvn] snapshot_instances = 1` (forced) and `0` — stale per-instance data.
5. `NXRT_NVN_PRESENT_INTERVAL_HZ=30` vs `60` — engine cadence.
6. `[nvn] draw_log_vs=<smoke/particle VS hash>` — **is the draw issued on the missing frame?** This is the one that
   decides between "game cadence / conditional culling" and "our draw path".

**Small code changes, each with its own run**
7. Counter 13: derive `want_xfb` (or use `PRIMITIVES_GENERATED_EXT`) + per-window log.
8. XFB binding: stop the wholesale write-back.
9. Conditional render: unknown → 0, re-resolve at use, log first 100.
10. `DrawTransformFeedback`: `note_unsupported` on the zero-vertex path; use `xfb_stride()`; log mode/stride/count.
11. TAAU mask as bias (A/B), and `ldr` flag.
12. Per-instance divisor through the pipeline.

**Larger, high leverage**
13. Translator patches + re-translate into a separate cache, then A/B the cutscene (start with the five patches, then the
    rest of the NS1 set: storage-image-write-without-format, position-invariant, point-size, d16 compare).
14. Samples-passed written on the GPU into the counter buffer (NS1 `61e8e00`).
15. Per-range write-back (the NS1 design) to replace the writeback switch.

---

## 6. Ruled out — do not spend time here

- **Colour / present transfer**: resolved as the save file's settings; the SDR present is byte-correct (title 1:1).
- **The 172-byte XFB layout**: agent 5 verified the writer's layout matches the reader's vertex-attribute layout for all
  14 XFB (vs, gs) pairs in `pipeline_keys.bin`. No stride mismatch.
- **The GS `.w` zero-init fix**: in place; do not re-report.
- **The RGBX DST_ALPHA mapping**: reverted; the console reads the stored spare alpha, not 1.0 (see FINDINGS).
- **`history_weight`**: cannot help the mask/clip mechanisms, which is why it did nothing.
- **D24 depth, FMZ, fragment saturation, denormals**: no XC3 exposure (maxwell.md censuses); not worth chasing.
- **Blue-bullet shaders missing**: the early-cutscene bullets prove the shaders exist; the ten installed ones were a
  separate, real gap.

---

## 7. Data that would settle the remaining questions

1. Two consecutive presented frames traced at 11–12 s (`backend_trace_frames(2)` / `[nvn] trace_frame`), then diff the draw
   lists: is the smoke draw absent, present with count 0, or present with the right count?
2. Per-frame XFB instrumentation: Begin/End control address, whether `key.xfb` was 0, `slot_written` at each
   `DrawTransformFeedback`, counter bytes, `xfb_stride`, chosen input stride, resulting vertex count.
3. Each counter 13/14 window: pool type, whether an XFB section opened, raw `{written, needed}`.
4. `backend_unsupported_report()` at shutdown (it is written and never printed).
5. The resolved values of `mirror_capture`, `present_ahead`, `snapshot_instances`, `pool_mirror` and the DLSS upscaler for
   the exact run that showed the symptom (all are `auto` in `xc3_boot.cpp:329-338`).
6. The smoke and bullet-effect shader hashes, to target `draw_log_vs` and `[nvn] trace_snap_fmt`.

---

## Appendix — agent coverage

| Agent | Area | Headline |
|---|---|---|
| ours-effects | particle/smoke pipeline | counter 13, XFB no-op, indirect drops, TAAU mask |
| ours-mirror | pool / capture / write-back | XFB whole-binding write-back, page-vs-binding granularity, capture=0 confound |
| ours-replay | NVN replay / state | divisor, DrawXfb stride, conditional render, fb_reuse, discards |
| ours-colour-hdr | colour / upscaler | DLSS order, no post-upscale accumulation, TAAU mask and LDR flag |
| ours-shaders | translation / cache | XFB layout verified correct; ten shaders without cache metadata; latent patch gaps |
| ns1-effects | Switch 1 effects | no particle code; one-shot wait, alias carry, per-range write-back, control-buffer counters |
| ns1-renderer | Switch 1 renderer | console-parity deviations and the one-shot rule |
| ns1-docs | Switch 1 docs | translator patches, samples-passed GPU write, conditional-render default, write-back design |
| research-xc3 | web | nxnative: GS blade effect, 172-byte stride, NS2 feedback table; Monolith 30 Hz tick; same-pass feedback |
