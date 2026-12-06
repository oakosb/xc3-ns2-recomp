// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Nintendo Switch 2 Edition: the game boundary (docs/GAME_BOUNDARY.md).
//
//   nxrt_game_xc3ns2_data   identity and file names (pure data; the launcher can link it alone)
//   nxrt_game_xc3ns2_core   + title facts read from main.npdm and test-tooling frame hook (links nxrt)
//   nxrt_game_xc3ns2        + play-mode frame hook, mouse camera, and XC3 default bindings (links nxrt_gfx)
#pragma once

#include <cstdint>

#include "nxrt/game.h"

void nxrt_register_game_xc3ns2();
void nxrt_register_game_xc3ns2_core();
void nxrt_register_game_xc3ns2_data();

namespace nxrt::games::xc3ns2 {
// Main-thread per-frame loop body (called in `while (f_710148d400())` inside f_7101481500 <- f_7100013260 <- nnMain).
// Hooked via repo/xc3/sites/sites-main.txt (`entryhook 710148d400`).
constexpr uint64_t kFrameUpdate = 0x148d400;

const game::Info& data_info();     // xc3ns2_data.cpp
const game::Info& core_info();     // xc3ns2_core.cpp
const game::Info& full_info();     // xc3ns2_game.cpp
}  // namespace nxrt::games::xc3ns2
