// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Nintendo Switch 2 Edition: the full game module (xc3ns2_game.h).
// Wires play mode's frame boundary (`main+0x148d400`), cross-platform mouse-to-right-stick camera,
// and XC3 keyboard/mouse defaults + F1 action labels.
#include "xc3ns2_game.h"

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

const play::GamePlay& xc3_game_play() {
    static const play::GamePlay p = [] {
        play::GamePlay t;
        t.frame_update = kFrameUpdate;
        t.mouse_right_stick = true;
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
