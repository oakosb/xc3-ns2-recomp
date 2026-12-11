// SPDX-License-Identifier: GPL-3.0-or-later
// Aging for guest threads that the host scheduler leaves ready but never runs (S20, debug note 422).
//
// The console core model gives every guest thread one host processor as its ideal one, and under [sched] affinity = strict pins it there,
// while mapping the HOS priorities onto six Windows bands with the wake-up boost off (kernel/sched.cpp, debug notes 180 and 221). That keeps
// the console's strict priority order, and it has a price on a shared PC: the lowest bands rank at or below ordinary programs, so while a
// build or another program keeps that processor busy, a thread in those bands stays ready and gets no time. The resource loader sits in the
// lowest band: with a normal-priority load on its processor the game's load never finishes (the frames keep coming, the loader sits in its
// decompress loop) and a scripted run reports a "hang". Windows' own remedy, a boost to 15 for two time slices once a thread has waited four
// seconds, is too slow for that.
//
// This guard asks the host which of our threads are runnable but not running (os::thread_is_ready: scheduler state and context-switch count),
// twice per poll so that "runnable" spans the interval instead of one instant (see the second read in loop()).
// A guest thread that was ready at several polls in a row without a single context switch in between gets
// 450 ms (and its yields stop handing the processor over, which cost it most of a boost: a yield gives a time slice to any ready thread, a lower
// priority one included), then goes back to its band. Healthy runs never starve for that long, so nothing changes for them: it is an escape from
// starvation, not a second scheduler. Under [sched] affinity = strict the boost also widens the thread's affinity to the whole processor pool
// for its length: a higher priority alone does not help a thread pinned to a processor that another thread at the top normal priority (the
// highest band is 15 in the high priority class, the same as the boost) or DPC work holds; any idle processor does. Config: [sched] starvation_guard (default on), [sched] starvation_ms (default 100, time a thread must
// have been ready and unscheduled before it is boosted), [sched] starvation_poll_ms (default 50).
#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <string>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/os.h"

namespace nxrt::kernel {
namespace {

struct Guard {
    std::mutex m;
    std::condition_variable cv;
    std::thread th;
    bool stop = false;
    std::atomic<uint64_t> boosts{0};
};

Guard& guard() {
    static Guard* g = new Guard;     // never destroyed: a joinable thread must not die with the static
    return *g;
}

struct Seen {
    uint64_t switches = 0;         // context switches (voluntary + nonvoluntary) at the previous poll
    uint64_t cpu_100ns = 0;         // kernel + user time of the thread at the previous poll
    bool have = false;              // the previous poll had the thread's scheduler state (its switch count is comparable)
    bool have_cpu = false;          // the previous poll had the thread's CPU time (it is comparable)
    uint64_t streak_cpu = 0;        // the thread's CPU time when its current ready streak began (0 when no streak is running)
    bool streak_has_cpu = false;    // that first reading existed
    int ready_polls = 0;
    int boost_polls = 0;
    bool boosted = false;
};
constexpr int kBoostMs = 450;      // a boost lasts this long (rounded up to whole polls)

// CPU time (100 ns units) of every thread of this process at one poll: the starvation diagnosis compares the poll at which the starved thread
// was first seen without time with the poll that boosts it, which names who of ours had the processor meanwhile. What other programs
// consumed is the host's business and not readable through the platform layer: the line says so instead of guessing.
struct CpuSnap {
    std::unordered_map<uint32_t, uint64_t> mine;              // host tid -> kernel + user time
    uint64_t process_100ns = 0;                               // this process's kernel + user time over all threads
};

const char* band_name(int host_prio) {
    switch (host_prio) {
        case os::kPriorityTimeCritical: return "time critical";
        case os::kPriorityHighest: return "highest";
        case os::kPriorityAboveNormal: return "above normal";
        case os::kPriorityNormal: return "normal";
        case os::kPriorityBelowNormal: return "below normal";
        case os::kPriorityLowest: return "lowest";
        default: return "?";
    }
}

// One line: the starved thread, its band and console cores, and the busiest threads of this process between the two snapshots (ms of CPU). A starver
// of ours shows as a thread with about the whole window; none of ours: something else on the host, which the platform layer cannot name.
// The thread's host placement when it was found starved (before the boost changed it): affinity, ideal processor, the processor of its last SVC.
std::string placement(const KThread& t) {
    char ideal[24] = "?";
    std::snprintf(ideal, sizeof ideal, "%d", os::get_thread_ideal_processor(t.host_handle));
    // The kernel's mask, not KThread::host_affinity: under soft that field holds the pool the runtime asked for, and where an ideal
    // processor is applied as an affinity (POSIX) the two differ - the line said 0xfff about a thread that could only run on one processor,
    // which reads as a thread free to go anywhere and being denied. The field answers only when the host cannot say.
    const uint64_t aff = os::thread_affinity_of(t.host_handle);
    char buf[128];
    std::snprintf(buf, sizeof buf, "host affinity 0x%llx, ideal processor %s, last ran on processor %d (at its last SVC)",
                  static_cast<unsigned long long>(aff ? aff : t.host_affinity.load(std::memory_order_relaxed)), ideal, t.last_proc.load(std::memory_order_relaxed));
    return buf;
}

void log_starvation(const KThread& t, const std::string& where, int ready_ms, const char* rule, const CpuSnap& a, const CpuSnap& b, uint64_t boost_no) {
    std::unordered_map<uint32_t, std::string> names;
    for (const ThreadRecord& r : diag_threads()) names[r.host_tid] = r.name;
    std::vector<std::pair<uint64_t, uint32_t>> mine;
    for (const auto& [tid, v] : b.mine) {
        auto it = a.mine.find(tid);
        const uint64_t d = (it != a.mine.end() && it->second <= v) ? v - it->second : 0;
        if (d) mine.emplace_back(d, tid);
    }
    std::sort(mine.begin(), mine.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    std::string busy;
    char buf[160];
    for (size_t i = 0; i < mine.size() && i < 5; i++) {
        auto it = names.find(mine[i].second);
        const std::string n = it != names.end() ? it->second : "host thread " + std::to_string(mine[i].second);
        std::snprintf(buf, sizeof buf, "%s%s %.0f", busy.empty() ? "" : ", ", n.c_str(), static_cast<double>(mine[i].first) / 10000.0);
        busy += buf;
    }
    std::string other = "not readable on this host";
    char pct[48] = "";
    if (a.process_100ns && b.process_100ns > a.process_100ns) {
        const uint64_t mine_sum = b.process_100ns - a.process_100ns;
        std::snprintf(pct, sizeof pct, " (all threads of this process used %.0f ms)", static_cast<double>(mine_sum) / 10000.0);
        other += pct;
    }
    NXLOG_W("sched", "starved: %s (console cores 0x%llx, band %s; %s) was ready for %d ms without running: boosted for %d ms (boost %llu; rule: %s). CPU ms in that window: "
            "busiest threads of this process: %s; busiest other processes: %s",
            t.name.c_str(), static_cast<unsigned long long>(t.core_mask), band_name(sched_host_priority(t.prio)), where.c_str(), ready_ms, kBoostMs,
            static_cast<unsigned long long>(boost_no), rule && *rule ? rule : "ready and never run", busy.empty() ? "none" : busy.c_str(), other.empty() ? "none" : other.c_str());
}

void loop(Guard* g, int poll_ms, int need_polls, int starve_share_percent) {
    log_set_thread_name("starve-guard");
    os::set_thread_priority(os::kPriorityHighest);        // it must run when everything else is starved
    std::unordered_map<uint32_t, Seen> seen;       // by host thread id
    const int boost_polls = std::max(1, (kBoostMs + poll_ms - 1) / poll_ms);
    const int half_ms = std::max(1, poll_ms / 2);
    // Waits half a poll interval (the poll is split by the second state read below); true when the guard was asked to stop.
    auto wait_half = [g, half_ms] {
        std::unique_lock<std::mutex> lk(g->m);
        return g->cv.wait_for(lk, std::chrono::milliseconds(half_ms), [g] { return g->stop; });
    };
    std::deque<CpuSnap> hist;                      // the last need_polls snapshots, oldest first
    uint64_t last_line = 0;
    uint64_t quiet = 0;                            // boosts not logged since the last line (at most one line per second)
    for (;;) {
        if (wait_half()) return;
        // One snapshot: every guest thread's CPU time, its scheduler state, and whether it is parked in a kernel wait.
        struct ThreadSnap {
            std::shared_ptr<KThread> t;
            uint64_t cpu = 0, switches = 0;
            bool have_cpu = false;      // the host times this thread
            bool can_say = false;       // the host reports the thread's scheduler state
            bool ready = false;         // ... and says it is runnable but not running
            bool parked = false;        // it sleeps in a kernel wait (KThread::kernel_waits)
        };
        std::vector<ThreadSnap> snaps;
        CpuSnap snap;
        for (const std::shared_ptr<KThread>& t : threads()) {
            if (!t->started || t->exited || !t->host_handle || !t->host_tid) continue;
            ThreadSnap ts;
            ts.t = t;
            ts.parked = t->kernel_waits.load(std::memory_order_acquire) != 0;
            ts.can_say = os::thread_is_ready(t->host_handle, &ts.switches);   // runnable now, and the switch count to compare with the previous poll
            ts.ready = ts.can_say;
            int64_t k = 0, u = 0;
            if (os::thread_cpu_times_handle_100ns(t->host_handle, &u, &k)) {
                ts.cpu = static_cast<uint64_t>(k + u);
                ts.have_cpu = true;
                snap.mine[t->host_tid] = ts.cpu;
            }
            snaps.push_back(std::move(ts));
        }
        int64_t pk = 0, pu = 0;
        if (os::process_cpu_times_100ns(&pu, &pk)) snap.process_100ns = static_cast<uint64_t>(pk + pu);
        // The scheduler state is read twice per poll, half an interval apart, and a thread only counts as runnable when both reads see
        // it so. One read measures an instant, and the poll is three frames long (50 ms against 16.7 ms): a thread that sleeps most of
        // every frame - guest-83, the submission thread, is 2 ms of work in 16.7 ms - sits at the same point of its frame at each poll,
        // reads 'R' every time, and the share rule then reports a thread that was ready for 100 ms off 10% of a processor. A thread that
        // really waits for a processor is 'R' at both reads.
        if (!snaps.empty() && wait_half()) return;
        for (ThreadSnap& ts : snaps) {
            if (!ts.ready) continue;
            ts.ready = os::thread_is_ready(ts.t->host_handle, nullptr);
        }
        hist.push_back(std::move(snap));
        while (hist.size() > static_cast<size_t>(need_polls)) hist.pop_front();
        for (const ThreadSnap& ts : snaps) {
            KThread& t = *ts.t;
            Seen& s = seen[t.host_tid];
            // The streak: how many polls in a row the thread has been asking for the processor (runnable). It grows on every such
            // poll, whatever the verdict below, and only a poll on which the thread is not runnable ends it.
            const bool runnable = ts.can_say ? ts.ready : ts.have_cpu && ts.cpu == s.cpu_100ns && !ts.parked;
            if (runnable && s.ready_polls == 0) {   // the streak begins: the CPU readings of the window start here
                s.streak_cpu = ts.cpu;
                s.streak_has_cpu = ts.have_cpu;
            }
            if (runnable) s.ready_polls++;
            else s.ready_polls = 0;
            const int streak = s.ready_polls;        // polls in the streak so far, this one included

            // The verdict for this poll, once the streak is a whole window long: is the thread starved?
            bool ready = false;
            const char* rule = "";
            if (streak >= need_polls) {
                if (ts.can_say) {
                    const bool no_switches = !s.have || ts.switches == s.switches;
                    const bool no_cpu = !ts.have_cpu || !s.have_cpu || ts.cpu == s.cpu_100ns;
                    const bool never_ran = no_switches && no_cpu;
                    // The share rule: runnable throughout the window and given less than starve_share percent of ONE processor in it.
                    // A host whose scheduler always hands a low-priority thread a small share (Linux CFS: a nice +5 thread beside
                    // nice 0 ones keeps a few percent) never shows flat CPU time, although the thread is starved for the game's
                    // purposes. Measured over the streak from the CPU reading it began with.
                    bool starved_share = false;
                    if (ts.have_cpu && s.streak_has_cpu && starve_share_percent > 0) {
                        const int64_t window_ns = static_cast<int64_t>(streak) * static_cast<int64_t>(poll_ms) * 1000000;
                        const int64_t used_ns = static_cast<int64_t>(ts.cpu - s.streak_cpu) * 100;   // 100 ns units
                        starved_share = used_ns * 100 < window_ns * starve_share_percent;
                    }
                    ready = never_ran || starved_share;
                    rule = !ready ? "" : never_ran ? "ready and never run" : "under its share of a processor";
                } else {
                    // The host cannot report the scheduler state: a runnable thread whose CPU time stood still over the window is taken
                    // for starved.
                    ready = ts.have_cpu && s.streak_has_cpu && ts.cpu == s.streak_cpu;
                    rule = ready ? "ready and never run" : "";
                }
            }
            s.switches = ts.switches;
            s.cpu_100ns = ts.cpu;
            s.have_cpu = ts.have_cpu;
            s.have = ts.can_say;
            void* h = t.host_handle;
            if (s.boosted) {                                    // boosted: keep it for boost_polls polls, then back to its band
                if (++s.boost_polls >= boost_polls) {
                    sched_apply(t);                             // its band, and under strict its own processor again
                    t.aged = false;
                    s.boosted = false;
                    s.ready_polls = 0;
                }
            } else if (ready) {                           // a whole window of being runnable, and starved in it (the verdict above)
                const std::string where = placement(t);
                const SchedInfo si = sched_info();
                if (si.active && si.pool) {                     // strict: any idle processor of the pool; soft: already the pool
                    os::set_thread_affinity_handle(h, si.pool);
                    t.host_affinity.store(si.pool, std::memory_order_relaxed);
                }
                os::set_thread_priority_handle(h, os::kPriorityTimeCritical);
                t.aged = true;                                 // its yields keep the processor while it is aged
                s.boosted = true;
                s.boost_polls = 0;
                const uint64_t n = ++g->boosts;
                const uint64_t now = os::tick_ms64();
                if (now - last_line >= 1000) {          // every boost names its starver, at most one line per second
                    last_line = now;
                    if (quiet) NXLOG_W("sched", "(%llu more starvation boosts since the last line)", static_cast<unsigned long long>(quiet));
                    quiet = 0;
                    log_starvation(t, where, (streak - 1) * poll_ms, rule, hist.front(), hist.back(), n);
                } else {
                    ++quiet;
                }
            }
        }
    }
}

}  // namespace

void starvation_guard_start() {
    if (!config_get_bool("sched", "starvation_guard", true)) {
        NXLOG_I("sched", "[sched] starvation_guard = 0: guest threads the host leaves ready are not aged");
        return;
    }
    Guard& g = guard();
    std::lock_guard<std::mutex> lk(g.m);
    if (g.th.joinable()) return;
    // A thread counts as starved when it was ready at `need` polls in a row with no context switch in between: proven ready for (need - 1)
    // polls. The old 150 ms poll with two polls let a starved game thread sit 150..300 ms (the ~230 ms hitches of the p1 soak line up with
    // boosts of main and guest-89); a 50 ms poll and 100 ms catch it after 100..150 ms.
    const int ms = static_cast<int>(std::max<int64_t>(1, config_get_int("sched", "starvation_ms", 100)));
    const int poll = static_cast<int>(std::clamp<int64_t>(config_get_int("sched", "starvation_poll_ms", 50), 10, 1000));
    const int need = (ms + poll - 1) / poll + 1;
    // [sched] starvation_cpu_share (default 25): a runnable thread given less than this percent of ONE processor over the same
    // window counts as starved as well; 0 leaves only the "ready, never run" rule. Measured on Linux CFS: a lowest-band thread
    // pinned beside six ordinary spinners gets about 14% of the processor (the scheduler always hands it a small share, so its
    // CPU time is never flat), while a thread that merely spins with the processor to itself runs at 100%. The default sits
    // between the two.
    const int share = static_cast<int>(std::clamp<int64_t>(config_get_int("sched", "starvation_cpu_share", 25), 0, 90));
    g.stop = false;
    g.th = std::thread(loop, &g, poll, need, share);
    NXLOG_I("sched", "starvation guard on: a guest thread ready for %d ms without running (polled every %d ms), or given under %d%% of a processor for that long, is boosted to top priority on the whole processor pool for %d ms (debug note 422)",
            (need - 1) * poll, poll, share, kBoostMs);
}

void starvation_guard_stop() {
    Guard& g = guard();
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (!g.th.joinable()) return;
        g.stop = true;
    }
    g.cv.notify_all();
    g.th.join();
}

uint64_t starvation_boosts() { return guard().boosts.load(); }

namespace {
// Gauge (include/nxrt/gauge.h). The guard object is never destroyed (see guard()), so the callback stays valid through exit.
const bool g_gauge_boosts_registered = [] {
    nxrt::gauge_register("kernel.starvation_boosts", [] { return static_cast<int64_t>(starvation_boosts()); });
    nxrt::hitch_add_counter("starvation_boosts", []() -> uint64_t { return starvation_boosts(); });   // the hitch line: a slow frame that ended with a boost
    return true;
}();
}  // namespace

}  // namespace nxrt::kernel
