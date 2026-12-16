// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from SuperMarioWonderRecomp runtime/src/memguard_win.cpp (MIT, Copyright (c) 2026 BelmanteGu); see THIRD_PARTY_NOTICES.md.
#include "nxrt/game.h"
#include "nxrt/memguard.h"

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/os.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nxrt {
namespace {

using Clock = std::chrono::steady_clock;

struct Settings {
    uint64_t limit;
    uint32_t poll_ms;
    void (*on_exceed)(uint64_t footprint, uint64_t limit, void* user);
    void* user;
};

std::mutex g_ctl;             // serialises start / stop / running
std::mutex g_mu;              // guards g_stop and the poll wait
std::condition_variable g_cv;
bool g_stop = false;          // guarded by g_mu
std::thread g_thread;         // guarded by g_ctl
std::atomic<uint64_t> g_peak{0};
std::atomic<uint64_t> g_limit_bytes{0};   // the ceiling in force (for the dump section)
std::atomic<bool> g_tripped{false};
std::atomic<uint64_t (*)()> g_discount{nullptr};

constexpr double kBytesPerGb = 1073741824.0;

uint64_t gb_to_bytes(double gb) {
    const double b = gb * kBytesPerGb;
    if (b >= static_cast<double>(std::numeric_limits<uint64_t>::max())) return std::numeric_limits<uint64_t>::max();
    return static_cast<uint64_t>(b);
}

void raise_peak(uint64_t f) {
    uint64_t p = g_peak.load();
    while (f > p && !g_peak.compare_exchange_weak(p, f)) {
    }
}

// The memory-limit report: same file as the crash report. The core of it (reason, footprint, frame times) is written first; the gauges follow
// once read, on a helper thread because a gauge callback takes the lock of the thing it counts and that lock may be held by a stuck thread.
void write_limit_report(uint64_t footprint, uint64_t limit) {
    os::ProcessMemory pm{};
    os::process_memory_info(&pm);
    const uint64_t priv = pm.private_bytes;
    char b[512];
    std::string text;
    std::snprintf(b, sizeof b, "MEMORY LIMIT EXCEEDED (reason: memory limit)\n  footprint %.2f GB is over the %.1f GB limit ([memory] limit_gb)\n",
                  static_cast<double>(footprint) / kBytesPerGb, static_cast<double>(limit) / kBytesPerGb);
    text += b;
    std::snprintf(b, sizeof b, "  private commit %.2f GB (the footprint is that minus %.2f GB of video memory), working set %.2f GB, peak working set %.2f GB, peak footprint %.2f GB\n",
                  static_cast<double>(priv) / kBytesPerGb, static_cast<double>(priv > footprint ? priv - footprint : 0) / kBytesPerGb,
                  static_cast<double>(pm.working_set) / kBytesPerGb, static_cast<double>(pm.peak_working_set) / kBytesPerGb,
                  static_cast<double>(g_peak.load()) / kBytesPerGb);
    text += b;
    std::snprintf(b, sizeof b, "  presented frames: %llu\n", static_cast<unsigned long long>(diag_frame_count()));
    text += b;
    text += frame_times_summary(30.0);
    text += diag_vk_failure_report();

    const std::string path = crash_report_path();
    auto write = [&path](const std::string& t) {
        if (path.empty()) return;
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return;
        std::fwrite(t.data(), 1, t.size(), f);
        std::fclose(f);
    };
    auto log_text = [](const std::string& t) {
        for (size_t pos = 0; pos < t.size();) {
            size_t eol = t.find('\n', pos);
            if (eol == std::string::npos) eol = t.size();
            NXLOG_E("memory", "%.*s", static_cast<int>(eol - pos), t.data() + pos);
            pos = eol + 1;
        }
    };
    log_text(text);
    log_flush();
    write(text);

    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::vector<std::pair<std::string, int64_t>> gauges;
    };
    auto sh = std::make_shared<Shared>();
    std::thread([sh] {
        auto g = gauge_read_all();
        std::lock_guard<std::mutex> lk(sh->m);
        sh->gauges = std::move(g);
        sh->done = true;
        sh->cv.notify_all();
    }).detach();
    std::string gtext;
    {
        std::unique_lock<std::mutex> lk(sh->m);
        if (sh->cv.wait_for(lk, std::chrono::seconds(3), [&] { return sh->done; })) {
            gtext = "gauges:\n";
            for (const auto& kv : sh->gauges) {
                std::snprintf(b, sizeof b, "  %s = %lld\n", kv.first.c_str(), static_cast<long long>(kv.second));
                gtext += b;
            }
        } else {
            gtext = "gauges: (not read: a gauge callback did not return within 3 s)\n";
        }
    }
    log_text(gtext);
    log_flush();
    write(text + gtext);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}

void guard_loop(Settings s) {
    const double limit_gb = static_cast<double>(s.limit) / kBytesPerGb;
    auto next_log = Clock::now() + std::chrono::seconds(30);
    bool warned = false;
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        // Returns true as soon as g_stop is set (memguard_stop notifies), so stop is prompt.
        if (g_cv.wait_for(lk, std::chrono::milliseconds(s.poll_ms), [] { return g_stop; })) return;
        lk.unlock();

        const uint64_t f = memguard_footprint_host();
        raise_peak(f);
        const double gb = static_cast<double>(f) / kBytesPerGb;

        if (Clock::now() >= next_log) {
            next_log = Clock::now() + std::chrono::seconds(30);
            NXLOG_I("memory", "footprint %.2f GB (peak %.2f GB, limit %.1f GB)", gb,
                    static_cast<double>(g_peak.load()) / kBytesPerGb, limit_gb);
        }

        if (!warned && f > s.limit / 4 * 3) {
            warned = true;
            NXLOG_W("memory", "footprint %.2f GB is past 75%% of the %.1f GB limit ([memory] limit_gb): at the limit the game is stopped with a report", gb, limit_gb);
        }

        if (f > s.limit && !g_tripped.exchange(true)) {
            if (s.on_exceed) {
                s.on_exceed(f, s.limit, s.user);
            } else {
                NXLOG_E("memory", "%.2f GB is over the %.1f GB limit ([memory] limit_gb): stopping", gb, limit_gb);
                write_limit_report(f, s.limit);
                std::fflush(nullptr);
                os::terminate_process(3);
            }
        }

        lk.lock();
    }
}

}  // namespace

uint64_t memguard_footprint() {
    os::ProcessMemory pm{};
    if (!os::process_memory_info(&pm)) return 0;
    // The commit charge is what the host really holds for this process. PrivateUsage would be the same number on
    // Windows, but a Windows emulation layer reports the whole reserved address space there (the runtime reserves
    // 128 GiB for the guest's alias window and the SDK maps a 60 GiB address region inside it), which reads as a
    // 669 GB footprint and trips the limit before the first frame. PagefileUsage is the charged commit in both.
    return pm.pagefile_usage ? pm.pagefile_usage : pm.private_bytes;
}

void memguard_set_discount(uint64_t (*gpu_bytes)()) { g_discount.store(gpu_bytes); }

uint64_t memguard_footprint_host() {
    const uint64_t f = memguard_footprint();
    auto fn = g_discount.load();
    const uint64_t d = fn ? fn() : 0;
    return d < f ? f - d : 0;
}

double memguard_limit_gb(const char* env_text) {
    const double gb = env_text ? std::atof(env_text) : 0.0;
    return (gb > 0.0 && std::isfinite(gb)) ? gb : 8.0;
}

// Host memory at the moment of a dump: what the limit counts, the working set, and the limit itself. Without it a freeze dump cannot
// tell an out-of-memory stop from a deadlock, and a device-lost dump cannot say how close the process was to the ceiling.
// Ported from metrist38/fefw-recomp 12c357c (GPL-3.0-or-later).
std::string memory_report_text() {
    os::ProcessMemory pm{};
    os::process_memory_info(&pm);
    const double gb = static_cast<double>(memguard_footprint_host()) / kBytesPerGb;
    const uint64_t peak = g_peak.load();
    char b[512];
    std::snprintf(b, sizeof b, "host memory\n  footprint %.2f GB (peak %.2f GB), working set %.2f GB (peak %.2f GB), private commit %.2f GB, limit %.1f GB\n",
                  gb, static_cast<double>(peak) / kBytesPerGb, static_cast<double>(pm.working_set) / kBytesPerGb,
                  static_cast<double>(pm.peak_working_set) / kBytesPerGb, static_cast<double>(pm.private_bytes) / kBytesPerGb,
                  static_cast<double>(g_limit_bytes.load()) / kBytesPerGb);
    return b;
}

void memguard_start(const MemGuardOptions& opt) {
    std::lock_guard<std::mutex> ctl(g_ctl);
    if (g_thread.joinable()) return;  // already running: ignored

    // [memory] limit_gb: the footprint ceiling. Defaults are deliberately loose now.
    //
    // The guard compares committed private bytes (PROCESS_MEMORY_COUNTERS.PagefileUsage), which counts the emulated
    // heap as it is touched *plus* every Vulkan allocation. On an integrated GPU those are the same physical RAM, so
    // the two add up: a well-explored save commits ~12 GB of guest heap and ~4 GB of Vulkan, and the old default of
    // 16 tripped on a machine with 63 GB free while the process's working set was a flat 12 GB. Play reached 7,078
    // frames and died on the counter, not on any fault.
    //
    // 48 leaves room for the guest heap plus Vulkan on this generation of hardware. Lower it ([memory] limit_gb) on
    // a small-RAM machine if the host starts paging - the point of the guard is to stop a runaway, not to ration a
    // machine that has memory to spare.
    static std::once_flag report_once;
    std::call_once(report_once, [] { diag_add_report(memory_report_text); });
    Settings s{};
    s.limit = opt.limit_bytes ? opt.limit_bytes : gb_to_bytes(memguard_limit_gb(config_get_str("memory", "limit_gb", game::info().platform == game::Platform::Switch2 ? "48" : "16").c_str()));
    const int64_t poll = config_get_int("memory", "poll_ms", 250);
    s.poll_ms = opt.poll_ms ? opt.poll_ms : (poll > 0 ? static_cast<uint32_t>(poll) : 250u);
    s.on_exceed = opt.on_exceed;
    s.user = opt.user;

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = false;
    }
    g_limit_bytes.store(s.limit);
    g_peak.store(0);
    g_tripped.store(false);
    g_thread = std::thread(guard_loop, s);
}

void memguard_stop() {
    std::lock_guard<std::mutex> ctl(g_ctl);
    if (!g_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = true;
    }
    g_cv.notify_all();
    g_thread.join();
}

bool memguard_running() {
    std::lock_guard<std::mutex> ctl(g_ctl);
    return g_thread.joinable();
}

uint64_t memguard_peak() { return g_peak.load(); }

bool memguard_tripped() { return g_tripped.load(); }

}  // namespace nxrt
