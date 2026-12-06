# SPDX-License-Identifier: GPL-3.0-or-later
# The Xenoblade Chronicles 3 (Switch 2 Edition) game module (docs/GAME_BOUNDARY.md, xc3ns2_game.h).
#   nxrt_game_xc3ns2_data   identity, file names (pure data; the launcher links it)
#   nxrt_game_xc3ns2_core   + title facts from main.npdm and test-tooling frame hook (links nxrt)
#   nxrt_game_xc3ns2        + play-mode frame hook, mouse camera, and default bindings (links nxrt_gfx)
set(_g "${CMAKE_CURRENT_SOURCE_DIR}")
set(_rt "${PROJECT_SOURCE_DIR}")

add_library(nxrt_game_xc3ns2_data STATIC "${_g}/xc3ns2_data.cpp")
target_include_directories(nxrt_game_xc3ns2_data PUBLIC "${_rt}/include" "${_rt}/games" "${_g}")
target_compile_features(nxrt_game_xc3ns2_data PUBLIC cxx_std_20)

add_library(nxrt_game_xc3ns2_core STATIC "${_g}/xc3ns2_core.cpp")
target_link_libraries(nxrt_game_xc3ns2_core PUBLIC nxrt_game_xc3ns2_data nxrt)

if(TARGET nxrt_gfx)
    add_library(nxrt_game_xc3ns2 STATIC "${_g}/xc3ns2_game.cpp")
    target_include_directories(nxrt_game_xc3ns2 PUBLIC "${_rt}/src/gfx" "${_rt}/src/gfx/play")
    target_link_libraries(nxrt_game_xc3ns2 PUBLIC nxrt_game_xc3ns2_core nxrt_gfx)
endif()
