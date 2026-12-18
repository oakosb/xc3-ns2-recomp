// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Nintendo Switch 2 Edition: the full game module (xc3ns2_game.h).
// Wires play mode's frame boundary (`main+0x148d400`), cross-platform mouse-to-right-stick camera,
// and XC3 keyboard/mouse defaults + F1 action labels.
#include "xc3ns2_game.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include <nxrecomp/ctx.h>

#include "nxrt/config.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/render_quality.h"
#include "nxrt/services_api.h"
#include "play_game.h"
#include "play_types.h"

namespace nxrt::games::xc3ns2 {

namespace {

// Factory controls.ini for Xenoblade Chronicles 3 (Switch 2 Edition).
// All bindings live in [bindings.all] because XC3 does not yet distinguish field vs menu contexts
// (so play mode keeps Ctx::Menu; [bindings.all] applies in every context).
static const char kXc3SettingsText[] = R"INI(# Xenoblade Chronicles 3 (Switch 2 Edition) — play mode controls and display.
# Rebindable live in the F1 overlay.

[bindings.all]
# Left stick (movement / menu navigation)
W = move_forward
S = move_back
A = move_left
D = move_right
Up = move_forward
Down = move_back
Left = move_left
Right = move_right
# Right stick (camera; mouse also turns the camera when [mouse] camera_capture = 1)
I = look_up
K = look_down
J = look_left
L = look_right
# Face buttons (field: A interact/confirm, B jump/cancel, X main menu, Y quick move; battle: Arts)
E = btn_a
Return = btn_a
Mouse1 = btn_a
Space = btn_b
Backspace = btn_b
Escape = btn_b
Mouse3 = btn_b
X = btn_x
Tab = btn_x
Y = btn_y
1 = btn_y
2 = btn_a
3 = btn_b
4 = btn_x
# Shoulders / triggers (L/R target, ZL shortcuts & character switch, ZR fusion / tactics)
F = btn_l
G = btn_r
Q = btn_zl
R = btn_zr
# System (Plus = pause / Chain Attack / skip, Minus = map / tactics)
P = btn_plus
= = btn_plus
M = btn_minus
- = btn_minus
# D-pad (battle Master Arts, Z = Interlink / Ouroboros, menu scroll)
WheelUp = dpad_up
WheelDown = dpad_down
Z = dpad_left
C = dpad_right
# Stick clicks
V = btn_lstick
Left Ctrl = btn_rstick

[mouse]
# Mouse drives the right-stick camera and its buttons act as A/B above; keep menu_cursor off so
# left click is not consumed by touch emulation.
menu_cursor = 0

[display]
anisotropy = 16
)INI";

// Additions applied automatically when upgrading an older controls.ini (defaults_rev < 4) that was
// created before xc3ns2 supplied factory defaults.
static const play::GameDefaultAddition kXc3Additions[] = {
    {4, play::Ctx::All, "W", play::Act::MoveForward},
    {4, play::Ctx::All, "S", play::Act::MoveBack},
    {4, play::Ctx::All, "A", play::Act::MoveLeft},
    {4, play::Ctx::All, "D", play::Act::MoveRight},
    {4, play::Ctx::All, "Up", play::Act::MoveForward},
    {4, play::Ctx::All, "Down", play::Act::MoveBack},
    {4, play::Ctx::All, "Left", play::Act::MoveLeft},
    {4, play::Ctx::All, "Right", play::Act::MoveRight},
    {4, play::Ctx::All, "I", play::Act::LookUp},
    {4, play::Ctx::All, "K", play::Act::LookDown},
    {4, play::Ctx::All, "J", play::Act::LookLeft},
    {4, play::Ctx::All, "L", play::Act::LookRight},
    {4, play::Ctx::All, "E", play::Act::BtnA},
    {4, play::Ctx::All, "Return", play::Act::BtnA},
    {4, play::Ctx::All, "Mouse1", play::Act::BtnA},
    {4, play::Ctx::All, "Space", play::Act::BtnB},
    {4, play::Ctx::All, "Backspace", play::Act::BtnB},
    {4, play::Ctx::All, "Escape", play::Act::BtnB},
    {4, play::Ctx::All, "Mouse3", play::Act::BtnB},
    {4, play::Ctx::All, "X", play::Act::BtnX},
    {4, play::Ctx::All, "Tab", play::Act::BtnX},
    {4, play::Ctx::All, "Y", play::Act::BtnY},
    {4, play::Ctx::All, "1", play::Act::BtnY},
    {4, play::Ctx::All, "2", play::Act::BtnA},
    {4, play::Ctx::All, "3", play::Act::BtnB},
    {4, play::Ctx::All, "4", play::Act::BtnX},
    {4, play::Ctx::All, "F", play::Act::BtnL},
    {4, play::Ctx::All, "G", play::Act::BtnR},
    {4, play::Ctx::All, "Q", play::Act::BtnZL},
    {4, play::Ctx::All, "R", play::Act::BtnZR},
    {4, play::Ctx::All, "P", play::Act::BtnPlus},
    {4, play::Ctx::All, "=", play::Act::BtnPlus},
    {4, play::Ctx::All, "M", play::Act::BtnMinus},
    {4, play::Ctx::All, "-", play::Act::BtnMinus},
    {4, play::Ctx::All, "WheelUp", play::Act::DpadUp},
    {4, play::Ctx::All, "WheelDown", play::Act::DpadDown},
    {4, play::Ctx::All, "Z", play::Act::DpadLeft},
    {4, play::Ctx::All, "C", play::Act::DpadRight},
    {4, play::Ctx::All, "V", play::Act::BtnLStick},
    {4, play::Ctx::All, "Left Ctrl", play::Act::BtnRStick},
};

static const play::GameDefaultChange kXc3Changes[] = {
    {4, "mouse", "menu_cursor", "1", "0"},
    {4, "display", "anisotropy", "0", "16"},
};

static const play::GameActLabel kXc3Labels[] = {
    {play::Act::MoveForward, "Move Forward", "Movement"},
    {play::Act::MoveBack, "Move Back", "Movement"},
    {play::Act::MoveLeft, "Move Left", "Movement"},
    {play::Act::MoveRight, "Move Right", "Movement"},
    {play::Act::LookUp, "Camera Up", "Camera"},
    {play::Act::LookDown, "Camera Down", "Camera"},
    {play::Act::LookLeft, "Camera Left", "Camera"},
    {play::Act::LookRight, "Camera Right", "Camera"},
    {play::Act::BtnA, "Confirm / Interact / Talent Art (A)", "Buttons"},
    {play::Act::BtnB, "Cancel / Jump / Art (B)", "Buttons"},
    {play::Act::BtnX, "Main Menu / Art (X)", "Buttons"},
    {play::Act::BtnY, "Quick Move / Art (Y)", "Buttons"},
    {play::Act::BtnL, "Target Prev (L)", "Buttons"},
    {play::Act::BtnR, "Target Next (R)", "Buttons"},
    {play::Act::BtnZL, "Shortcut / Switch (ZL)", "Buttons"},
    {play::Act::BtnZR, "Fusion / Tactics (ZR)", "Buttons"},
    {play::Act::BtnPlus, "Pause / Chain Attack (+)", "Buttons"},
    {play::Act::BtnMinus, "Map / Tactics (-)", "Buttons"},
    {play::Act::BtnLStick, "Left Stick Click", "Buttons"},
    {play::Act::BtnRStick, "Reset Camera / Auto-Run (R3)", "Buttons"},
    {play::Act::DpadUp, "D-Pad Up / Master Art", "D-Pad"},
    {play::Act::DpadDown, "D-Pad Down / Master Art", "D-Pad"},
    {play::Act::DpadLeft, "D-Pad Left / Interlink", "D-Pad"},
    {play::Act::DpadRight, "D-Pad Right / Master Art", "D-Pad"},
};

const play::GameVocabulary& xc3_vocabulary() {
    static const play::GameVocabulary v = [] {
        play::GameVocabulary g;
        g.labels = kXc3Labels;
        g.label_count = static_cast<unsigned>(sizeof kXc3Labels / sizeof kXc3Labels[0]);
        return g;
    }();
    return v;
}

const play::GameDefaults& xc3_play_defaults() {
    static const play::GameDefaults d = [] {
        play::GameDefaults g;
        g.settings_text = kXc3SettingsText;
        g.defaults_rev = 4;
        g.additions = kXc3Additions;
        g.addition_count = static_cast<unsigned>(sizeof kXc3Additions / sizeof kXc3Additions[0]);
        g.vocabulary = &xc3_vocabulary();
        g.changes = kXc3Changes;
        g.change_count = static_cast<unsigned>(sizeof kXc3Changes / sizeof kXc3Changes[0]);
        return g;
    }();
    return d;
}

// The primary view's resolution record is selected by the render context. Other views have
// their own sizes, including the fixed-size targets used by the title screen and overlays.
constexpr uint64_t kActiveDimensions = 0xb40;
constexpr uint64_t kWidth = 0x18, kHeight = 0x1c, kViewIndex = 0x4c;
constexpr uint64_t kBaseWidth = 0x28, kBaseHeight = 0x2c;
constexpr uint64_t kSecondaryWidth = 0x3c, kSecondaryHeight = 0x40;
constexpr uint64_t kRenderRatio = 0xabc, kRenderPercent = 0xac4, kTimingFeedback = 0xac8;
constexpr uint64_t kRebuildStage = 0xaf8, kRebuildFrames = 0xafc;

struct RenderSize {
    uint32_t width = 0, height = 0;
};
RenderSize g_render_size;
RenderSize g_output_size;
uint64_t g_rebuild_view = 0;
uint32_t g_rebuild_stage = 0;
uint64_t g_main_base = 0;
float g_uw_aspect = 16.0f / 9.0f;
bool g_uw_active = false;
std::array<uint32_t, 10> g_render_hooks{};
std::atomic<double> g_last_cutscene_hz{0.0};

template<typename T>
T guest_read(uint64_t at) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof value);
    return value;
}

template<typename T>
void guest_write(uint64_t at, T value) {
    std::memcpy(reinterpret_cast<void*>(at), &value, sizeof value);
}

bool primary_dimensions(uint64_t dims) {
    return dims && mem::is_mapped(dims, kViewIndex + sizeof(uint32_t)) && guest_read<uint32_t>(dims + kViewIndex) == 0;
}

// Resolution/scaling trace. The pinned size is only half the story: what matters when the picture is missing or
// mis-scaled is whether the guest agrees, so this reports the guest's own base and target dimensions next to the
// sizes the runtime forced, and the scale ratio derived from them. Logged only when the state changes (plus a short
// burst at the start), because keep_scene_size runs every frame and a per-frame line would drown the log. Set
// NXRT_XC3_RES_TRACE=1 to also print every change after the burst (a resolution is changed by the F1 menu, then
// the state settles, so the burst usually covers it).
void log_resolution_state(uint64_t dims, uint64_t view, uint32_t stage) {
    struct Prev { uint32_t base_w, base_h, w, h, sec_w, sec_h, stage, out_w, out_h; bool valid; };
    static Prev prev{};
    static int burst = 0;
    const uint32_t base_w = guest_read<uint32_t>(dims + kBaseWidth);
    const uint32_t base_h = guest_read<uint32_t>(dims + kBaseHeight);
    const uint32_t w = guest_read<uint32_t>(dims + kWidth);
    const uint32_t h = guest_read<uint32_t>(dims + kHeight);
    const uint32_t sec_w = guest_read<uint32_t>(dims + kSecondaryWidth);
    const uint32_t sec_h = guest_read<uint32_t>(dims + kSecondaryHeight);
    const bool same = prev.valid && prev.base_w == base_w && prev.base_h == base_h && prev.w == w && prev.h == h &&
                      prev.sec_w == sec_w && prev.sec_h == sec_h && prev.stage == stage &&
                      prev.out_w == g_output_size.width && prev.out_h == g_output_size.height;
    const bool verbose = config_get_bool("xc3", "res_trace", false);
    if (same) return;
    if (burst > 4 && !verbose) {
        // Keep the first few states (boot, title, scene) and then only speak when the sizes themselves move, not
        // when the rebuild stage cycles through 0..4 on the way to the same picture.
        static Prev sizes{};
        const bool size_same = sizes.valid && sizes.base_w == base_w && sizes.base_h == base_h && sizes.w == w &&
                               sizes.h == h && sizes.sec_w == sec_w && sizes.sec_h == sec_h &&
                               sizes.out_w == g_output_size.width && sizes.out_h == g_output_size.height;
        if (size_same) return;
        sizes = Prev{base_w, base_h, w, h, sec_w, sec_h, stage, g_output_size.width, g_output_size.height, true};
    } else {
        ++burst;
    }
    prev = Prev{base_w, base_h, w, h, sec_w, sec_h, stage, g_output_size.width, g_output_size.height, true};
    const double rx = base_w ? static_cast<double>(w) / base_w : 0.0;
    const double ry = base_h ? static_cast<double>(h) / base_h : 0.0;
    NXLOG_I("xc3ns2", "resolution: pinned %ux%u, output %ux%u, guest base %ux%u -> target %ux%u (secondary %ux%u), "
                      "ratio %.3fx%.3f, rebuild stage %u",
            g_render_size.width, g_render_size.height, g_output_size.width, g_output_size.height,
            base_w, base_h, w, h, sec_w, sec_h, rx, ry, stage);
    if (base_w && base_h && (w > base_w || h > base_h)) {
        // A target larger than the guest's own base is not a scale-up the game's pipeline expects anywhere.
        NXLOG_W("xc3ns2", "resolution: the target (%ux%u) is larger than the guest's base (%ux%u); the console never "
                          "renders above its base, so this path has no reference to compare against",
                w, h, base_w, base_h);
    }
    (void)view;
}

uint64_t active_dimensions(uint64_t render) {
    const uint64_t at = render + kActiveDimensions;
    return mem::is_mapped(at, sizeof(uint64_t)) ? guest_read<uint64_t>(at) : 0;
}

void pin_target_creation(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = c->x[8];
    if (!primary_dimensions(dims)) return;
    guest_write(dims + kWidth, g_render_size.width);
    guest_write(dims + kHeight, g_render_size.height);
    guest_write(dims + 0x20, g_render_size.width);
    guest_write(dims + 0x24, g_render_size.height);
    guest_write(dims + kSecondaryWidth, g_render_size.width);
    guest_write(dims + kSecondaryHeight, g_render_size.height);
    const uint32_t pixels = g_render_size.width * g_render_size.height;
    guest_write(dims + 0x30, pixels);
    guest_write(dims + 0x44, pixels);
}

void disable_timing_feedback(::Ctx* c, uint64_t, void*) {
    const uint64_t at = c->x[0] + kTimingFeedback;
    if (primary_dimensions(c->x[8]) && mem::is_mapped(at, 1)) guest_write(at, uint8_t{0});
}

void keep_scene_size(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = active_dimensions(c->x[19]);
    if (!primary_dimensions(dims)) return;
    uint64_t view = 0;
    // Keep the view's shader ratios in sync with the dimensions used by its targets.
    const uint64_t index = c->x[22] + 0x88;
    const uint64_t table = c->x[29] - 0x40;
    if (mem::is_mapped(index, 4) && mem::is_mapped(table, 8)) {
        const uint64_t slot = guest_read<uint64_t>(table) + 8ull * guest_read<uint32_t>(index);
        const uint32_t base_w = guest_read<uint32_t>(dims + kBaseWidth);
        const uint32_t base_h = guest_read<uint32_t>(dims + kBaseHeight);
        if (base_w && base_h && mem::is_mapped(slot, 8)) {
            view = guest_read<uint64_t>(slot);
            if (mem::is_mapped(view + kRenderRatio, 12)) {
                const float rx = static_cast<float>(g_render_size.width) / base_w;
                const float ry = static_cast<float>(g_render_size.height) / base_h;
                guest_write(view + kRenderRatio, rx);
                guest_write(view + kRenderRatio + 4, ry);
                const uint32_t px = static_cast<uint32_t>(rx * 100.0f);
                const uint32_t py = static_cast<uint32_t>(ry * 100.0f);
                guest_write(view + kRenderPercent, px | (py << 8));
            }
        }
    }
    const bool size_mismatch = guest_read<uint32_t>(dims + kWidth) != g_render_size.width ||
                               guest_read<uint32_t>(dims + kHeight) != g_render_size.height ||
                               guest_read<uint32_t>(dims + kSecondaryWidth) != g_render_size.width ||
                               guest_read<uint32_t>(dims + kSecondaryHeight) != g_render_size.height;
    const bool forced = (c->x[21] & 1) != 0;
    log_resolution_state(dims, view,
                         (view && mem::is_mapped(view + kRebuildStage, 6)) ? guest_read<uint32_t>(view + kRebuildStage) : 0u);
    // Double- and triple-buffered scene targets rebuild one frame slot per stage (stages 1..3),
    // whereas stage 0 rebuilds every slot in one pass. Letting stage 2/3 finish avoids leaving
    // the alternate ping-pong slot at the boot-time half resolution.
    if (view && mem::is_mapped(view + kRebuildStage, 6)) {
        const uint32_t stage = guest_read<uint32_t>(view + kRebuildStage);
        if (size_mismatch || forced) {
            if (stage == 0) {
                g_rebuild_view = 0;
                g_rebuild_stage = 0;
            } else {
                g_rebuild_view = view;
                g_rebuild_stage = 1;
                guest_write<uint32_t>(view + kRebuildStage, 1);
                guest_write<int16_t>(view + kRebuildFrames, 2);
            }
            c->x[0] = 1;
            return;
        }
        if (g_rebuild_view == view && g_rebuild_stage > 0 && g_rebuild_stage < 3) {
            ++g_rebuild_stage;
            guest_write<uint32_t>(view + kRebuildStage, g_rebuild_stage);
            guest_write<int16_t>(view + kRebuildFrames, static_cast<int16_t>(3 - g_rebuild_stage));
            c->x[0] = 1;
            return;
        }
        if (g_rebuild_view == view) {
            g_rebuild_view = 0;
            g_rebuild_stage = 0;
        }
        // Keep stage idle (4) with 1 frame left so f_71010792b0 takes its fast no-op path
        // instead of re-entering DRS ratio evaluation against the pinned ratio every frame.
        guest_write<uint32_t>(view + kRebuildStage, 4);
        guest_write<int16_t>(view + kRebuildFrames, 1);
        c->x[0] = 0;
        return;
    }
    // The guest uses this return value to decide whether to rebuild the scene targets.
    c->x[0] = size_mismatch;
}

void pin_alternate_resize(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = c->x[8];
    if (!primary_dimensions(dims)) return;
    guest_write(dims + kWidth, g_render_size.width);
    guest_write(dims + kHeight, g_render_size.height);
    c->v[2].f[0] = 1.0f;
    c->v[3].f[0] = 1.0f;
}

int write_scene_size(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = c->x[1] - kWidth;
    if (!primary_dimensions(dims) || c->x[2] != dims + kHeight ||
        c->x[3] != dims + kSecondaryWidth || c->x[4] != dims + kSecondaryHeight)
        return 0;
    guest_write(dims + kWidth, g_render_size.width);
    guest_write(dims + kHeight, g_render_size.height);
    guest_write(dims + kSecondaryWidth, g_render_size.width);
    guest_write(dims + kSecondaryHeight, g_render_size.height);
    return 1;
}

int use_full_size_effects(::Ctx* c, uint64_t, void*) {
    // The guest uses this selector for both allocation and rendering. At a fixed
    // scene size the half-size path can still use the full-size projection and
    // crop the scene before reconstruction. Keep both paths at the scene size.
    c->x[0] = 0;
    return 1;
}

void check_reconstruction_output(::Ctx* c, uint64_t, void*) {
    // At this branch the scene dimensions match the cached dimensions. At native
    // resolution they can match on the first update, while the output is still 8x8.
    if (!c->Z) return;
    const uint64_t target = c->x[19];
    if (!mem::is_mapped(target, 0x40)) return;
    const uint64_t render = guest_read<uint64_t>(target);
    if (!primary_dimensions(active_dimensions(render))) return;
    const uint64_t output_size = guest_read<uint64_t>(target + 8) + 0x1914;
    if (!mem::is_mapped(output_size, 8)) return;
    const uint32_t width = guest_read<uint32_t>(output_size);
    const uint32_t height = guest_read<uint32_t>(output_size + 4);
    if (width > 8 && height > 8 &&
        (width != guest_read<uint32_t>(target + 0x38) || height != guest_read<uint32_t>(target + 0x3c))) {
        c->Z = 0;
    }
}

void remove_render_hooks() {
    for (uint32_t& hook : g_render_hooks) {
        if (hook) hook_remove(hook);
        hook = 0;
    }
    g_rebuild_view = 0;
    g_rebuild_stage = 0;
    g_uw_active = false;
    if (g_last_cutscene_hz.exchange(0.0, std::memory_order_relaxed) != 0.0) {
        set_present_interval_hz(0.0);
    }
}

// Unlocked FPS variable timestep (main+0x10d08 inside f_7100010ca0):
// XC3 NS2 computes step = 1 / (60 / vsync) and clamps measured dt to [step, 1/15].
// Below 1/60 s (e.g. 90/120/144/240 fps) that lower clamp forces dt = 1/60 s, running the game
// fast. Replacing v0 with the real wall-clock dt from *[main+0x1b0ca20] + 12188 when bit 2 of
// [x19 + 508] (fixed-step cutscene flag) is clear keeps physics, movement, combat and animations
// at 1.0x real time at any frame rate, while holding fixed-step cutscenes to their native 30/60 Hz.
void frame_step_realtime(::Ctx* c, uint64_t, void*) {
    const uint64_t obj = c->x[19];
    if (!obj || !mem::is_mapped(obj + 508, 28)) return;
    const uint32_t flags = guest_read<uint32_t>(obj + 508);
    const bool fixed_step = (flags & 4u) != 0;
    if (fixed_step) {
        const int32_t base_fps = guest_read<int32_t>(obj + 528);
        const double cap = (base_fps >= 20 && base_fps <= 60) ? static_cast<double>(base_fps) : 60.0;
        if (g_last_cutscene_hz.exchange(cap, std::memory_order_relaxed) != cap) {
            set_present_interval_hz(cap);
        }
        return;
    }
    if (g_last_cutscene_hz.exchange(0.0, std::memory_order_relaxed) != 0.0) {
        set_present_interval_hz(0.0);
    }
    const uint64_t clock_ptr_addr = g_main_base + 0x1b0ca20ull;
    if (!mem::is_mapped(clock_ptr_addr, 8)) return;
    const uint64_t clock_obj = guest_read<uint64_t>(clock_ptr_addr);
    if (!clock_obj || !mem::is_mapped(clock_obj + 12188, 4)) return;
    const float raw_dt = guest_read<float>(clock_obj + 12188);
    if (raw_dt > 0.0f && raw_dt < c->v[0].f[0]) {
        c->v[0].f[0] = std::clamp(raw_dt, 1.0f / 1000.0f, 1.0f / 15.0f);
    }
}

// Ultrawide / 16:10 camera perspective setter (f_71011f8950): writes {fov, aspect, near, far} to [cam + 1056..1071].
int patch_camera_params(::Ctx* c, uint64_t, void*) {
    if (!g_uw_active || !c->x[0] || !c->x[1]) return 0;
    if (!mem::is_mapped(c->x[1], 16) || !mem::is_mapped(c->x[0] + 1056, 16)) return 0;
    float p[4];
    std::memcpy(p, reinterpret_cast<const void*>(c->x[1]), 16);
    if (p[1] >= 1.70f && p[1] <= 1.85f) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            NXLOG_I("xc3ns2", "ultrawide: patched ScnObjCam aspect %.4f -> %.4f", p[1], g_uw_aspect);
        }
        p[1] = g_uw_aspect;
    }
    std::memcpy(reinterpret_cast<void*>(c->x[0] + 1056), p, 16);
    return 1;
}

// Fallback for cameras whose aspect was initialized directly without calling f_71011f8950 (f_71011fec50).
int patch_camera_projection(::Ctx* c, uint64_t, void*) {
    if (!g_uw_active || !c->x[1] || !mem::is_mapped(c->x[1] + 64, 8)) return 0;
    const uint64_t cam = guest_read<uint64_t>(c->x[1] + 64);
    if (!cam || !mem::is_mapped(cam + 1060, 4)) return 0;
    const float asp = guest_read<float>(cam + 1060);
    if (asp >= 1.70f && asp <= 1.85f) {
        guest_write(cam + 1060, g_uw_aspect);
    }
    return 0;
}

void install_render_hooks(uint64_t base, const play::DisplaySettings&, int, int) {
    remove_render_hooks();
    g_main_base = base;
    const std::string key = config_get_str("upscale", "render_quality", "native");
    const RenderQualityMode* quality = render_quality_mode(key.c_str());
    // A share of 0 is the "console" mode, which the F1 page describes as "the game's own dynamic resolution". It used to fall
    // through to `native` below, so there was no way to leave the sizing to the guest at all: every mode pinned the scene to
    // (a share of) the output, which caps the 3D at 1920x1080 by the clamp in clamp_xc3_scene and overrides the game's own
    // dynamic resolution. With the scene hooks left out the guest sizes its targets, which is what a build without them does.
    const bool dynamic_scene = !quality || quality->share <= 0.0;
    if (dynamic_scene) quality = &kRenderQualityModes[0];   // the arithmetic below still needs a mode
    const int out_h = play::render_output_height();
    int out_w = out_h * 16 / 9;
    {
        const std::string am = config_get_str("am", "resolution", "");
        const size_t xpos = am.find_first_of("xX");
        if (xpos != std::string::npos) {
            const int pw = std::atoi(am.c_str());
            if (pw >= 640 && pw <= 7680) out_w = pw;
        }
    }
    const float out_asp = static_cast<float>(out_w) / static_cast<float>(out_h);
    g_uw_aspect = out_asp;
    g_uw_active = (out_asp > 1.85f || out_asp < 1.72f);
    g_output_size = {static_cast<uint32_t>(out_w), static_cast<uint32_t>(out_h)};
    // XC3's DLSS network (method 0, up to 2x) stays at 1920x1080 and rejects inputs outside 960x540..1920x1080.
    // Clamp against that fixed network range, not just a share of the window (50% at 720p would be too small).
    const int scene_base_w = g_uw_active ? std::min(out_w, out_h * 16 / 9) : out_w;
    const double share = clamp_xc3_scene_share(scene_base_w, out_h, quality->share);
    g_render_size = {static_cast<uint32_t>(fixed_render_dimension(scene_base_w, share)),
                     static_cast<uint32_t>(fixed_render_dimension(out_h, share))};
    // Never pin a scene larger than the guest will build (clamp_xc3_scene documents the measurement): the target would
    // stay at 1920x1080 with a half-size secondary buffer, `size_mismatch` would never clear, and the rebuild would
    // restart every frame - a stall on an iGPU, a black world with the UI still drawn elsewhere.
    {
        const uint32_t asked_w = g_render_size.width, asked_h = g_render_size.height;
        int clamp_w = static_cast<int>(asked_w), clamp_h = static_cast<int>(asked_h);
        if (clamp_xc3_scene(clamp_w, clamp_h)) {
            g_render_size.width = static_cast<uint32_t>(clamp_w);
            g_render_size.height = static_cast<uint32_t>(clamp_h);
        NXLOG_W("xc3ns2", "fixed scene %ux%u is above the %ux%u the guest will build: pinning %ux%u instead and "
                          "letting the game's 0794 blit scale it into the %dx%d output (a scene larger than 1920x1080 "
                          "never converges - the target stays at 1920x1080 and the rebuild restarts every frame)",
                asked_w, asked_h, kXc3SceneMaxWidth, kXc3SceneMaxHeight, g_render_size.width, g_render_size.height,
                out_w, out_h);
        }
    }
    if (quality->share < share) {
        NXLOG_W("xc3ns2", "render_quality=%s (%.0f%%) clamped to %.0f%% (%ux%u) because XC3's DLSS network requires input within %ux%u..%ux%u",
                quality->key, quality->share * 100.0, share * 100.0, g_render_size.width, g_render_size.height,
                kXc3SceneMinWidth, kXc3SceneMinHeight, kXc3SceneMaxWidth, kXc3SceneMaxHeight);
    }
    nvn::set_game_viewport_info(dynamic_scene ? static_cast<uint32_t>(out_w) : g_render_size.width,
                                dynamic_scene ? static_cast<uint32_t>(out_h) : g_render_size.height,
                                static_cast<uint32_t>(out_w), static_cast<uint32_t>(out_h), g_uw_active);
    const bool unlocked_fps = config_get_bool("xc3", "unlocked_fps", true);
    g_render_hooks = {
        dynamic_scene ? 0u : hook_add_inline(base + 0xfec414, pin_target_creation),
        dynamic_scene ? 0u : hook_add_inline(base + 0xfed068, disable_timing_feedback),
        dynamic_scene ? 0u : hook_add_inline(base + 0xfed098, keep_scene_size),
        dynamic_scene ? 0u : hook_add_inline(base + 0xfed180, pin_alternate_resize),
        dynamic_scene ? 0u : hook_add_entry(base + 0x1079770, write_scene_size),
        dynamic_scene ? 0u : hook_add_inline(base + 0x10749ac, check_reconstruction_output),
        dynamic_scene ? 0u : hook_add_entry(base + 0x107a170, use_full_size_effects),
        unlocked_fps ? hook_add_inline(base + 0x10d08, frame_step_realtime) : 0u,
        g_uw_active ? hook_add_entry(base + 0x11f8950, patch_camera_params) : 0u,
        g_uw_active ? hook_add_entry(base + 0x11fec50, patch_camera_projection) : 0u,
    };
    if (dynamic_scene)
        NXLOG_I("xc3ns2", "scene: the game's own dynamic resolution (no pin, render_quality=console), output %dx%d%s, "
                          "unlocked_fps=%d",
                out_w, out_h, g_uw_active ? " [ultrawide]" : "", unlocked_fps ? 1 : 0);
    else {
        NXLOG_I("xc3ns2", "fixed primary scene %ux%u (%s), output %dx%d%s, unlocked_fps=%d",
                g_render_size.width, g_render_size.height, quality->key, out_w, out_h,
                g_uw_active ? " [ultrawide]" : "", unlocked_fps ? 1 : 0);
        // The console's handheld mode runs the game's own dynamic resolution at a 1080p output (~468p internal in XC3 NS2).
        // Pinning a smaller scene there is not a path the guest has: it keeps rebuilding its targets against the pin (rebuild
        // stage 1-2-3-1-4 every frame), and the footprint grows until Android's low-memory killer ends the process (measured:
        // RSS 7 GB and LOW_MEMORY in dumpsys activity exit-info after ~45 s, against 1.7-2 GB in console mode).
        if (!nxrt::services::amctl::docked())
            NXLOG_W("xc3ns2", "handheld: a fixed render size (%s) is not the console's handheld path; it keeps the guest rebuilding its "
                              "targets and the memory footprint grows until the process is killed. Use render_quality=console for "
                              "handheld",
                    quality->key);
    }
}

const play::GamePlay& xc3_game_play() {
    static const play::GamePlay p = [] {
        play::GamePlay t;
        t.frame_update = kFrameUpdate;
        t.mouse_right_stick = true;
        t.fixed_render_resolution = true;
        t.install_render = &install_render_hooks;
        t.remove = &remove_render_hooks;
        return t;
    }();
    return p;
}

}  // namespace

const game::Info& full_info() {
    static const game::Info info = [] {
        game::Info g = core_info();
        g.play_defaults = &xc3_play_defaults();
        g.play = &xc3_game_play();
        return g;
    }();
    return info;
}

}  // namespace nxrt::games::xc3ns2

void nxrt_register_game_xc3ns2() { nxrt::game::set_current(&nxrt::games::xc3ns2::full_info()); }
