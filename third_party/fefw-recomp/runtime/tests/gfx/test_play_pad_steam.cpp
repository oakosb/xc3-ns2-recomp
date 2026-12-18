// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode pad mapping for pads SDL opens but cannot map (issue #6: the Steam Controller under Steam Input, a virtual pad). The
// device's own joystick bits carry the input then, and map_pad falls back to them in the standard gamepad button order. Kept in its
// own group and file because tests/gfx/test_play_pad.cpp is written against a game module's defaults (Metroid's label mode) and is
// not compiled in this tree.
#include "test_framework.h"

#include <cstdint>

#include "play/pad_map.h"
#include "nxrt/config.h"
#include "nxrt/input_source.h"
#include "nxrt/platform.h"

NXTEST_GROUP(play_pad_steam)

namespace {

namespace hid = nxrt::hid;
namespace platform = nxrt::platform;
namespace play = nxrt::play;

enum : uint32_t { kSouth = 0, kEast, kWest, kNorth, kBack, kGuide, kStart };

// The Xbox labels {A, B, X, Y} by position, which is what a Steam pad prints, and label mode so the expectation is unambiguous.
play::PadSettings label_mode() {
    play::PadSettings cfg;
    cfg.label_abxy = true;
    return cfg;
}

hid::NpadInput run(const platform::GamepadRaw& raw, const play::PadSettings& cfg) {
    hid::NpadInput out;
    play::map_pad(raw, cfg, &out);
    return out;
}

platform::GamepadRaw raw_state(uint32_t buttons, uint32_t raw_buttons) {
    platform::GamepadRaw raw;
    raw.buttons = buttons;
    raw.raw_buttons = raw_buttons;
    for (int i = 0; i < 4; ++i) raw.face_label[i] = static_cast<uint8_t>(i);   // A B X Y
    return raw;
}

}  // namespace

// SDL opens the device as a gamepad but reports no gamepad buttons: the raw joystick bits still arrive, in SDL's standard order.
// The fallback is opt-in ([play] raw_pad_buttons), because guessing the order can press the wrong buttons on other pads.
NXTEST(raw_joystick_buttons_are_used_when_sdl_maps_none) {
    nxrt::config_set("play", "raw_pad_buttons", "1");   // map_pad reads this once, on its first call
    const play::PadSettings cfg = label_mode();
    CHECK_EQ(run(raw_state(0, 1u << kSouth), cfg).buttons, hid::btn(hid::kBtnA));    // SOUTH prints A
    CHECK_EQ(run(raw_state(0, 1u << kEast), cfg).buttons, hid::btn(hid::kBtnB));     // EAST prints B
    CHECK_EQ(run(raw_state(0, 1u << kStart), cfg).buttons, hid::btn(hid::kBtnPlus)); // START is Plus
    CHECK_EQ(run(raw_state(0, 0), cfg).buttons, uint64_t{0});
}

// A reported gamepad button wins over the raw bit at that position: the fallback is only for a pad SDL could not map.
NXTEST(a_mapped_button_wins_over_the_raw_bit) {
    nxrt::config_set("play", "raw_pad_buttons", "1");
    const play::PadSettings cfg = label_mode();
    CHECK_EQ(run(raw_state(1u << kNorth, 1u << kSouth), cfg).buttons, hid::btn(hid::kBtnY));   // NORTH only
    CHECK_EQ(run(raw_state(1u << kSouth, 0), cfg).buttons, hid::btn(hid::kBtnA));
}
