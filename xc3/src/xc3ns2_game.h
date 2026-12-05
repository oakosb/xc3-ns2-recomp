// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Nintendo Switch 2 Edition: the game boundary (docs/GAME_BOUNDARY.md).
//
// Mirrors xc2ns2_game.h for the XC3 target.
//   nxrt_game_xc3ns2_data   identity and file names (pure data; the launcher can link it alone)
//   nxrt_game_xc3ns2_core   + title facts read from main.npdm (links nxrt)
#pragma once

#include <cstdint>

#include "nxrt/game.h"

void nxrt_register_game_xc3ns2();
void nxrt_register_game_xc3ns2_core();
void nxrt_register_game_xc3ns2_data();

namespace nxrt::games::xc3ns2 {
const game::Info& data_info();     // xc3ns2_data.cpp
const game::Info& core_info();     // xc3ns2_core.cpp
}  // namespace nxrt::games::xc3ns2
