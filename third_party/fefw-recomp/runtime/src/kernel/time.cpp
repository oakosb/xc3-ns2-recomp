// SPDX-License-Identifier: GPL-3.0-or-later
// System tick and high-resolution sleep. Pattern from smo-recomp runtime/os/os_threads.c sleep_ns and SuperMarioWonderRecomp kernel.cpp system_tick.
#include "nxrt/kernel.h"
#include "nxrt/game.h"
#include "nxrt/os.h"
#include "nxrt/tt.h"
#include "kernel_internal.h"

namespace nxrt::kernel {

uint64_t tick_hz() {
    static const uint64_t hz = game::info().platform == game::Platform::Switch2 ? kTickHzSwitch2 : kTickHzSwitch1;
    return hz;
}

uint64_t system_tick() {
    if (uint64_t vt; tt::virtual_tick(&vt)) return vt;      // deterministic mode: the virtual clock (test tooling)
    const uint64_t v = static_cast<uint64_t>(os::qpc_ticks());
    const uint64_t freq = static_cast<uint64_t>(os::qpc_hz());
    const uint64_t hz = tick_hz();
    return (v / freq) * hz + (v % freq) * hz / freq;     // split so the multiplication cannot overflow
}

// SleepThread takes nanoseconds and the console timer is good to a few microseconds. A plain sleep counts whole milliseconds on a
// 1 ms or 15.6 ms grid, so the wait runs on a waitable timer (100 ns units); the coarse sleep is only the fallback.
// A zero or negative span yields, as on the console.
namespace {
void sleep_once(int64_t ns) {
    static thread_local void* timer = nullptr;
    static thread_local bool no_timer = false;
    if (ns <= 0) {
        yield_host();
        return;
    }
    // Short sleeps (polls such as Pokopia's GPU-fence wait, 100 us a round) overshoot to about half a millisecond on the timer: yield until the
    // deadline instead. Longer ones keep the timer (no busy waiting while a thread idles).
    if (ns <= 200000) {
        const int64_t hz = os::qpc_hz();
        const int64_t s = os::qpc_ticks();
        const int64_t ticks = ns * hz / 1000000000;
        do {
            yield_host();
        } while (os::qpc_ticks() - s < ticks);
        return;
    }
    if (!timer && !no_timer) {
        timer = os::timer_create();
        if (!timer) no_timer = true;
    }
    // A relative due time: negative, in 100 ns units.
    const int64_t due = -((ns + 99) / 100);
    if (!timer || !os::timer_set(timer, due, 0))
        os::sleep_ms(static_cast<uint32_t>((ns + 999999) / 1000000));
    else
        os::wait_one(timer, os::kInfinite);
}
}  // namespace

// On the thread set_blocked_hook names, a sleep longer than 10 ms is cut into 10 ms slices with the hook run between them, as in the kernel
// waits: Pokopia's main thread sleeps in SleepThread while the software keyboard applet is open (the freeze report's main stack).
void sleep_ns(int64_t ns) {
    if (tt::virtual_sleep(ns)) return;                      // deterministic mode: time advances, the thread only yields
    constexpr int64_t kSlice = 10000000;
    void (*fn)() = ns > kSlice ? detail::blocked_hook_here() : nullptr;
    if (!fn) return sleep_once(ns);
    const auto qpc_ns = [] { return os::qpc_ns(); };
    const int64_t until = qpc_ns() + ns;
    for (int64_t rem = ns; rem > 0; rem = until - qpc_ns()) {
        if (rem <= kSlice) return sleep_once(rem);
        sleep_once(kSlice);
        fn();
    }
}

}  // namespace nxrt::kernel
