// SPDX-License-Identifier: GPL-3.0-or-later
// The starvation guard (src/kernel/starvation_guard.cpp, debug note 422): a guest thread in the lowest priority band that the host leaves
// ready on its pinned processor, because ordinary programs keep that processor busy, gets a time slice at top priority now and then.
// Guest threads never run CHECK: results go through atomics and the test thread checks after the join.
#include "nxrt/os.h"

#include "os_test_util.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"
#include "test_framework.h"

NXTEST_GROUP(kernel_starvation)

namespace k = nxrt::kernel;

namespace {

std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_work{0};

void spinning_guest(::Ctx*) {
    while (!g_stop.load(std::memory_order_relaxed)) g_work.fetch_add(1, std::memory_order_relaxed);
}

// CPU time of a thread (user + kernel) in milliseconds.
uint64_t cpu_ms(void* h) {
    int64_t user = 0, kernel = 0;
    if (!nxrt::os::thread_cpu_times_handle_100ns(h, &user, &kernel)) return 0;
    return static_cast<uint64_t>((user + kernel) / 10000);
}

void begin() {
    k::kernel_reset();
    nxrt::fn_clear();
    nxrt::svc_init();
    nxrt::mem::shutdown();
    nxrt::mem::init();
    nxrt::config_clear();
    g_stop = false;
    g_work = 0;
}

}  // namespace

NXTEST(boosts_a_lowest_band_thread_that_other_programs_starve) {
    begin();
    nxrt::config_set("sched", "affinity", "strict");   // the pinned placement of [sched] affinity = strict
    k::sched_reset_for_tests();
    const k::SchedInfo si = k::sched_info();
    if (!si.active) {
        nxtest::skip("the console core model is off on this machine");
        return;
    }
    const uint64_t mask = static_cast<uint64_t>(si.host_masks[0]);
    k::ThreadParams p;
    p.entry = 0x7100010000ull;
    nxrt::fn_register(p.entry, spinning_guest);
    p.stack_top = 0x7C00100000ull;
    p.prio = 59;                                   // nn::os 31: the lowest band
    p.core = 0;
    p.name = "starved";
    const uint32_t h = k::thread_create(p);
    REQUIRE(h != 0);
    // Six ordinary-priority spinners on the thread's processor, as a build or another program would be.
    std::vector<std::thread> hogs;
    std::atomic<bool> hogs_stop{false};
    for (int i = 0; i < 6; i++)
        hogs.emplace_back([&] {
            nxrt::os::set_thread_affinity(mask);
            volatile uint64_t x = 0;
            while (!hogs_stop.load(std::memory_order_relaxed)) x += 1;
        });
    nxrt::os::sleep_ms(200);
    REQUIRE(k::thread_start(h) == k::kOk);
    auto t = k::handle_as<k::KThread>(h);
    void* host = t->host_handle;
    nxrt::os::sleep_ms(3000);
    const uint64_t without = cpu_ms(host);               // no guard yet: the hogs outrank the lowest band
    const uint64_t boosts0 = k::starvation_boosts();
    k::starvation_guard_start();
    nxrt::os::sleep_ms(4000);
    const uint64_t with = cpu_ms(host) - without;
    const uint64_t boosts = k::starvation_boosts() - boosts0;
    g_stop = true;
    hogs_stop = true;
    for (auto& th : hogs) th.join();
    k::starvation_guard_stop();
    k::kernel_reset();
    std::printf("    the starved thread used %llu ms of CPU in 3 s without the guard and %llu ms in 4 s with it (%llu boosts)\n", static_cast<unsigned long long>(without),
                static_cast<unsigned long long>(with), static_cast<unsigned long long>(boosts));
    if (without >= 500) {
        // The host ran the thread beside the hogs (a fair scheduler that gives every runnable thread a share): there is no
        // starvation for the guard to act against, so this run says nothing about it.
        static char why[128];
        std::snprintf(why, sizeof why, "the host ran both threads (no starvation to guard against: %llu ms of CPU in 3 s)",
                      static_cast<unsigned long long>(without));
        nxtest::skip(why);
        return;
    }
    CHECK_MSG(boosts > 0, "the guard never boosted the starved thread");
    CHECK_MSG(with >= 800, "the starved thread got under 800 ms of CPU in 4 s with the guard: it does not keep the thread moving");
}
