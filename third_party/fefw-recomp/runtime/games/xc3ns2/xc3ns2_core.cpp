// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Nintendo Switch 2 Edition: the core part of the game module (the data part plus the
// title facts read from XC3's own main.npdm). Needs the runtime library, not the graphics one.
//
// main.npdm (1844 bytes, Switch 2 META) header fields, verified by reading the file:
//   +0x10  SystemResourceSize   0x0         -> the SDK takes the non-VAMM path (heap section), same as XC2
//   +0x14  (reserved)           0x6000000
//   +0x18  (reserved)           0x0
//   +0x1c  main thread stack    0x100000    -> 1 MiB, same as XC2
//   +0x20  process name         "Application"
// Priority/core are not in the Switch 2 META header the way the Switch 1 one carries them; 44 on core 0 is the
// Horizon default XC2 uses and is what the boot log will show if the game asks.
#include "xc3ns2_game.h"

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/services.h"
#include "nxrt/tt.h"

namespace nxrt::games::xc3ns2 {

namespace {

void title_defaults(services::TitleProfile& p) {
    p.program_id = data_info().program_id;
    p.name = data_info().title;
    p.display_version = data_info().version;
    p.supported_languages = data_info().languages;
    // control.nacp UserAccountSaveDataSize / JournalSize are not parsed yet: placeholders, as in XC2. The boot log
    // shows what the game actually asks for.
    p.account_save_size = 0x4000000;
    p.account_save_journal = 0x4000000;
    p.device_save_size = 0x4000000;
    p.device_save_journal = 0x4000000;
    p.main_thread_stack = 0x100000;          // main.npdm +0x1c
    p.main_thread_priority = 44;
    p.main_thread_core = 0;
    // main.npdm +0x10 reads 0, but XC3's sdk *does* use the virtual address memory manager: nothing in the ExeFS calls
    // nn::os::detail::VammManager::InitializeIfEnabled, and VammManager::AllocateAddressRegion is reached anyway (from
    // main+0x14365a0). Its allocator at manager+0x40 is then null and VammManager::GetVirtualAddressMemoryResourceUsage
    // (sdk+0x16eb30) faults reading [0x18+0xb0]. nn::os::detail::IsVirtualAddressMemoryEnabled gates the initializer on
    // svcGetInfo(16) being non-zero, so a non-zero SystemResourceSize is what makes the path work; the boot code calls
    // InitializeIfEnabled itself (XC3_NO_VAMM=1 turns that off). 0x1e000000 (480 MiB) is a plausible system-resource
    // figure and only has to be non-zero for the gate.
    p.system_resource_size = 0x1e000000;
    p.firmware = "20.0.0";                   // TODO: confirm from the SDK tags / boot log
    p.user_nickname = "Player";
    p.user_uid_hi = 0x0000000000000001ull;
    p.user_uid_lo = 0x5843334e53325263ull;  // "XC3NS2Rc"
}

uint32_t g_tt_frame_hook = 0;

void install_tt_hooks() {
    if (g_tt_frame_hook) {
        hook_remove(g_tt_frame_hook);
        g_tt_frame_hook = 0;
    }
    const uint64_t base = static_cast<uint64_t>(config_get_int("test", "game_base", static_cast<int64_t>(data_info().main_base)));
    g_tt_frame_hook = hook_add_entry(base + kFrameUpdate, [](::Ctx* c, uint64_t, void*) -> int {
        tt::frame_boundary(c);
        return 0;
    });
    NXLOG_I("tt", "xc3ns2 frame hook armed at 0x%llx (hook %u)", static_cast<unsigned long long>(base + kFrameUpdate), g_tt_frame_hook);
}

const tt::GameProbes& probes() {
    static const tt::GameProbes p = [] {
        tt::GameProbes g;
        g.install_hooks = &install_tt_hooks;
        return g;
    }();
    return p;
}

}  // namespace

const game::Info& core_info() {
    static const game::Info info = [] {
        game::Info g = data_info();
        g.title_defaults = &title_defaults;
        g.probes = &probes();
        // The game's movie module takes decoded frames from the host codec. The opening uses VP9 on libvpx.
        g.movie_video_decoder = true;
        g.movie_timestamp_return_offset = 0xf9d01c;
        g.movie_clock_ready_offset = 811;
        return g;
    }();
    return info;
}

}  // namespace nxrt::games::xc3ns2

void nxrt_register_game_xc3ns2_core() { nxrt::game::set_current(&nxrt::games::xc3ns2::core_info()); }
