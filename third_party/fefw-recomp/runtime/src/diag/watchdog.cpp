// SPDX-License-Identifier: GPL-3.0-or-later
// Idea adapted from SuperMarioWonderRecomp runtime/src/kernel_watch.cpp (MIT, Copyright (c) 2026 BelmanteGu); see THIRD_PARTY_NOTICES.md.
// Freeze watchdog (declared in nxrt/diag.h): a thread that notices when diag_frame_tick() stops advancing and then dumps
// every registered thread's host stack and guest registers to the log and a report file. It also honours a
// "dump_threads" request file next to the exe.
#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/fiber.h"
#include "nxrt/gauge.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/os.h"
#include "nxrt/symbols.h"
#include "stackwalk.h"

namespace nxrt {
namespace {

constexpr size_t kMaxFrames = 48;
using Clock = std::chrono::steady_clock;

std::atomic<uint64_t> g_frames{0};
std::atomic<uint64_t> g_progress{0};   // heartbeats that are not frames (diag_progress)
std::atomic<uint32_t> g_fires{0};
std::atomic<bool> g_running{false};
std::atomic<bool> g_exiting{false};   // set by diag_set_exiting: the frames are meant to stop, so a still tick is not a freeze

enum class Status : uint8_t { NoSuspend, NoContext, Ok };

// One registered thread as read by the dump. Phase one (suspend, read, resume) only writes into storage that was sized
// before the first SuspendThread; formatting happens after every thread is running again.
struct ThreadDump {
    ThreadRecord rec;                    // copied from the registry before any suspension
    Status status = Status::NoSuspend;
    bool have_guest = false;
    uint64_t guest_lr = 0, guest_sp = 0, guest_fp = 0;
    uint64_t cpu_user_ms = 0, cpu_kernel_ms = 0;   // CPU time the thread has used so far: two dumps tell a busy thread from a waiting one
    size_t nframes = 0;
    uint64_t frames[kMaxFrames] = {};
};

// Appends a formatted number (never a string argument: the buffer is fixed size).
void appendf(std::string& out, const char* fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) out.append(b, static_cast<size_t>(n) < sizeof b ? static_cast<size_t>(n) : sizeof b - 1);
}

// Phase one. The registry snapshot and every allocation happen before the first thread is suspended. While a thread is
// suspended nothing allocates and nothing logs, because the suspended thread may hold the heap or the log lock.
// A thread the host cannot suspend or read is dumped from the guest context it registered (its host stack is then unknown).
void collect_threads(std::vector<ThreadDump>& out) {
    // Private handles (made under the registry lock): a thread unregistering mid-dump cannot close or recycle ours.
    std::vector<ThreadRecord> recs = diag_threads_dup();
    struct Release {
        std::vector<ThreadRecord>& v;
        ~Release() { diag_threads_release(v); }   // runs on every path; closing the handles does not allocate, and all threads are resumed by then
    } release{recs};
    const uint32_t self = os::current_thread_id();
    out.clear();
    out.reserve(recs.size());
    for (ThreadRecord& r : recs) {
        if (r.host_tid == self) continue;  // the calling thread is not dumped
        out.emplace_back();
        out.back().rec = r;                // copy: recs keeps the handle so the release above closes it
    }
    for (ThreadDump& d : out) {
        void* h = d.rec.host_handle;
        if (h) {
            int64_t kernel_100ns = 0, user_100ns = 0;
            if (os::thread_cpu_times_handle_100ns(h, &user_100ns, &kernel_100ns)) {
                d.cpu_kernel_ms = static_cast<uint64_t>(kernel_100ns) / 10000;
                d.cpu_user_ms = static_cast<uint64_t>(user_100ns) / 10000;
            }
        }
        // The guest context the thread itself saved in the registry: what the dump falls back to when the host will not let
        // this thread be suspended or read (correct on every host: it is the thread's own record of where its guest code is).
        // The thread's Ctx is the one its KThread owns (kernel.h) or the one a host thread handed to diag_register_thread: it lives
        // as long as the thread is registered, and the registry was read under its lock, so the three words can be read here.
        const ::Ctx* saved = d.rec.ctx;
        const bool saved_ok = saved != nullptr;
        uint64_t slr = 0, ssp = 0, sfp = 0;
        if (saved_ok) {
            slr = lr(const_cast<::Ctx*>(saved));
            ssp = sp(const_cast<::Ctx*>(saved));
            sfp = fp(const_cast<::Ctx*>(saved));
        }
        if (h == nullptr || !os::thread_suspend(h)) {
            if (saved_ok) {   // could not suspend: the saved guest context stands in for the host one
                d.status = Status::Ok;
                d.have_guest = true;
                d.guest_lr = slr;
                d.guest_sp = ssp;
                d.guest_fp = sfp;
            } else {
                d.status = Status::NoSuspend;
            }
            continue;  // not suspended, nothing to resume
        }
        os::ThreadContext tc{};
        uint64_t frames[kMaxFrames];
        size_t n = 0;
        const bool got = os::thread_get_context(h, &tc) != 0;
        if (got) n = detail::capture_stack(&tc, frames, kMaxFrames);
        bool have_guest = false;
        uint64_t glr = 0, gsp = 0, gfp = 0;
        if (got && d.rec.ctx) {
            ::Ctx* c = d.rec.ctx;
            glr = lr(c);
            gsp = sp(c);
            gfp = fp(c);
            have_guest = true;
        }
        os::thread_resume(h);  // resumed before anything else touches the thread's data
        if (!got) {
            if (saved_ok) {   // suspended but not readable: as above
                d.status = Status::Ok;
                d.have_guest = true;
                d.guest_lr = slr;
                d.guest_sp = ssp;
                d.guest_fp = sfp;
            } else {
                d.status = Status::NoContext;
            }
            continue;
        }
        d.status = Status::Ok;
        d.nframes = n;
        std::memcpy(d.frames, frames, n * sizeof(uint64_t));
        d.have_guest = have_guest;
        d.guest_lr = glr;
        d.guest_sp = gsp;
        d.guest_fp = gfp;
    }
    for (ThreadDump& d : out) d.rec.host_handle = nullptr;   // the copies are about to dangle; phase two never needs them
}

// Phase two: text for the collected threads. Runs with every thread resumed.
std::string format_threads(const std::vector<ThreadDump>& threads) {
    std::string out;
    for (const ThreadDump& d : threads) {
        out += "thread ";
        out += d.rec.name;
        out += " tid=";
        appendf(out, "%lu", static_cast<unsigned long>(d.rec.host_tid));
        out += " guest_tid=";
        appendf(out, "%llu", static_cast<unsigned long long>(d.rec.guest_tid));
        out += '\n';
        appendf(out, "  cpu: user %llu ms, kernel %llu ms\n", static_cast<unsigned long long>(d.cpu_user_ms), static_cast<unsigned long long>(d.cpu_kernel_ms));
        if (d.status == Status::NoSuspend) {
            out += "  (could not suspend)\n";
            continue;
        }
        if (d.status == Status::NoContext) {
            out += "  (could not read thread context)\n";
            continue;
        }
        if (d.have_guest) {
            appendf(out, "  guest: lr=%016llx sp=%016llx fp=%016llx\n", static_cast<unsigned long long>(d.guest_lr),
                    static_cast<unsigned long long>(d.guest_sp), static_cast<unsigned long long>(d.guest_fp));
        } else {
            out += "  guest: (no guest context)\n";
        }
        std::string chain;
        uint64_t last = 0;
        for (size_t i = 0; i < d.nframes; i++) {
            const uint64_t g = guest_function_of(d.frames[i]);
            if (!g || g == last) continue;
            if (!chain.empty()) chain += " <- ";
            chain += symbols_describe_guest(g);   // "subsdk0!movie::MediaDecoder::Stop+0x12", or f_<VA>
            last = g;
        }
        if (!chain.empty()) {
            out += "  guest call stack: ";
            out += chain;
            out += '\n';
        }
        for (size_t i = 0; i < d.nframes; i++) {
            out += "  #";
            appendf(out, "%zu ", i);
            out += symbols_describe(d.frames[i]);
            out += '\n';
        }
    }
    return out;
}

std::string dump_text() {
    std::vector<ThreadDump> threads;
    collect_threads(threads);
    std::string out = format_threads(threads);
    // Guest fibers (nxrt/fiber.h). A guest thread's host stack only says which host fiber is running; a task
    // that never runs is a *suspended* fiber, and this is the only place its LR/SP are visible. The fiber held
    // by a task system's worker is where "the load was queued but never dispatched" can be told from
    // "the load was never queued": a suspended fiber at a wait says the first, no fiber at 0 says the second.
    struct FiberRow {
        uint64_t guest, fn, lr, sp;
        int state;
    };
    std::vector<FiberRow> fibers;
    fiber_dump(
        [](void* user, uint64_t guest, uint64_t fn, uint64_t lr, uint64_t sp, int state) {
            static_cast<std::vector<FiberRow>*>(user)->push_back(FiberRow{guest, fn, lr, sp, state});
        },
        &fibers);
    out += "guest fibers:\n";
    if (fibers.empty()) out += "  (none created)\n";
    for (const FiberRow& f : fibers) {
        const char* st = f.state == 2 ? "finished" : f.state == 1 ? "suspended" : "not started";
        char line[512];
        std::snprintf(line, sizeof line, "  fiber 0x%llx entry 0x%llx lr 0x%llx sp 0x%llx (%s",
                      static_cast<unsigned long long>(f.guest), static_cast<unsigned long long>(f.fn),
                      static_cast<unsigned long long>(f.lr), static_cast<unsigned long long>(f.sp), st);
        out += line;
        if (f.state == 1 && f.lr) {
            out += ", ";
            out += symbols_describe_guest(f.lr);
        }
        out += ")\n";
    }
    out += "last files opened (oldest first):\n";
    const std::vector<std::string> files = diag_recent_files();
    if (files.empty()) out += "  (none)\n";
    for (const std::string& f : files) {
        out += "  ";
        out += f;
        out += '\n';
    }
    return out;
}

// Writes each line of the text to the log at Error level (tag "watchdog").
void log_lines(const std::string& text) {
    size_t s = 0;
    while (s < text.size()) {
        size_t e = text.find('\n', s);
        if (e == std::string::npos) e = text.size();
        const std::string line = text.substr(s, e - s);
        NXLOG_E("watchdog", "%s", line.c_str());
        s = e + 1;
    }
}

void write_report(const std::string& path, const std::string& text) {
    if (path.empty()) return;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        NXLOG_W("watchdog", "cannot write report file %s", path.c_str());
        return;
    }
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

std::mutex g_report_mu;
std::vector<std::string (*)()> g_reports;

std::string extra_reports() {
    return diag_extra_reports();
}

}  // namespace

std::string diag_extra_reports() {
    static thread_local bool in_extra = false;
    if (in_extra) return {};
    in_extra = true;
    struct Guard { bool& f; ~Guard() { f = false; } } guard{in_extra};
    std::vector<std::string (*)()> fns;
    {
        std::unique_lock<std::mutex> lk(g_report_mu, std::try_to_lock);
        if (!lk.owns_lock()) return {};
        fns = g_reports;
    }
    std::string out;
    for (auto fn : fns) out += fn();
    return out;
}

namespace {

// Header line, then the thread dump. Goes to the log and the report file; returns the full text for on_fire.
std::string emit_dump(const std::string& report_path, const std::string& header) {
    std::string text = header;
    text += '\n';
    text += dump_text();
    text += kernel::sync_wait_report();
    text += extra_reports();
    log_lines(text);
    write_report(report_path, text);
    return text;
}

std::string exe_path() { return os::executable_path(); }

std::string exe_dir(const std::string& path) {
    const size_t s = path.find_last_of("\\/");
    return s == std::string::npos ? std::string() : path.substr(0, s);
}

// The exe path with its extension replaced by _freeze.txt.
std::string default_report_path(const std::string& path) {
    std::string base = path;
    const size_t dot = path.find_last_of('.');
    const size_t sl = path.find_last_of("\\/");
    if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) base.erase(dot);
    return base + "_freeze.txt";
}

struct Control {
    std::mutex ctl;  // serialises watchdog_start / watchdog_stop
    std::mutex m;    // guards `stop`; the thread sleeps on `cv`
    std::condition_variable cv;
    bool stop = false;
    std::thread th;
    // Parameters, written by watchdog_start before the thread is created.
    double threshold_s = 0;
    double boot_s = 0;          // no freeze report before a frame was presented within this many seconds of start
    double clear_s = 10.0;      // sustained recovery that clears a fire's report
    uint32_t poll_ms = 250;
    std::string report_path;   // "" = no file
    std::string request_path;  // <exe dir>/dump_threads
    void (*on_fire)(const char* dump, void* user) = nullptr;
    void* user = nullptr;
};

// Intentionally never destroyed: a joinable std::thread must not die during static destruction.
Control& control() {
    static Control* c = new Control;
    return *c;
}

void run_loop(Control* c) {
    log_set_thread_name("watchdog");
    const Clock::time_point started = Clock::now(); // [diag] watchdog_boot_seconds counts from here
    Clock::time_point recovered_at{};               // when frames resumed after a fire (zero: not recovering)
    bool cleared = false, recovering = false;
    Clock::time_point last_change = Clock::now();  // idle time counts from the start, then from the last tick
    uint64_t last_seen = g_frames.load(std::memory_order_relaxed);
    uint64_t last_progress = g_progress.load(std::memory_order_relaxed);
    Clock::time_point progress_at{};               // when diag_progress last advanced (pre-first-frame work only)
    bool fired = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(c->m);
            if (c->cv.wait_for(lk, std::chrono::milliseconds(c->poll_ms), [c] { return c->stop; })) break;
        }
        const Clock::time_point now = Clock::now();
        const uint64_t frames = g_frames.load(std::memory_order_relaxed);
        // A preparation that keeps moving before the first frame (a cold-cache transcode or the shader preparation, which can run for
        // minutes) is not a freeze: it extends the boot window. After the first frame a heartbeat is ignored again - the rule below.
        const uint64_t progress = g_progress.load(std::memory_order_relaxed);
        if (progress != last_progress) {
            last_progress = progress;
            progress_at = now;
        }
        // Only a presented frame is liveness: a texture-preparation heartbeat (diag_progress) may keep coming from a worker while
        // the render thread is genuinely frozen, and it must neither hide the freeze nor clear the report of an earlier one.
        if (frames != last_seen) {
            last_seen = frames;
            last_change = now;
            // A fire's report is evidence only while the stall lasts: after a sustained recovery it is a stale file that the next
            // reader takes for the current run's crash (3 reports of a recovered hitch were attached to unrelated reports). Cleared
            // once, after clear_s of continuous frames. Ported from metrist38/fefw-recomp ebd8bcb (GPL-3.0-or-later).
            if ((fired || recovering) && !cleared && c->clear_s > 0) {
                recovering = true;
                if (recovered_at == Clock::time_point{}) recovered_at = now;
                if (std::chrono::duration<double>(now - recovered_at).count() >= c->clear_s) {
                    cleared = true;
                    recovering = false;
                    if (!c->report_path.empty() && os::file_exists(c->report_path)) {
                        os::file_delete(c->report_path);
                        NXLOG_I("watchdog", "the freeze report was cleared after %.0f s of sustained frame progress", c->clear_s);
                    }
                }
            } else {
                recovering = false;
                recovered_at = Clock::time_point{};
            }
            fired = false;  // a frame re-arms the watchdog
        }
        // <exe dir>/dump_threads (whichever process sees it first) or <exe dir>/dump_threads.<pid> (this process only)
        const std::string own_request = c->request_path + "." + std::to_string(os::process_id());
        const bool own = os::file_exists(own_request);
        if (own || os::file_exists(c->request_path)) {
            os::file_delete(own ? own_request : c->request_path);
            std::string header;
            appendf(header, "THREAD DUMP REQUESTED (frame count %llu)", static_cast<unsigned long long>(frames));
            emit_dump(c->report_path, header);
            const double resample = config_get_double("diag", "freeze_resample_s", 0.0);   // a second sample: what changed in the meantime
            if (resample > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int64_t>(resample * 1000)));
                std::string h2;
                appendf(h2, "THREAD DUMP SECOND SAMPLE %.1f s later (frame count %llu)", resample, static_cast<unsigned long long>(g_frames.load(std::memory_order_relaxed)));
                emit_dump(c->report_path, h2);
            }
        }
        const double idle_s = std::chrono::duration<double>(now - last_change).count();
        // A window closed on purpose stops the frames: measured on a laptop, closing the game wrote a FREEZE report 10 s
        // later that read exactly like a hang, and it is what a player would attach to a bug report.
        // [diag] watchdog_boot_seconds: the first seconds of a run are spent loading, compiling pipelines and opening the shader cache,
        // and a window that has not presented a frame yet cannot be frozen. A real freeze after the first frame is still reported.
        // Ported from metrist38/fefw-recomp 5c95d8b (GPL-3.0-or-later), which also extends the threshold for first-run upscaler init.
        const bool preparing = frames == 0 && progress_at != Clock::time_point{} &&
                               std::chrono::duration<double>(now - progress_at).count() < c->threshold_s;
        const bool booting = frames == 0 && (std::chrono::duration<double>(now - started).count() < c->boot_s || preparing);
        if (!fired && !booting && !g_exiting.load(std::memory_order_relaxed) && idle_s >= c->threshold_s) {
            fired = true;
            cleared = false;
            recovering = false;
            recovered_at = Clock::time_point{};
            std::string header;
            appendf(header, "FREEZE: no frame tick for %.1f s (frame count %llu)", idle_s,
                    static_cast<unsigned long long>(frames));
            std::string text = emit_dump(c->report_path, header);
            // [diag] freeze_resample_s: a second dump after that many seconds, so a stalled thread (same place) can be told from a busy one
            const double resample = config_get_double("diag", "freeze_resample_s", 0.0);
            if (resample > 0 && g_frames.load(std::memory_order_relaxed) == frames) {
                std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int64_t>(resample * 1000)));
                if (g_frames.load(std::memory_order_relaxed) == frames) {
                    std::string h2;
                    appendf(h2, "FREEZE SECOND SAMPLE: still no frame tick %.1f s later (frame count %llu)", resample, static_cast<unsigned long long>(frames));
                    text += emit_dump(c->report_path, h2);
                }
            }
            if (c->on_fire) c->on_fire(text.c_str(), c->user);
            g_fires.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

}  // namespace

void watchdog_start(const WatchdogOptions& opt) {
    Control& c = control();
    std::lock_guard<std::mutex> g(c.ctl);
    if (c.th.joinable()) return;  // already running: ignored
    if (opt.seconds < 0) return;  // disabled
    const double secs = opt.seconds > 0 ? opt.seconds : config_get_double("diag", "watchdog_seconds", 10.0);
    if (!(secs > 0)) return;      // disabled (also for a NaN value)
    const std::string exe = exe_path();
    c.threshold_s = secs;
    c.boot_s = std::max<double>(0.0, config_get_double("diag", "watchdog_boot_seconds", 60.0));
    c.clear_s = std::max<double>(0.0, config_get_double("diag", "watchdog_clear_s", 10.0));
    c.poll_ms = opt.poll_ms ? opt.poll_ms : 1;
#if defined(__ANDROID__)
    // The app's executable is libmain.so in the read-only APK lib directory. Put the freeze report and the "dump_threads"
    // request file in the writable run directory the Activity sets (XC3_WORKDIR), otherwise the dump request can never arrive.
    {
        const char* w = std::getenv("XC3_WORKDIR");
        std::string dir = (w && *w) ? w : (std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/data/local/tmp");
        while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
        c.report_path = opt.report_path ? std::string(opt.report_path) : dir + "/xc3_boot_freeze.txt";
        c.request_path = dir + "/dump_threads";
    }
#else
    c.report_path = opt.report_path ? std::string(opt.report_path) : default_report_path(exe);
    c.request_path = exe_dir(exe) + "/dump_threads";
#endif
    c.on_fire = opt.on_fire;
    c.user = opt.user;
    {
        std::lock_guard<std::mutex> lk(c.m);
        c.stop = false;
    }
    c.th = std::thread(run_loop, &c);
    g_running.store(true);
    NXLOG_I("watchdog", "started: threshold %.1f s, poll %u ms, report file %s", secs, c.poll_ms,
            c.report_path.empty() ? "(none)" : c.report_path.c_str());
}

void watchdog_stop() {
    Control& c = control();
    std::lock_guard<std::mutex> g(c.ctl);
    if (!c.th.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(c.m);
        c.stop = true;
    }
    c.cv.notify_all();
    c.th.join();
    g_running.store(false);
}

bool watchdog_running() { return g_running.load(); }

namespace {
std::atomic<void (*)()> g_frame_listener{nullptr};
}
void diag_set_frame_listener(void (*fn)()) { g_frame_listener.store(fn); }
void diag_progress() { g_progress.fetch_add(1, std::memory_order_relaxed); }
void diag_frame_tick_nolisten() { g_frames.fetch_add(1, std::memory_order_relaxed); }
void diag_frame_tick() {
    g_frames.fetch_add(1, std::memory_order_relaxed);
    soak_note_frame();
    if (auto fn = g_frame_listener.load(std::memory_order_acquire)) fn();
}

uint64_t diag_frame_count() { return g_frames.load(std::memory_order_relaxed); }

uint32_t watchdog_fire_count() { return g_fires.load(std::memory_order_relaxed); }
void diag_set_exiting() { g_exiting.store(true, std::memory_order_relaxed); }

std::string diag_thread_dump() { return dump_text(); }

void diag_add_report(std::string (*fn)()) {
    std::lock_guard<std::mutex> lk(g_report_mu);
    g_reports.push_back(fn);
}

}  // namespace nxrt
