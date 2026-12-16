// SPDX-License-Identifier: GPL-3.0-or-later
// xc3ns2_data: identity and file names for Xenoblade Chronicles 3 - Nintendo Switch 2 Edition.
//
// Pure data, no runtime. Mirrors xc2ns2_data.cpp for the XC3 target.
//
// Facts read from XC3's own dump (xc3_sw2.nup, package 0, program/1):
//   title id    010074F013262000   (main.npdm ACI0 offset 0x5c4)
//   program id  040074F013262001   (main.npdm ACI0 offset 0x570)
//   ExeFS       main, sdk, subsdk0, subsdk1, subsdk2, subsdk3, rtld   (all NSO0, flags 0x3f)
//   sdk         NintendoSDK 21.4.4 "Ounce"  (same SDK version as XC2; same build id for sdk/subsdk0/subsdk3/rtld)
//   middleware  NintendoSDK_NVN-21_4_4-Release, NintendoSDK_movie-21_4_4-Release (subsdk0/3),
//               NintendoSDK_DLSS-21_4_4-Release (subsdk1)
//   main        14.27 MB NSO, .text 0x1494790, build id D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1
//   data        bf3.ard / bf3.arh (XC2 uses bf2.*)
#include "xc3ns2_game.h"

namespace nxrt::games::xc3ns2 {

const game::Info& data_info() {
    static const game::Info info = [] {
        game::Info g;
        g.id = "xc3ns2";
        g.title = "Xenoblade Chronicles 3 (Switch 2 Edition)";
        g.product = "Xenoblade Chronicles 3 NS2 PC";
        g.short_title = "Xenoblade 3";
        g.program_id = 0x010074F013262000ull;
        g.version = "3.0.0";                   // control.nacp DisplayVersion, also required by the upgrade RomFS
        g.main_base =
#if defined(__ANDROID__)
            0x4000000000ull;              // Android lift base (lift.sh --android / nxrt/memory.h)
#else
            0x7100000000ull;
#endif
        // control.nacp SupportedLanguageFlag 0x190bd (0x70de) in nxrt's Language order:
        // Japanese, French, German, Italian, Spanish, Korean, British English and both Chinese variants.
        // Bits 0, 2, 3, 4, 5, 7, 12, 15, 16: 0x190bd = 1 + 4 + 8 + 16 + 32 + 128 + 1000h + 8000h + 10000h.
        g.languages = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) |
                      (1u << 7) | (1u << 12) | (1u << 15) | (1u << 16);
        g.platform = game::Platform::Switch2;
        // The exact NVN API minor is not in the ExeFS (no NNN.NN literal exists in any of the 7 modules; XC2's
        // "NVN2 231.39" lives in the driver blob, not the dump). 30 is the placeholder XC2 uses too.
        g.nvn_api_minor = 30;
        g.present_interval_hz = 0;             // XC3 paces itself; set once the boot log shows its vsync handling
        g.frame_gen_hudless_default = true;    // same family as XC2: HUD is drawn into the window texture after DLSS eval
        g.exe_name = "xc3ns2.exe";
        g.setup_exe_name = "xc3ns2_setup.exe";
        // Without a host video decoder (the Android build has neither libvpx nor dav1d): let nn::movie::Initialize succeed and fail
        // the first MediaExtractor::SetUriMedia instead, so the opening movie is skipped and the game moves on. Failing Initialize
        // itself left the game on its Auto-Saving screen waiting for the movie that never opens.
        g.movie_fail_at_open = true;
        g.launcher_ini = "xc3ns2_launcher.ini";
        g.game_ini = "xc3ns2.ini";
        g.shader_pack = "shader_cache.xc3ns2shc";
        g.save_folder = "Xenoblade3NS2RecompPC";
        g.jc2_mouse_default = "";              // auto: no pointer UI
        return g;
    }();
    return info;
}

}  // namespace nxrt::games::xc3ns2

void nxrt_register_game_xc3ns2_data() { nxrt::game::set_current(&nxrt::games::xc3ns2::data_info()); }
