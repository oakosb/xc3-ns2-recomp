// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: the write watch (MEM_WRITE_WATCH + GetWriteWatch) on the kernel's soft-dirty tracking.
//
// The kernel sets bit 55 of a page's /proc/self/pagemap entry on the first write after the bit was cleared. That
// is the record MEM_WRITE_WATCH keeps on Windows; GetWriteWatch(reset) reports the pages written since the last
// call and forgets them. Here nothing is ever cleared: this kernel's /proc/self/clear_refs refuses the range form
// ("4 <start> <end>") and the global form walks the page tables of the whole process, which the game would pay
// once per 64 KiB granule while it maps its address region (170,000 times). Instead each armed range keeps the
// soft-dirty mask its pages had when it was armed or last polled (its baseline): a poll reports a page whose bit
// is set now and was not in the baseline, then records the bit in the baseline. The pages' protections are never
// changed, so the guest's stores are never disturbed (the first design armed pages read-only and recorded the
// write in the fault handler; XC3's VAMM allocator, which writes its free-list nodes into watched pages, read
// corrupted nodes under it).
//
// An earlier design of this file armed pages by making them read-only. It is not used: see the paragraph above.
#include "os_posix.h"

#include <fcntl.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace nxrt::os {
namespace posix_detail {

// ---- Linux 6.7+ UFFD_FEATURE_WP_ASYNC + PAGEMAP_SCAN backend --------------------------------------------------------
// Provides exact per-range Win32 MEM_WRITE_WATCH / GetWriteWatch(WRITE_WATCH_FLAG_RESET) semantics with zero userspace
// page faults and zero global /proc/self/clear_refs walks:
//   - UFFD_FEATURE_WP_ASYNC clears write-protect in-kernel on first write (never delivers SIGSEGV or disturbs VAMM).
//   - PAGEMAP_SCAN(PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC) atomically reports dirty pages in [lo, hi) and re-arms
//     write-protect on ONLY those pages, so pages stay continuously tracked across frames for mirror_capture.
#if defined(__linux__) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
static int g_uffd = -1;
static int g_uffd_pm = -1;
static std::atomic<int> g_uffd_state{0};   // 0 = unprobed, 1 = active, -1 = unavailable
static std::mutex g_uffd_mu;
static std::map<uint64_t, uint64_t> g_uffd_ranges;   // disjoint registered intervals [lo, hi)

static bool uffd_init() {
    int st = g_uffd_state.load(std::memory_order_acquire);
    if (st != 0) return st > 0;
    std::lock_guard<std::mutex> lk(g_uffd_mu);
    st = g_uffd_state.load(std::memory_order_relaxed);
    if (st != 0) return st > 0;
    int fd = static_cast<int>(syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
    if (fd < 0) fd = static_cast<int>(syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK));
    if (fd < 0) {
        g_uffd_state.store(-1, std::memory_order_release);
        return false;
    }
    uffdio_api api{};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
    if (ioctl(fd, UFFDIO_API, &api) < 0 || !(api.features & UFFD_FEATURE_WP_ASYNC)) {
        close(fd);
        g_uffd_state.store(-1, std::memory_order_release);
        return false;
    }
    int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pm < 0) {
        close(fd);
        g_uffd_state.store(-1, std::memory_order_release);
        return false;
    }
    // Probe PAGEMAP_SCAN ioctl support on an empty range.
    pm_scan_arg probe{};
    probe.size = sizeof(probe);
    probe.flags = PM_SCAN_CHECK_WPASYNC;
    probe.start = 0;
    probe.end = 0;
    probe.category_mask = PAGE_IS_WRITTEN;
    probe.return_mask = PAGE_IS_WRITTEN;
    // Android's app policy denies ioctl() on /proc/self/pagemap with EACCES: any probe failure means this backend is
    // unusable here, not a reason to enable it and discover the denial page by page.
    if (ioctl(pm, PAGEMAP_SCAN, &probe) < 0) {
        close(pm);
        close(fd);
        g_uffd_state.store(-1, std::memory_order_release);
        return false;
    }
    g_uffd = fd;
    g_uffd_pm = pm;
    g_uffd_state.store(1, std::memory_order_release);
    return true;
}

static bool uffd_wp(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return true;
    uffdio_writeprotect wp{};
    wp.range.start = lo;
    wp.range.len = hi - lo;
    wp.mode = UFFDIO_WRITEPROTECT_MODE_WP;
    return ioctl(g_uffd, UFFDIO_WRITEPROTECT, &wp) == 0;
}

static void uffd_insert_merged_locked(uint64_t lo, uint64_t hi) {
    auto it = g_uffd_ranges.upper_bound(lo);
    if (it != g_uffd_ranges.begin()) {
        auto prev = std::prev(it);
        if (prev->second >= lo) it = prev;
    }
    while (it != g_uffd_ranges.end() && it->first <= hi) {
        lo = std::min(lo, it->first);
        hi = std::max(hi, it->second);
        it = g_uffd_ranges.erase(it);
    }
    g_uffd_ranges[lo] = hi;
}

static bool uffd_arm(uint64_t lo, uint64_t hi, bool reset_first) {
    std::lock_guard<std::mutex> lk(g_uffd_mu);
    // Find unregistered gaps within [lo, hi) so we never redundantly UFFDIO_REGISTER already-registered pages.
    std::vector<std::pair<uint64_t, uint64_t>> gaps;
    uint64_t cur = lo;
    auto it = g_uffd_ranges.upper_bound(lo);
    if (it != g_uffd_ranges.begin()) {
        auto prev = std::prev(it);
        if (prev->second > lo) it = prev;
    }
    for (; it != g_uffd_ranges.end() && it->first < hi; ++it) {
        if (it->first > cur) gaps.emplace_back(cur, std::min(it->first, hi));
        cur = std::max(cur, it->second);
        if (cur >= hi) break;
    }
    if (cur < hi) gaps.emplace_back(cur, hi);

    for (const auto& [g_lo, g_hi] : gaps) {
        uffdio_register reg{};
        reg.range.start = g_lo;
        reg.range.len = g_hi - g_lo;
        reg.mode = UFFDIO_REGISTER_MODE_WP;
        if (ioctl(g_uffd, UFFDIO_REGISTER, &reg) < 0) {
            set_last_error(kErrorInvalidAddress);
            return false;
        }
        uffd_insert_merged_locked(g_lo, g_hi);
        if (!reset_first && !uffd_wp(g_lo, g_hi)) {
            set_last_error(kErrorInvalidAddress);
            return false;
        }
    }
    if (reset_first && !uffd_wp(lo, hi)) {
        set_last_error(kErrorInvalidAddress);
        return false;
    }
    return true;
}

static bool uffd_poll(uint64_t lo, uint64_t hi, uint64_t* pages_out, size_t cap, size_t* count_out) {
    const uint64_t ps = page_size_cached();
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    {
        std::lock_guard<std::mutex> lk(g_uffd_mu);
        auto it = g_uffd_ranges.upper_bound(lo);
        if (it != g_uffd_ranges.begin()) {
            auto prev = std::prev(it);
            if (prev->second > lo) it = prev;
        }
        for (; it != g_uffd_ranges.end() && it->first < hi; ++it) {
            const uint64_t a = std::max(it->first, lo);
            const uint64_t b = std::min(it->second, hi);
            if (a < b) spans.emplace_back(a, b);
        }
    }
    static thread_local std::vector<page_region> regions(2048);
    size_t n = 0;
    for (const auto& [a, b] : spans) {
        if (pages_out && n >= cap) break;
        uint64_t cur = a;
        while (cur < b) {
            if (pages_out && n >= cap) break;
            pm_scan_arg arg{};
            arg.size = sizeof(arg);
            // Match Win32 GetWriteWatch(WRITE_WATCH_FLAG_RESET): return up to `cap` dirty pages (clearing WP only on
            // the returned pages) and return true so the caller loops from last_addr + kPage for the remainder.
            // Previously, overflowing `cap` kept scanning and returned false, causing write_watch.cpp::capture_poll
            // to discard all `cap` already-cleared dirty pages (permanently losing >16 MiB bursts such as reloading
            // Event Theater thumbnails).
            arg.flags = PM_SCAN_CHECK_WPASYNC | (pages_out ? PM_SCAN_WP_MATCHING : 0u);
            arg.start = cur;
            arg.end = b;
            arg.vec = reinterpret_cast<uintptr_t>(regions.data());
            arg.vec_len = regions.size();
            arg.max_pages = pages_out ? (cap - n) : 0;
            arg.category_mask = PAGE_IS_WRITTEN;
            arg.return_mask = PAGE_IS_WRITTEN;
            const long got = ioctl(g_uffd_pm, PAGEMAP_SCAN, &arg);
            if (got < 0) return false;
            for (long i = 0; i < got; ++i) {
                for (uint64_t p = regions[i].start; p < regions[i].end; p += ps) {
                    if (pages_out) {
                        if (n >= cap) break;
                        pages_out[n] = p;
                    }
                    ++n;
                }
                if (pages_out && n >= cap) break;
            }
            if (pages_out && n >= cap) break;
            if (arg.walk_end <= cur || arg.walk_end >= b) break;
            cur = arg.walk_end;
        }
    }
    if (count_out) *count_out = n;
    return true;
}

static bool uffd_reset(uint64_t lo, uint64_t hi) {
    std::lock_guard<std::mutex> lk(g_uffd_mu);
    auto it = g_uffd_ranges.upper_bound(lo);
    if (it != g_uffd_ranges.begin()) {
        auto prev = std::prev(it);
        if (prev->second > lo) it = prev;
    }
    for (; it != g_uffd_ranges.end() && it->first < hi; ++it) {
        const uint64_t a = std::max(it->first, lo);
        const uint64_t b = std::min(it->second, hi);
        if (a < b && !uffd_wp(a, b)) return false;
    }
    return true;
}

static void uffd_drop(uint64_t lo, uint64_t hi) {
    if (g_uffd_state.load(std::memory_order_acquire) <= 0) return;
    std::lock_guard<std::mutex> lk(g_uffd_mu);
    auto it = g_uffd_ranges.upper_bound(lo);
    if (it != g_uffd_ranges.begin()) --it;
    while (it != g_uffd_ranges.end() && it->first < hi) {
        const uint64_t r_lo = it->first, r_hi = it->second;
        if (r_hi <= lo) { ++it; continue; }
        const uint64_t u_lo = std::max(r_lo, lo), u_hi = std::min(r_hi, hi);
        uffdio_range ur{u_lo, u_hi - u_lo};
        (void)ioctl(g_uffd, UFFDIO_UNREGISTER, &ur);   // may already be unmapped
        it = g_uffd_ranges.erase(it);
        if (r_lo < lo) g_uffd_ranges[r_lo] = lo;
        if (r_hi > hi) g_uffd_ranges[hi] = r_hi;
    }
}
#endif

// ---- Fallback soft-dirty backend (Linux < 6.7 / non-uffd kernels) ---------------------------------------------------

// One armed range [lo, hi), page aligned, keyed by lo: a release finds the ranges that overlap an address in
// O(log n). `baseline` holds one bit per page of the range.
struct WatchRange {
    uint64_t hi = 0;
    std::vector<uint64_t> armed;      // the pages the poll reports (a reported page is disarmed until the next arm)
    std::vector<uint64_t> baseline;
    // Pages written since the range's last poll that a global clear (another range's poll) reset: reported by
    // this range's next poll.
    std::vector<uint64_t> pending;
};
std::mutex g_watch_mu;
static std::map<uint64_t, WatchRange> g_ranges;
static int g_pagemap_fd = -1;                    // /proc/self/pagemap
static std::atomic<bool> g_unavailable{false};   // the file cannot be opened: tracking is off

constexpr uint64_t kSoftDirtyBit = 55;

static void open_files() {
    if (g_pagemap_fd >= 0 || g_unavailable.load(std::memory_order_relaxed)) return;
    g_pagemap_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (g_pagemap_fd < 0) g_unavailable.store(true, std::memory_order_relaxed);
}

// The soft-dirty bits of the pages of [lo, hi) in one read of the pagemap (the entries of consecutive pages are
// consecutive in the file). `words` gets one bit per page: bit n = page lo + n * page size. False on a read error.
static bool range_dirty_mask(uint64_t lo, uint64_t hi, std::vector<uint64_t>& words) {
    if (g_pagemap_fd < 0) return false;
    const uint64_t ps = page_size_cached();
    const size_t pages = static_cast<size_t>((hi - lo) / ps);
    words.assign(pages / 64 + 1, 0);
    static thread_local std::vector<uint64_t> entries;
    entries.resize(pages);
    const off_t off = static_cast<off_t>((lo / ps) * 8);
    size_t got = 0;
    while (got < pages) {
        const ssize_t n = pread(g_pagemap_fd, entries.data() + got, (pages - got) * sizeof(uint64_t), off + static_cast<off_t>(got * 8));
        if (n <= 0) return false;
        got += static_cast<size_t>(n) / sizeof(uint64_t);
    }
    for (size_t i = 0; i < pages; ++i)
        if ((entries[i] >> kSoftDirtyBit) & 1) words[i / 64] |= 1ull << (i % 64);
    return true;
}

static bool get_bit(const std::vector<uint64_t>& v, size_t i) { return i / 64 < v.size() && ((v[i / 64] >> (i % 64)) & 1); }
static void set_bit(std::vector<uint64_t>& v, size_t i) { if (i / 64 >= v.size()) v.resize(i / 64 + 1, 0); v[i / 64] |= 1ull << (i % 64); }

// Reports-once for every armed range: the soft-dirty bits are global, so clearing them for one range clears them
// for all. Before the clear, every OTHER range's pages whose bit is set and not in its baseline are added to its
// pending list; its next poll reports them. One bulk read per armed range that has anything to carry. g_watch_mu held.
static void clear_all_dirty_locked(uint64_t except_lo, uint64_t except_hi) {
    const uint64_t ps = page_size_cached();
    if (g_pagemap_fd < 0) return;
    for (auto& [r_lo, r] : g_ranges) {
        if (r_lo >= except_lo && r.hi <= except_hi) continue;   // the range being polled: it reports its own
        std::vector<uint64_t> now;
        if (!range_dirty_mask(r_lo, r.hi, now)) continue;
        for (uint64_t p = r_lo; p < r.hi; p += ps) {
            const size_t i = static_cast<size_t>((p - r_lo) / ps);
            if (p >= except_lo && p < except_hi) continue;
            if (get_bit(now, i) && !get_bit(r.baseline, i)) r.pending.push_back(p);
        }
    }
    static const int clear_refs = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
    if (clear_refs >= 0) { if (write(clear_refs, "4\n", 2) != 2) { /* the bits stay: pages are reported again (safe) */ } }
}

// The bits of the pages [a, b) of a range starting at r_lo, as a fresh mask.
static std::vector<uint64_t> slice_mask(const std::vector<uint64_t>& mask, uint64_t r_lo, uint64_t a, uint64_t b) {
    const uint64_t ps = page_size_cached();
    std::vector<uint64_t> out((b - a) / ps / 64 + 1, 0);
    for (uint64_t p = a; p < b; p += ps) {
        const size_t old_i = static_cast<size_t>((p - r_lo) / ps);
        if (get_bit(mask, old_i)) set_bit(out, static_cast<size_t>((p - a) / ps));
    }
    return out;
}

// The baseline bits of the pages [a, b) of the range starting at r_lo, as a fresh mask.
static std::vector<uint64_t> slice_baseline(const WatchRange& r, uint64_t r_lo, uint64_t a, uint64_t b) {
    return slice_mask(r.baseline, r_lo, a, b);
}

// Removes the armed record of [addr, addr+size) (the range is gone: unmapped or released): the ranges that overlap
// it are cut, in O(log n + k) for the k ranges hit.
void drop_write_watch(uint64_t addr, uint64_t size) {
    if (size == 0) return;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
#if defined(__linux__) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
    uffd_drop(lo, hi);
#endif
    std::lock_guard<std::mutex> lk(g_watch_mu);
    auto it = g_ranges.upper_bound(lo);
    if (it != g_ranges.begin()) --it;   // a range that starts before lo may reach into it
    while (it != g_ranges.end() && it->first < hi) {
        const uint64_t r_lo = it->first, r_hi = it->second.hi;
        if (r_hi <= lo) { ++it; continue; }
        WatchRange r = std::move(it->second);
        it = g_ranges.erase(it);
        if (r_lo < lo) g_ranges[r_lo] = WatchRange{lo, slice_mask(r.armed, r_lo, r_lo, lo), slice_baseline(r, r_lo, r_lo, lo), r.pending};
        if (r_hi > hi) g_ranges[hi] = WatchRange{r_hi, slice_mask(r.armed, r_lo, hi, r_hi), slice_baseline(r, r_lo, hi, r_hi), r.pending};
    }
}

}  // namespace posix_detail

bool write_watch_arm(uint64_t addr, uint64_t size, bool reset_first) {
    using namespace posix_detail;
    if (size == 0) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    open_files();
    if (g_unavailable.load(std::memory_order_relaxed)) {
        set_last_error(kErrorNotSupported);
        return false;
    }
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
    // Only committed private memory can be watched: a reserved page has no backing yet, and a view of a section is
    // shared (the bit would not say which page of the file was written).
    uint64_t seg_base = 0;
    Seg seg;
    if (!mem_seg_at(lo, &seg_base, &seg) || seg.type != kMemPrivate || seg.state != kMemCommit) {
        set_last_error(kErrorNotSupported);
        return false;
    }
#if defined(__linux__) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
    if (uffd_init()) return uffd_arm(lo, hi, reset_first);
#endif
    // The baseline: what the pages hold now. With reset_first the caller starts a fresh record, which is what
    // the baseline always is; without it the writes since the range's last poll (or since nothing, for a new
    // range) are kept, so the pages' current bits are added to the baseline instead of replacing it.
    std::vector<uint64_t> now;
    if (!range_dirty_mask(lo, hi, now)) {
        set_last_error(kErrorInvalidAddress);
        return false;
    }
    std::lock_guard<std::mutex> lk(g_watch_mu);
    // Merge into the armed set: the ranges that overlap [lo, hi) become one entry, so a page is armed once however
    // often the caller re-arms it. Touching ranges stay separate: the game arms one range per granule in sequence,
    // and merging those into one growing range would rebuild the whole span at every arm.
    struct Old { uint64_t lo; WatchRange r; };
    std::vector<Old> old;
    for (auto it = g_ranges.upper_bound(hi); it != g_ranges.begin();) {
        --it;
        if (it->first >= hi) continue;          // starts at or after the new range: not an overlap
        if (it->second.hi <= lo) break;         // entirely before it: the map is ordered, so the rest are too
        old.push_back(Old{it->first, std::move(it->second)});
        it = g_ranges.erase(it);
    }
    uint64_t m_lo = lo, m_hi = hi;
    std::vector<uint64_t> pending;
    for (const Old& o : old) { m_lo = std::min(m_lo, o.lo); m_hi = std::max(m_hi, o.r.hi); pending.insert(pending.end(), o.r.pending.begin(), o.r.pending.end()); }
    // The merged baseline over [m_lo, m_hi): every old range keeps its bits (they mean "already reported"), and
    // the new pages get the bits they hold now: with reset_first the record starts empty (a page written before
    // the arm is not reported), without it such a page is reported by the next poll, so its bit stays clear.
    std::vector<uint64_t> base((m_hi - m_lo) / ps / 64 + 1, 0);
    for (const Old& o : old)
        for (uint64_t p = o.lo; p < o.r.hi; p += ps)
            if (get_bit(o.r.baseline, static_cast<size_t>((p - o.lo) / ps))) set_bit(base, static_cast<size_t>((p - m_lo) / ps));
    // A page that is soft-dirty at arm time was either written before the arm (not this record's) or, on this
    // kernel, merely committed: a protection change to writable marks the page dirty. Either way it cannot be
    // told from a later write without clearing the bits. When this is the only armed range, clear them now (one
    // global clear, cheap) and the record starts empty, so a write between the arm and the first poll is seen.
    // With other ranges armed the clear would have to carry all of their unreported writes, so the clear is left
    // to the next poll that has something to report (clear_all_dirty_locked): the first poll after such an arm
    // reports nothing, which every caller treats as "nothing written yet".
    bool only_range = old.empty() && g_ranges.empty();
    for (uint64_t p = lo; p < hi && !only_range; p += ps)
        if (get_bit(now, static_cast<size_t>((p - lo) / ps)) && !get_bit(base, static_cast<size_t>((p - m_lo) / ps))) only_range = false;
    if (only_range || !reset_first) {
        // nothing to carry: the baseline is what the merged ranges knew
    } else {
        for (uint64_t p = lo; p < hi; p += ps)
            if (get_bit(now, static_cast<size_t>((p - lo) / ps))) set_bit(base, static_cast<size_t>((p - m_lo) / ps));
    }
    if (only_range && reset_first) {
        std::fill(base.begin(), base.end(), 0);
        static const int clear_refs = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
        if (clear_refs >= 0) { if (write(clear_refs, "4\n", 2) != 2) { for (uint64_t p = lo; p < hi; p += ps) if (get_bit(now, static_cast<size_t>((p - lo) / ps))) set_bit(base, static_cast<size_t>((p - m_lo) / ps)); } }
    }
    WatchRange r;
    r.hi = m_hi;
    r.baseline = std::move(base);
    r.pending = std::move(pending);
    r.armed.assign((m_hi - m_lo) / ps / 64 + 1, 0);
    for (uint64_t p = lo; p < hi; p += ps) set_bit(r.armed, static_cast<size_t>((p - m_lo) / ps));
    for (const Old& o : old)   // the pages of the ranges that were merged in stay armed as they were
        for (uint64_t p = o.lo; p < o.r.hi; p += ps) if (get_bit(o.r.armed, static_cast<size_t>((p - o.lo) / ps))) set_bit(r.armed, static_cast<size_t>((p - m_lo) / ps));
    g_ranges[m_lo] = std::move(r);
    return true;
}

bool write_watch_poll(uint64_t addr, uint64_t size, uint64_t* pages_out, size_t cap, size_t* count_out) {
    using namespace posix_detail;
    if (count_out) *count_out = 0;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
#if defined(__linux__) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
    if (uffd_init()) return uffd_poll(lo, hi, pages_out, cap, count_out);
#endif
    if (g_unavailable.load(std::memory_order_relaxed)) return false;   // the caller assumes everything was written
    std::vector<uint64_t> now;
    if (!range_dirty_mask(lo, hi, now)) return false;
    size_t n = 0;
    std::lock_guard<std::mutex> lk(g_watch_mu);
    for (auto it = g_ranges.lower_bound(lo); it != g_ranges.end() && it->first < hi; ++it) {
        WatchRange& r = it->second;
        const uint64_t from = std::max(it->first, lo), to = std::min(r.hi, hi);
        for (uint64_t p = from; p < to; p += ps) {
            const size_t now_i = static_cast<size_t>((p - lo) / ps);
            const size_t r_i = static_cast<size_t>((p - it->first) / ps);
            if (!get_bit(r.armed, r_i) || !get_bit(now, now_i) || get_bit(r.baseline, r_i)) continue;
            if (pages_out && n < cap) pages_out[n] = p;
            ++n;
            set_bit(r.baseline, r_i);   // reported: not again until the next arm
            r.armed[r_i / 64] &= ~(1ull << (r_i % 64));
        }
    }
    // Writes of this range that an earlier global clear took from it.
    for (auto it = g_ranges.lower_bound(lo); it != g_ranges.end() && it->first < hi; ++it) {
        WatchRange& r = it->second;
        for (uint64_t p : r.pending) {
            if (p < std::max(it->first, lo) || p >= std::min(r.hi, hi)) continue;
            if (pages_out && n < cap) pages_out[n] = p;
            ++n;
        }
        r.pending.clear();
    }
    {   // a range that starts before lo may reach into it
        auto prev = g_ranges.lower_bound(lo);
        if (prev != g_ranges.begin()) {
            --prev;
            WatchRange& r = prev->second;
            if (r.hi > lo) {
                for (uint64_t p : r.pending) {
                    if (p < lo || p >= hi) continue;
                    if (pages_out && n < cap) pages_out[n] = p;
                    ++n;
                }
                r.pending.clear();
            }
        }
    }
    // Report once: clear the bits, keeping every other range's unreported writes.
    if (n) {
        for (auto it = g_ranges.lower_bound(lo); it != g_ranges.end() && it->first < hi; ++it) {
            WatchRange& r = it->second;
            for (uint64_t p = std::max(it->first, lo); p < std::min(r.hi, hi); p += ps) set_bit(r.baseline, static_cast<size_t>((p - it->first) / ps));
        }
        clear_all_dirty_locked(lo, hi);
        // After the clear no page is dirty: the baselines describe "nothing pending", so they start empty.
        for (auto& [r_lo, r] : g_ranges) std::fill(r.baseline.begin(), r.baseline.end(), 0);
    }
    if (count_out) *count_out = n;
    return !pages_out || n <= cap;
}

bool write_watch_reset(uint64_t addr, uint64_t size) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t lo = addr & ~(ps - 1), hi = (addr + size + ps - 1) & ~(ps - 1);
#if defined(__linux__) && defined(UFFD_FEATURE_WP_ASYNC) && defined(PAGEMAP_SCAN)
    if (uffd_init()) return uffd_reset(lo, hi);
#endif
    if (g_unavailable.load(std::memory_order_relaxed)) return false;
    std::vector<uint64_t> now;
    if (!range_dirty_mask(lo, hi, now)) return false;
    std::lock_guard<std::mutex> lk(g_watch_mu);
    for (auto it = g_ranges.lower_bound(lo); it != g_ranges.end() && it->first < hi; ++it) {
        WatchRange& r = it->second;
        const uint64_t from = std::max(it->first, lo), to = std::min(r.hi, hi);
        for (uint64_t p = from; p < to; p += ps) {
            const size_t now_i = static_cast<size_t>((p - lo) / ps), r_i = static_cast<size_t>((p - it->first) / ps);
            if (get_bit(now, now_i)) set_bit(r.baseline, r_i);
        }
    }
    return true;
}

}  // namespace nxrt::os
