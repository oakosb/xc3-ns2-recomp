// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: the write watch (MEM_WRITE_WATCH + GetWriteWatch).
//
// An armed page is made read-only and entered in a table with an "armed" mark. The first store to it faults;
// the fault handler (os_fault.cpp) looks the page up here, marks it written, makes that one page writable
// again and resumes the store. poll lists the written pages and forgets their marks; the pages stay writable
// until the next arm. The table is guarded by one mutex; the fault path takes it with a try-lock and spins
// briefly, so a fault never deadlocks against a thread that is mid-arm.
#include "os_posix.h"

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <mutex>

namespace nxrt::os {
namespace posix_detail {

struct WatchPage {
    bool armed = false;
    bool written = false;
};
std::mutex g_watch_mu;
std::map<uint64_t, WatchPage> g_watch;          // page base -> marks

// Removes the marks of [addr, addr + size).
void drop_write_watch(uint64_t addr, uint64_t size) {
    if (size == 0) return;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
    std::lock_guard<std::mutex> lk(g_watch_mu);
    auto it = g_watch.lower_bound(lo);
    while (it != g_watch.end() && it->first < hi) it = g_watch.erase(it);
}

// The fault path: a store to an armed page. Marks it written, makes that page writable again.
bool write_watch_fault(uint64_t addr, bool write, uint64_t pc) {
    (void)pc;
    if (!write) return false;
    const uint64_t ps = page_size_cached();
    const uint64_t page = addr & ~(ps - 1);
    // Try-lock with a bounded spin: the arm / poll side never holds the lock for long.
    for (int spin = 0; spin < 100000; ++spin) {
        if (!g_watch_mu.try_lock()) {
            cpu_relax();
            continue;
        }
        auto it = g_watch.find(page);
        if (it == g_watch.end() || !it->second.armed) {
            g_watch_mu.unlock();
            return false;
        }
        it->second.armed = false;
        it->second.written = true;
        g_watch_mu.unlock();
        // Only this page is writable again (its neighbours stay watched).
        if (mprotect(reinterpret_cast<void*>(page), ps, PROT_READ | PROT_WRITE) != 0) return false;
        mem_commit_range(page, ps, kPageReadWrite, kMemPrivate);
        return true;
    }
    // Could not take the lock in time: do not claim the fault (the next handler / the crash path decides).
    return false;
}

}  // namespace posix_detail

bool write_watch_arm(uint64_t addr, uint64_t size, bool reset_first) {
    using namespace posix_detail;
    if (size == 0) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
    // Only committed private memory can be watched: a view of a section is shared and the fault handler
    // cannot know which page of the file was written.
    uint64_t seg_base = 0;
    Seg seg;
    if (!mem_seg_at(lo, &seg_base, &seg) || seg.type != kMemPrivate || seg.state != kMemCommit) {
        set_last_error(kErrorNotSupported);
        return false;
    }
    // Make the pages read-only first (a store after this point faults and is recorded).
    if (mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    mem_commit_range(lo, hi - lo, kPageReadonly, kMemPrivate);
    std::lock_guard<std::mutex> lk(g_watch_mu);
    for (uint64_t p = lo; p < hi; p += ps) {
        WatchPage& w = g_watch[p];
        if (reset_first) w.written = false;
        w.armed = true;
    }
    return true;
}

bool write_watch_poll(uint64_t addr, uint64_t size, uint64_t* pages_out, size_t cap, size_t* count_out) {
    using namespace posix_detail;
    if (count_out) *count_out = 0;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
    size_t n = 0;
    std::lock_guard<std::mutex> lk(g_watch_mu);
    for (auto it = g_watch.lower_bound(lo); it != g_watch.end() && it->first < hi; ++it) {
        if (!it->second.written) continue;
        if (pages_out && n < cap) pages_out[n] = it->first;
        ++n;
        it->second.written = false;                 // the record is reset: reported once
    }
    if (count_out) *count_out = n;
    return n <= cap || !pages_out;
}

bool write_watch_reset(uint64_t addr, uint64_t size) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
    std::lock_guard<std::mutex> lk(g_watch_mu);
    for (auto it = g_watch.lower_bound(lo); it != g_watch.end() && it->first < hi; ++it) it->second.written = false;
    return true;
}

}  // namespace nxrt::os
