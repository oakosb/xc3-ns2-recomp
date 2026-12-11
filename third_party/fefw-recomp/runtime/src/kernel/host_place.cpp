// SPDX-License-Identifier: GPL-3.0-or-later
// Placement of the runtime's own busy host threads next to the console core model (notes/threads.md).
//
// The guest threads get ideal processors on the first hardware thread of six physical cores (sched.cpp: console core 0 = main on the
// highest, the job workers next, core 5 on the lowest), with the whole pool as affinity. The render thread (nvn-render, the busiest
// thread of the process) is a plain host thread: Windows gives it an ideal processor of its own choosing, which can be the SMT sibling
// of main's. [sched] render_place moves it:
//   off (default)  leave it to Windows;
//   core5          ideal processor = console core 5's processor (the system-side core: audio and other light threads), affinity the pool;
//   apart          as core5, and its affinity leaves out the physical core of console core 0 (main's), so the two busiest threads never
//                  share a core; main's own affinity is unchanged;
//   <hex mask>     affinity = that mask (ideal = its lowest processor).
// [sched] place_log = 1 logs every registered host thread's ideal processor once the game runs (diagnostic).
// A placer thread looks for the named threads in the diag registry every 2 s for the first 120 s (the render thread starts with the
// first NVN device), applies the setting once to each, and exits.
#include <cctype>
#include <cstdlib>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "kernel_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/os.h"

namespace nxrt::kernel {
namespace {

// The physical-core mask (all SMT siblings) holding processor `p`; just that bit when the host cannot say.
uint64_t phys_core_of(int p) {
    if (p < 0 || p >= 64) return 0;
    const size_t want = os::processor_cores(nullptr, 0);
    std::vector<os::CoreInfo> cores(want);
    const size_t n = want ? os::processor_cores(cores.data(), cores.size()) : 0;
    for (size_t i = 0; i < n; ++i)
        if (cores[i].mask >> p & 1) return cores[i].mask;
    return 1ull << p;
}

int low_bit(uint64_t m) {
    for (int b = 0; b < 64; b++)
        if (m >> b & 1) return b;
    return 0;
}

// The registry gives a private handle to every registered thread (diag_threads_dup): placement needs no thread opened by id.
void place(const ThreadRecord& r, const std::string& how, const SchedInfo& si) {
    void* h = r.host_handle;
    if (!h) {
        NXLOG_W("sched", "render_place: cannot open %s (tid %u): error %lu", r.name.c_str(), r.host_tid, static_cast<unsigned long>(os::last_error()));
        return;
    }
    const int before = os::get_thread_ideal_processor(h);
    uint64_t aff = si.pool;
    int ideal = -1;
    bool dedicated = false;
    if (how == "core5" || how == "apart") {
        const int last = si.cores >= 6 ? 5 : si.cores - 1;
        ideal = low_bit(si.host_masks[last]);
        if (how == "apart") {
            aff &= ~phys_core_of(low_bit(si.host_masks[0]));
            uint64_t used_phys = 0;
            for (int i = 0; i < si.cores; ++i) used_phys |= phys_core_of(low_bit(si.host_masks[i]));
            const uint64_t spare = aff & ~used_phys;
            if (spare) {
                ideal = low_bit(spare);
                dedicated = true;
            }
        }
    } else {
        const uint64_t m = std::strtoull(how.c_str(), nullptr, 16);
        if (m) aff = m, ideal = low_bit(m);
    }
    if (!aff || ideal < 0) {
        NXLOG_W("sched", "render_place = %s: nothing to apply", how.c_str());
        return;
    }
    // Ideal processor first, affinity last: POSIX applies an ideal processor as an affinity of that one processor, so the other order
    // dropped the pool - render_place = apart asked for 0x3ff and left the render thread on processor 0, with console core 5's threads.
    os::set_thread_ideal_processor_handle(h, ideal);
    os::set_thread_affinity_handle(h, aff);
    if (how == "apart") {
        os::set_thread_priority_handle(h, os::kPriorityAboveNormal);
        os::set_thread_priority_boost_handle(h, true);
    }
    const uint64_t real = os::thread_affinity_of(h);     // what the host has, which on POSIX is not always what was asked for above
    NXLOG_I("sched", "render_place = %s: %s (tid %u) ideal processor %d -> %d, affinity %llx%s", how.c_str(), r.name.c_str(), r.host_tid, before, os::get_thread_ideal_processor(h),
            (unsigned long long)(real ? real : aff), dedicated ? " (dedicated core, above_normal)" : "");
}

void placer(std::string how, bool log) {
    std::unordered_set<uint32_t> done;
    bool logged = false;
    for (int i = 0; i < 60; i++) {
        os::sleep_ms(2000);
        const SchedInfo si = sched_info();
        if (!si.active) return;
        // Private handles (a thread that unregisters meanwhile cannot close ours); released once the pass is done.
        std::vector<ThreadRecord> recs = diag_threads_dup();
        struct Release { std::vector<ThreadRecord>& v; ~Release() { diag_threads_release(v); } } release{recs};
        if (how != "off")
            for (const ThreadRecord& r : recs)
                if (r.name == "nvn-render" && done.insert(r.host_tid).second) place(r, how, si);
        if (log && !logged && i >= 14) {        // ~30 s in: the game's threads and the runtime's pools exist
            logged = true;
            std::string line;
            for (const ThreadRecord& r : recs) {
                void* h = r.host_handle;
                if (!h) continue;
                char b[96];
                const int prio = os::get_thread_priority_handle(h);
                snprintf(b, sizeof b, " %s=%d/%s", r.name.c_str(), os::get_thread_ideal_processor(h), prio == os::kPriorityNormal ? "n" : std::to_string(prio).c_str());
                line += b;
            }
            NXLOG_I("sched", "host threads (name=ideal processor/priority):%s", line.c_str());
        }
        if ((how == "off" || !done.empty()) && (!log || logged)) return;
    }
}

}  // namespace

void install_host_placement() {
    std::string how = config_get_str("sched", "render_place", "off");
    for (char& ch : how) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool log = config_get_bool("sched", "place_log", false);
    if (how == "off" && !log) return;
    std::thread(placer, how, log).detach();
}

}  // namespace nxrt::kernel
