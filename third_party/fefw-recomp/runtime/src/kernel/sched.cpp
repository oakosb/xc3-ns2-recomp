// SPDX-License-Identifier: GPL-3.0-or-later
// Console core model. The application cores of the console (3 on Switch 1, 6 on Switch 2) are as many host processors; every guest
// thread's affinity is its core mask mapped onto them and its HOS priority is mapped onto six host priority bands with the dynamic
// boost off. One host processor per console core matters: threads of one core never run at the same time, and the current processor number
// names the thread's real core (Mario Kart World keeps per-core allocator state; with Switch 2's cores 3..5 folded onto 0..2 two cores
// shared that state and its loads crashed at a different place every run).
// Measured in smo-recomp (runtime/os/os_threads.c): free scheduling failed 4 of 6 boots in sead heap code, the console model 0 of 6.
// Config: [sched] console_cores (default 1; env NXRT_SCHED_CONSOLE_CORES), [sched] host_cpus = hexadecimal mask of host processors to use,
// [sched] pick = auto (the three fastest free physical cores, one hardware thread each) | top (the old rule: every second processor from the top of the mask).
// [sched] affinity = soft (default) | strict. strict pins each thread to its core's processor (the model above). soft makes that processor the
// thread's ideal processor and lets it run on any processor of a wide pool (every usable processor except the physical core of processor 0, where
// most DPC and interrupt work lands): the p2 soak's 100+ ms stalls were ready threads pinned to one busy processor while the machine sat idle
// (debug note 422: idle 2000+ ms of CPU in the 100 ms window, one thread of ours holding the processor the whole window). Under soft, threads
// of one console core may run at the same time and GetCurrentProcessorNumber answers the thread's ideal core.
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <bit>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/os.h"

namespace nxrt::kernel {
namespace {

std::mutex g_lock;
bool g_done = false;
SchedInfo g_info;
void* g_slot_mutex = nullptr;   // the named mutex of the processor slot this process holds (created, never owned: it marks the slot as taken)

// The host's physical cores: the logical processors of each and its efficiency class (higher = faster on a hybrid CPU; all 0 when the
// host does not say). Empty when the host cannot tell.
std::vector<os::CoreInfo> host_cores() {
    const size_t want = os::processor_cores(nullptr, 0);
    std::vector<os::CoreInfo> out(want);
    const size_t n = want ? os::processor_cores(out.data(), out.size()) : 0;
    out.resize(n);
    return out;
}

// The physical cores inside `proc`, fastest first (a hybrid CPU reports a higher efficiency class for its performance cores), each
// as the mask of ONE hardware thread of the core (its lowest) unless `full` asks for all of them: a guest thread never shares a core
// with another guest thread, and never lands on an efficiency core while a performance core is free. Empty when the query fails.
std::vector<uint64_t> cores_fastest_first(uint64_t proc, bool full = false) {
    std::vector<uint64_t> out;
    struct C { uint32_t eff; uint64_t first; };
    std::vector<C> cores;
    for (const os::CoreInfo& ci : host_cores()) {
        const uint64_t m = ci.mask & proc;
        if (m) cores.push_back({ci.efficiency_class, full ? m : m & (~m + 1)});
    }
    std::stable_sort(cores.begin(), cores.end(), [](const C& a, const C& b) { return a.eff > b.eff || (a.eff == b.eff && (a.first & (~a.first + 1)) < (b.first & (~b.first + 1))); });
    for (const C& c : cores) out.push_back(c.first);
    return out;
}

// On hybrid CPUs (e.g. Intel Alder/Raptor Lake P+E cores), returns the mask of all logical threads belonging to the
// highest-efficiency-class physical cores inside `proc`, and sets `phys_count` to the number of such physical cores.
// Returns 0 on uniform CPUs or when the query fails.
uint64_t perf_cores_mask(uint64_t proc, size_t* phys_count) {
    *phys_count = 0;
    const std::vector<os::CoreInfo> cores = host_cores();
    if (cores.empty()) return 0;
    uint32_t min_eff = cores[0].efficiency_class, max_eff = cores[0].efficiency_class;
    for (const os::CoreInfo& c : cores) {
        min_eff = std::min(min_eff, c.efficiency_class);
        max_eff = std::max(max_eff, c.efficiency_class);
    }
    if (max_eff <= min_eff) return 0;   // uniform CPU: nothing to filter
    uint64_t out = 0;
    size_t n = 0;
    for (const os::CoreInfo& c : cores) {
        if (c.mask & proc && c.efficiency_class == max_eff) { out |= c.mask & proc; ++n; }
    }
    *phys_count = n;
    return out;
}

// The processors of the physical core that holds processor 0 (processor 0 and its SMT siblings). 1 when the call fails.
uint64_t cpu0_core_mask() {
    for (const os::CoreInfo& c : host_cores())
        if (c.mask & 1) return c.mask;
    return 1;
}

int lowest_bit(uint64_t m) {
    for (int b = 0; b < 64; b++)
        if (m >> b & 1) return b;
    return 0;
}

// Slot k = the n fastest cores not taken by a lower slot (a named mutex per slot, held while the process lives). Slots of 3 and of 6
// cores have separate names, so a Switch 1 and a Switch 2 process side by side may overlap; two of one kind never do.
uint64_t take_core_slot(const std::vector<uint64_t>& cores, size_t n, int* slot_out) {
    for (size_t k = 0; k + n <= cores.size(); k += n) {
        char name[64];
        if (n == 3) snprintf(name, sizeof name, "Local\\nxrt_core_slot_%zu", k / n);
        else snprintf(name, sizeof name, "Local\\nxrt_core_slot%zu_%zu", n, k / n);
        // The slot is taken by its mutex existing: created and kept (never owned) for the life of the process.
        bool existed = false;
        void* m = os::mutex_create(false, name, &existed);
        if (!m) break;
        if (existed) { os::wait_close(m); continue; }
        if (g_slot_mutex) os::wait_close(g_slot_mutex);
        g_slot_mutex = m;
        uint64_t mask = 0;
        for (size_t i = 0; i < n; ++i) mask |= cores[k + i];
        *slot_out = static_cast<int>(k / n);
        NXLOG_I("sched", "console cores: slot %zu of %zu, the %zu-th to %zu-th fastest physical cores (mask %llx); other nxrt processes take other slots", k / n, cores.size() / n, k + 1, k + n, (unsigned long long)mask);
        return mask;
    }
    return 0;
}

// The first free slot of six processors counted from the top of `proc` (a named mutex per slot, held while the process lives), so
// several games or test processes running side by side do not share processors. One process alone takes slot 0.
uint64_t take_slot(uint64_t proc, int* slot_out) {
    int bits[64], nb = 0;
    for (int b = 63; b >= 0; b--)
        if (proc >> b & 1) bits[nb++] = b;
    const int per = 2 * (game::info().platform == game::Platform::Switch2 ? 6 : 3);   // two hardware threads per console core
    for (int k = 0; k < nb / per; k++) {
        char name[64];
        snprintf(name, sizeof name, "Local\\nxrt_console_cores_%d", k);
        // The slot is taken by its mutex existing: created and kept (never owned) for the life of the process.
        bool existed = false;
        void* m = os::mutex_create(false, name, &existed);
        if (!m) break;
        if (existed) { os::wait_close(m); continue; }
        if (g_slot_mutex) os::wait_close(g_slot_mutex);
        g_slot_mutex = m;
        uint64_t mask = 0;
        for (int i = per * k; i < per * k + per; i++) mask |= 1ull << bits[i];
        *slot_out = k;
        NXLOG_I("sched", "console cores in processor slot %d of %d (mask %llx); other nxrt processes take other slots", k, nb / per, (unsigned long long)mask);
        return mask;
    }
    NXLOG_W("sched", "every processor slot is held by other processes: sharing the top of the affinity mask");
    *slot_out = -1;
    return proc;
}

void log_model() {
    std::string m;
    char buf[32];
    for (int i = 0; i < g_info.cores; ++i) {
        snprintf(buf, sizeof buf, " %llx", (unsigned long long)g_info.host_masks[i]);
        m += buf;
    }
    if (g_info.soft)
        NXLOG_I("sched", "console core model ON, affinity soft: ideal processors (as masks)%s for cores 0..%d, every guest thread may run on processors %llx (%d of them)",
                m.c_str(), g_info.cores - 1, (unsigned long long)g_info.pool, static_cast<int>(std::popcount(static_cast<unsigned long long>(g_info.pool))));
    else
        NXLOG_I("sched", "console core model ON, affinity strict: host masks%s for cores 0..%d", m.c_str(), g_info.cores - 1);
}

void init_locked() {
    if (g_done) return;
    g_done = true;
    g_info = SchedInfo{};
    g_info.cores = app_core_count();            // 3 / 6, or [sched] app_cores
    const int nc = g_info.cores;
    if (!config_get_bool("sched", "console_cores", true)) {
        NXLOG_I("sched", "console core model off ([sched] console_cores = 0)");
        return;
    }
    std::string aff = config_get_str("sched", "affinity", "soft");
    for (char& ch : aff) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (aff != "soft" && aff != "strict") NXLOG_W("sched", "[sched] affinity = %s is not soft or strict: soft", aff.c_str());
    g_info.soft = aff != "strict";
    const uint64_t proc = os::process_affinity_mask();
    uint64_t usable = proc;
    std::string cpus = config_get_str("sched", "host_cpus", "");
    int slot = -1;
    if (!cpus.empty()) {
        uint64_t want = std::strtoull(cpus.c_str(), nullptr, 16);
        if (want & usable) usable &= want;
        NXLOG_I("sched", "host_cpus %s: using processors %llx of %llx", cpus.c_str(), (unsigned long long)usable, (unsigned long long)proc);
    } else if (g_info.soft) {
        // On hybrid CPUs (e.g. Intel P+E cores), filter to P-cores BEFORE trimming cpu0 so 6 P-core laptops (Switch 2 nc=6)
        // keep all 6 P-cores instead of dropping to 5 P-cores and falling back onto slow E-cores.
        size_t p_phys = 0;
        const uint64_t p_mask = perf_cores_mask(usable, &p_phys);
        if (p_mask && p_phys >= static_cast<size_t>(nc)) {
            usable = p_mask;
            NXLOG_I("sched", "hybrid CPU: restricting guest pool to %zu performance cores (mask %llx, excluding efficiency cores)", p_phys,
                    (unsigned long long)usable);
        }
        // Leave the physical core of processor 0 (DPCs, interrupts) out when enough cores still remain.
        const uint64_t trimmed = usable & ~cpu0_core_mask();
        if (cores_fastest_first(trimmed).size() >= static_cast<size_t>(nc)) usable = trimmed;
    }
    g_info.pool = usable;                       // soft: every guest thread's affinity; strict: the widened affinity of a starvation boost
    if (cpus.empty()) {
        bool top = config_get_str("sched", "pick", "auto") == "top";
        uint64_t chosen = 0;
        if (!top) {
            const std::vector<uint64_t> cores = cores_fastest_first(usable);
            if (cores.size() >= static_cast<size_t>(nc)) chosen = take_core_slot(cores, static_cast<size_t>(nc), &slot);
            else if (g_info.soft && cores.size() >= 2 && nc <= static_cast<int>(2 * cores.size())) {
                // [sched] app_cores above the physical cores: cores 0..P-1 take the first hardware thread of each physical core as before
                // (core 0 the highest), cores P.. the SMT siblings, starting with the sibling of the last core's processor (core P-1: the
                // console's system-side core, lightly loaded) and ending with main's (core 0). Ideal processors only: the affinity is the pool.
                const std::vector<uint64_t> full = cores_fastest_first(usable, true);
                const int P = static_cast<int>(cores.size());
                uint64_t firsts = 0;
                for (uint64_t c : cores) firsts |= c;
                int k = 0;
                for (int b = 63; b >= 0 && k < P; b--)
                    if (firsts >> b & 1) g_info.host_masks[k++] = 1ull << b;
                for (int i = P; i < nc; i++) {
                    const uint64_t first = g_info.host_masks[P - 1 - (i - P) % P];
                    uint64_t sib = first;
                    for (uint64_t f : full)
                        if (f & first) { const uint64_t rest = f & ~first; if (rest) sib = rest & (~rest + 1); }
                    g_info.host_masks[i] = sib;
                }
                g_info.active = true;
                NXLOG_I("sched", "[sched] app_cores = %d on %d physical cores: cores %d..%d have SMT siblings as ideal processors", nc, P, P, nc - 1);
                log_model();
                return;
            }
        }
        if (chosen) {
            int k = 0;
            for (int b = 63; b >= 0 && k < nc; b--)
                if (chosen >> b & 1) g_info.host_masks[k++] = 1ull << b;
            g_info.slot = slot;
            g_info.active = k == nc;
            log_model();
            return;
        }
        usable = take_slot(usable, &slot);
    }
    int n = 0;
    for (int b = 63; b >= 0 && n < nc; b--)     // from the top, every second processor: not two hardware threads of one core
        if (usable >> b & 1) {
            g_info.host_masks[n++] = 1ull << b;
            b--;
        }
    g_info.slot = slot;
    g_info.active = n == nc;
    if (!g_info.active) {                       // second chance without skipping: any processors
        n = 0;
        for (int b = 63; b >= 0 && n < nc; b--)
            if (usable >> b & 1) g_info.host_masks[n++] = 1ull << b;
        g_info.active = n == nc;
    }
    if (g_info.active)
        log_model();
    else
        NXLOG_W("sched", "console core model NOT possible: fewer than %d usable host processors", nc);
}

}  // namespace

SchedInfo sched_info() {
    std::lock_guard<std::mutex> lk(g_lock);
    init_locked();
    return g_info;
}

void sched_reset_for_tests() {
    std::lock_guard<std::mutex> lk(g_lock);
    g_done = false;
    g_info = SchedInfo{};
    if (g_slot_mutex) { os::wait_close(g_slot_mutex); g_slot_mutex = nullptr; }     // so the next sched_info() can take the same slot again
}

// nn::os priorities run 0 (highest) .. 31 (lowest); HOS priority = nn::os + 28. Six bands under the model:
// <= 4, 5..8, 9..15, 16, 17, 18..31 (smo: 17 against 18 on one core decided a use-after-free race in 2 of 91 stage-entry runs).
int sched_host_priority(int hos_prio) {
    const int nn = hos_prio - 28;
    if (sched_info().active) {
        if (nn <= 4) return os::kPriorityTimeCritical;
        if (nn <= 8) return os::kPriorityHighest;
        if (nn <= 15) return os::kPriorityAboveNormal;
        if (nn == 16) return os::kPriorityNormal;
        if (nn == 17) return os::kPriorityBelowNormal;
        return os::kPriorityLowest;
    }
    if (nn <= 4) return os::kPriorityHighest;
    if (nn <= 15) return os::kPriorityAboveNormal;
    if (nn == 16) return os::kPriorityNormal;
    if (nn <= 27) return os::kPriorityBelowNormal;
    return os::kPriorityLowest;
}

void sched_set_process_priority(bool interactive) {
    std::string v = config_get_str("sched", "priority_class", "auto");
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    uint32_t cls = 0;
    if (v == "high") cls = os::kPriorityClassHigh;
    else if (v == "above_normal" || v == "above") cls = os::kPriorityClassAboveNormal;
    else if (v == "normal") cls = os::kPriorityClassNormal;
    else if (v == "auto") cls = interactive ? os::kPriorityClassHigh : 0;
    else NXLOG_W("sched", "[sched] priority_class = %s is not auto, high, above_normal or normal: left alone", v.c_str());
    if (!cls) return;
    if (os::set_priority_class(cls)) NXLOG_I("sched", "process priority class: %s", cls == os::kPriorityClassHigh ? "high" : cls == os::kPriorityClassAboveNormal ? "above normal" : "normal");
    else NXLOG_W("sched", "SetPriorityClass failed, error %lu", static_cast<unsigned long>(os::last_error()));
}

void yield_host() {
    KThread* t = current_thread();
    if (t && t->aged.load(std::memory_order_relaxed)) os::cpu_relax();   // aged: a hand-over would give its time slice to the program that starves it
    else os::yield();
}

int sched_current_core() {
    SchedInfo si = sched_info();
    KThread* t = current_thread();
    if (si.active && si.soft) {                     // soft: the thread's ideal core (a core of its mask), whatever processor it is on
        if (!t) return 0;
        if (t->ideal_core >= 0 && (t->core_mask >> t->ideal_core & 1)) return t->ideal_core;
        return t->core_mask ? lowest_bit(t->core_mask) : 0;
    }
    if (si.active) {
        const uint32_t cpu = os::current_processor_number();
        if (cpu < 64)
            for (int i = 0; i < si.cores; i++)
                if (si.host_masks[i] >> cpu & 1) return i;
    }
    return t ? (t->ideal_core >= 0 ? t->ideal_core : 0) : 0;
}

void sched_apply(KThread& t) {
    void* h = t.host_handle;
    if (!h) return;
    SchedInfo si = sched_info();
    if (si.active && si.soft) {
        // The pool as affinity, the console core's processor as the ideal one: Windows runs the thread there when it is free and on any idle
        // processor of the pool otherwise, instead of leaving it ready behind whatever holds that one processor.
        // The ideal processor goes FIRST, the pool last: POSIX applies an ideal processor as an affinity of that one processor
        // (os/posix/os_thread.cpp, set_thread_ideal_processor), so asking for it after the pool left every guest thread pinned to one
        // processor - soft was strict on Linux, and console core 5's threads, all on processor 0, starved there (debug note 422 again).
        const int c = t.ideal_core >= 0 && (t.core_mask >> t.ideal_core & 1) ? t.ideal_core : (t.core_mask ? lowest_bit(t.core_mask) : 0);
        const uint64_t m = si.pool;
        os::set_thread_ideal_processor_handle(h, lowest_bit(si.host_masks[c % si.cores]));
        os::set_thread_affinity_handle(h, m);
        os::set_thread_priority_boost_handle(h, true);   // the host's dynamic boost off
        t.host_affinity.store(m, std::memory_order_relaxed);
    } else if (si.active) {
        uint64_t m = 0;
        for (int i = 0; i < 16; i++)                // a core the model lacks (core 3..5 under a 3-core model) shares a host processor
            if (t.core_mask >> i & 1) m |= si.host_masks[i % si.cores];
        if (!m) m = si.host_masks[0];
        os::set_thread_affinity_handle(h, m);
        os::set_thread_priority_boost_handle(h, true);   // the host's dynamic boost off
        t.host_affinity.store(m, std::memory_order_relaxed);
    }
    os::set_thread_priority_handle(h, sched_host_priority(t.prio));
}

}  // namespace nxrt::kernel
