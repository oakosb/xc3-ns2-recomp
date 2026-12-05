// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: private virtual memory with Win32 semantics (reserve / commit / decommit / release / protect /
// query). Sections are in os_section.cpp.
//
// The segment table. The mappings the backend made are kept in a table of (base, size, state, protect, type)
// segments, split and merged like the kernel's own VMA list, so vm_query answers per region as VirtualQuery
// does (a guarded page does not mark a whole reservation). What the table does not know (thread stacks, the
// executable, shared libraries) is read from /proc/self/maps. A reservation is one mmap(PROT_NONE) mapping;
// commit is mprotect on part of it; release is munmap of the whole reservation.
//
// In a fault handler: vm_commit may run there (the heap's lazy commit). It takes the table lock; the fault
// dispatcher holds no backend lock while it calls the handlers, so this cannot deadlock against itself.
#include "os_posix.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace nxrt::os {
namespace posix_detail {

std::mutex g_mem_mu;
static std::map<uint64_t, Seg> g_segs;                       // by base address
static std::atomic<uint64_t> g_map_generation{1};            // bumped on every host mapping change
thread_local std::string t_maps;                             // the /proc/self/maps snapshot (per thread)
thread_local uint64_t t_maps_ns = 0;
thread_local uint64_t t_maps_gen = 0;

size_t page_size_cached() {
    static const size_t ps = size_t(sysconf(_SC_PAGESIZE));
    return ps ? ps : 4096;
}

int prot_from_win32(uint32_t protect) {
    // `protect` is a kPage* protection, but callers may pass a section access (kFileMapAllAccess /
    // kFileMapWrite / kFileMapRead) where the runtime used to give MapViewOfFileEx its access: those mean
    // read-write / read-write / read. Only the bits that mean something are looked at.
    if (protect & (kFileMapWrite | kFileMapAllAccess)) {
        if (protect & kPageGuard) return PROT_NONE;
        return PROT_READ | PROT_WRITE;
    }
    if (protect & kFileMapRead) return PROT_READ;
    // A guard page faults on access: PROT_NONE answers that (the handler sees an access violation whose address
    // is in the range, and the segment table keeps the guard bit for vm_query).
    const uint32_t page_bits = kPageNoAccess | kPageReadonly | kPageReadWrite | kPageExecute | kPageExecuteRead | kPageExecuteReadWrite;
    if (protect & kPageGuard) return PROT_NONE;
    const uint32_t p = protect & page_bits;
    if (p & kPageExecuteReadWrite) return PROT_READ | PROT_WRITE | PROT_EXEC;
    if (p & kPageExecuteRead) return PROT_READ | PROT_EXEC;
    if (p & kPageExecute) return PROT_EXEC;
    if (p & kPageReadWrite) return PROT_READ | PROT_WRITE;
    if (p & kPageReadonly) return PROT_READ;
    return PROT_NONE;
}

uint32_t protect_from_prot(int prot) {
    if (prot & PROT_EXEC) return (prot & PROT_WRITE) ? kPageExecuteReadWrite : kPageExecuteRead;
    if (prot & PROT_WRITE) return kPageReadWrite;
    if (prot & PROT_READ) return kPageReadonly;
    return kPageNoAccess;
}

static inline uint64_t round_up(uint64_t n, uint64_t unit) { return (n + unit - 1) & ~(unit - 1); }

void mem_bump_generation() { g_map_generation.fetch_add(1, std::memory_order_release); }

void mem_record(uint64_t base, uint64_t size, uint32_t state, uint32_t protect, uint32_t type, uint64_t alloc_base) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    if (!size) return;
    Seg s;
    s.size = size;
    s.state = state;
    s.protect = protect;
    s.type = type;
    s.alloc_base = alloc_base;
    g_segs[base] = s;
    mem_bump_generation();
}

// Forgets the table's knowledge of [base, base + size), cutting the segments that overlap its edges.
static void drop_locked(uint64_t base, uint64_t size) {
    const uint64_t end = base + size;
    auto it = g_segs.upper_bound(base);
    if (it != g_segs.begin()) --it;
    while (it != g_segs.end() && it->first < end) {
        const uint64_t b = it->first, e = b + it->second.size;
        if (e <= base) {
            ++it;
            continue;
        }
        if (b >= base && e <= end) {
            it = g_segs.erase(it);
            continue;
        }
        const Seg s = it->second;
        it = g_segs.erase(it);
        if (b < base) g_segs[b] = Seg{base - b, s.state, s.protect, s.type, s.alloc_base};
        if (e > end) g_segs[end] = Seg{e - end, s.state, s.protect, s.type, s.alloc_base};
    }
}

// Sets state / protect of [base, base + size), keeping the allocation base and type of what was there.
static void set_locked(uint64_t base, uint64_t size, uint32_t state, uint32_t protect, uint32_t type_if_new, uint64_t alloc_if_new) {
    // Remember the segments hit before dropping them (their alloc base / type carry over).
    struct Hit { uint64_t base; Seg seg; };
    std::vector<Hit> hit;
    const uint64_t end = base + size;
    auto it = g_segs.upper_bound(base);
    if (it != g_segs.begin()) --it;
    while (it != g_segs.end() && it->first < end) {
        const uint64_t b = it->first, e = b + it->second.size;
        if (e > base) hit.push_back(Hit{b, it->second});
        ++it;
    }
    drop_locked(base, size);
    Seg s;
    s.size = size;
    s.state = state;
    s.protect = protect;
    uint64_t alloc = alloc_if_new;
    uint32_t type = type_if_new;
    bool known = false;
    for (const Hit& h : hit) {
        const uint64_t he = h.base + h.seg.size;
        // the part of the hit outside [base, end) stays as it was
        if (h.base < base) g_segs[h.base] = Seg{base - h.base, h.seg.state, h.seg.protect, h.seg.type, h.seg.alloc_base};
        if (he > end) g_segs[end] = Seg{he - end, h.seg.state, h.seg.protect, h.seg.type, h.seg.alloc_base};
        if (!known) {
            known = true;
            alloc = h.seg.alloc_base;
            type = h.seg.type;
        }
    }
    if (!type) type = kMemPrivate;
    s.type = type;
    s.alloc_base = alloc;
    g_segs[base] = s;
    mem_bump_generation();
}

static std::map<uint64_t, Seg>::const_iterator seg_at_locked(uint64_t addr) {
    auto it = g_segs.upper_bound(addr);
    if (it == g_segs.begin()) return g_segs.end();
    --it;
    if (addr < it->first + it->second.size) return it;
    return g_segs.end();
}

// The /proc/self/maps snapshot of the calling thread, refreshed when a mapping changed or it grew old.
static const std::string& maps_snapshot() {
    const uint64_t now = monotonic_ns();
    const uint64_t gen = g_map_generation.load(std::memory_order_acquire);
    if (t_maps.empty() || t_maps_gen != gen || now - t_maps_ns > 1000000000ull) {
        t_maps.clear();
        const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[65536];
            ssize_t n;
            while ((n = read(fd, buf, sizeof buf)) > 0) t_maps.append(buf, size_t(n));
            close(fd);
        }
        t_maps_ns = now;
        t_maps_gen = gen;
    }
    return t_maps;
}

struct MapEntry {
    uint64_t begin = 0, end = 0;
    bool readable = false, writable = false, executable = false;
    bool shared = false;
    char name[128] = {};
};

// Parses the entry containing `addr` (or, with `above`, the first entry that starts at or above it).
static bool maps_lookup(uint64_t addr, MapEntry* out, bool above) {
    const std::string& maps = maps_snapshot();
    size_t pos = 0;
    while (pos < maps.size()) {
        size_t eol = maps.find('\n', pos);
        if (eol == std::string::npos) eol = maps.size();
        MapEntry e;
        char perms[8] = {};
        int consumed = 0;
        unsigned long long mb = 0, me = 0;
        if (sscanf(maps.c_str() + pos, "%llx-%llx %7s %*x %*x:%*x %*u %n", &mb, &me, perms, &consumed) >= 3 && consumed > 0) {
            e.begin = mb;
            e.end = me;
            e.readable = perms[0] == 'r';
            e.writable = perms[1] == 'w';
            e.executable = perms[2] == 'x';
            e.shared = perms[3] == 's';
            const char* nm = maps.c_str() + pos + consumed;
            const size_t nlen = std::min<size_t>(eol - (pos + consumed), sizeof e.name - 1);
            std::memcpy(e.name, nm, nlen);
            e.name[nlen] = 0;
            if (above) {
                if (e.begin >= addr) {
                    *out = e;
                    return true;
                }
            } else if (addr >= e.begin && addr < e.end) {
                *out = e;
                return true;
            }
        }
        pos = eol + 1;
    }
    return false;
}

static uint32_t type_of(const MapEntry& e) {
    if (e.name[0] == '/' || std::strstr(e.name, ".so")) return kMemImage;
    if (e.shared) return kMemMapped;
    return kMemPrivate;
}

static uint32_t protect_of(const MapEntry& e) {
    if (!e.readable && !e.writable && !e.executable) return kPageNoAccess;
    if (e.executable) return e.writable ? kPageExecuteReadWrite : kPageExecuteRead;
    return e.writable ? kPageReadWrite : kPageReadonly;
}

// ---- exports for the section and write-watch code (each takes the table lock itself) -------------------------

void mem_commit_range(uint64_t base, uint64_t size, uint32_t protect, uint32_t type) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    set_locked(base, size, kMemCommit, protect, type, base);
}

void mem_reserve_range(uint64_t base, uint64_t size, uint32_t type) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    set_locked(base, size, kMemReserve, kPageNoAccess, type, base);
}

void mem_drop_unlocked(uint64_t base, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    drop_locked(base, size);
    mem_bump_generation();
}

bool mem_seg_at(uint64_t addr, uint64_t* base_out, Seg* out) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    auto it = seg_at_locked(addr);
    if (it == g_segs.end()) return false;
    if (base_out) *base_out = it->first;
    if (out) *out = it->second;
    return true;
}

uint64_t mem_alloc_end(uint64_t addr, uint64_t alloc_base) {
    std::lock_guard<std::mutex> lk(g_mem_mu);
    uint64_t end = 0;
    for (const auto& [b, s] : g_segs)
        if (s.alloc_base == alloc_base && b >= addr) end = std::max(end, b + s.size);
    return end;
}

}  // namespace posix_detail

// ---- private memory -------------------------------------------------------------------------------------------------

uint64_t vm_reserve(uint64_t addr, uint64_t size, uint32_t protect, bool top_down) {
    using namespace posix_detail;
    if (size == 0) {
        set_last_error(kErrorInvalidParameter);
        return 0;
    }
    const uint64_t gran = 0x10000;
    const uint64_t sz = round_up(size, gran);
    const uint64_t want = addr ? round_up(addr, gran) : 0;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (want) flags |= MAP_FIXED_NOREPLACE;
    (void)top_down;
    void* p = mmap(reinterpret_cast<void*>(want), sz, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) {
        // EEXIST: the place is taken. What the caller needs to know is that the reservation did not happen.
        set_last_error(kErrorNotEnoughMemory);
        return 0;
    }
    const uint64_t base = uint64_t(p);
    {
        std::lock_guard<std::mutex> lk(g_mem_mu);
        Seg s;
        s.size = sz;
        s.state = kMemReserve;
        s.protect = protect;
        s.type = kMemPrivate;
        s.alloc_base = base;
        g_segs[base] = s;
        mem_bump_generation();
    }
    return base;
}

bool vm_commit(uint64_t addr, uint64_t size, uint32_t protect) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t base = addr & ~(ps - 1);
    const uint64_t sz = round_up(addr + size - base, ps);
    if (mprotect(reinterpret_cast<void*>(base), sz, prot_from_win32(protect)) != 0) {
        set_error_from_errno(errno);
        set_last_error(kErrorInvalidAddress);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_mem_mu);
        set_locked(base, sz, kMemCommit, protect, kMemPrivate, base);
    }
    section_protect_siblings(base, sz, prot_from_win32(protect));   // a view: the same section pages, every view
    return true;
}

bool vm_decommit(uint64_t addr, uint64_t size) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t base = addr & ~(ps - 1);
    const uint64_t sz = round_up(addr + size - base, ps);
    // Private memory: the pages are really returned (MEM_DECOMMIT zeroes them and drops the commit charge).
    {
        std::lock_guard<std::mutex> lk(g_mem_mu);
        auto it = seg_at_locked(base);
        const bool private_range = it != g_segs.end() && it->second.type == kMemPrivate;
        if (private_range && mprotect(reinterpret_cast<void*>(base), sz, PROT_NONE) == 0) {
            // The pages of a private anonymous mapping are dropped with MADV_DONTNEED; a second touch gives
            // zero pages again, as after MEM_DECOMMIT.
            madvise(reinterpret_cast<void*>(base), sz, MADV_DONTNEED);
            set_locked(base, sz, kMemReserve, kPageNoAccess, kMemPrivate, base);
            return true;
        }
        // Not ours, or a view: munmap the pages (a view's pages are the section's and stay in the file).
        if (munmap(reinterpret_cast<void*>(base), sz) != 0) {
            set_error_from_errno(errno);
            return false;
        }
        drop_locked(base, sz);
        mem_bump_generation();
        drop_write_watch(base, sz);
        return true;
    }
}

bool vm_release(uint64_t addr) {
    using namespace posix_detail;
    std::lock_guard<std::mutex> lk(g_mem_mu);
    // The whole reservation that contains `addr` (MEM_RELEASE semantics: the size is ignored).
    auto it = seg_at_locked(addr);
    if (it == g_segs.end()) {
        set_last_error(kErrorInvalidAddress);
        return false;
    }
    const uint64_t alloc = it->second.alloc_base;
    // The reservation: every segment with this allocation base.
    uint64_t lo = alloc, hi = alloc;
    for (const auto& [b, s] : g_segs)
        if (s.alloc_base == alloc) {
            lo = std::min(lo, b);
            hi = std::max(hi, b + s.size);
        }
    if (munmap(reinterpret_cast<void*>(lo), hi - lo) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    drop_locked(lo, hi - lo);
    mem_bump_generation();
    drop_write_watch(lo, hi - lo);
    return true;
}

bool vm_protect(uint64_t addr, uint64_t size, uint32_t protect, uint32_t* old_protect) {
    using namespace posix_detail;
    if (size == 0) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    const uint64_t ps = page_size_cached();
    const uint64_t base = addr & ~(ps - 1);
    const uint64_t sz = round_up(addr + size - base, ps);
    std::lock_guard<std::mutex> lk(g_mem_mu);
    auto it = seg_at_locked(base);
    if (old_protect) *old_protect = it != g_segs.end() ? it->second.protect : kPageReadWrite;
    if (mprotect(reinterpret_cast<void*>(base), sz, prot_from_win32(protect)) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    set_locked(base, sz, it != g_segs.end() ? it->second.state : kMemCommit, protect, kMemPrivate, base);
    section_protect_siblings(base, sz, prot_from_win32(protect));
    return true;
}

bool vm_query(uint64_t addr, MemoryInfo* info) {
    using namespace posix_detail;
    if (!info) return false;
    {
        std::lock_guard<std::mutex> lk(g_mem_mu);
        auto it = seg_at_locked(addr);
        if (it != g_segs.end()) {
            const Seg& s = it->second;
            info->base_address = addr;
            info->allocation_base = s.alloc_base;
            // The reservation's protection as it was made (the allocation protect of the first segment).
            uint32_t ap = kPageNoAccess;
            auto first = g_segs.find(s.alloc_base);
            if (first != g_segs.end()) ap = first->second.protect;
            info->allocation_protect = ap;
            info->region_size = it->first + s.size - addr;
            info->state = s.state;
            info->protect = s.state == kMemCommit ? s.protect : (s.state == kMemReserve ? kPageNoAccess : 0);
            info->type = s.type;
            return true;
        }
    }
    // Not one of ours: a thread stack, the executable, a shared library. Read the kernel's map.
    MapEntry e;
    if (maps_lookup(addr, &e, false)) {
        info->base_address = addr;
        info->allocation_base = e.begin;
        info->allocation_protect = kPageReadWrite;
        info->region_size = e.end - addr;
        info->state = kMemCommit;
        // A PROT_NONE mapping is reserved address space, not committed pages.
        if (!e.readable && !e.writable && !e.executable) {
            info->state = kMemReserve;
            info->protect = kPageNoAccess;
        } else {
            info->protect = protect_of(e);
        }
            info->type = type_of(e);
        return true;
    }
    // Free: up to the next mapping (a real size, not "to the top of the address space").
    info->base_address = addr;
    info->allocation_base = 0;
    info->allocation_protect = 0;
    uint64_t end = 0x7ffffffff000ull;
    if (maps_lookup(addr, &e, true)) end = std::min(end, e.begin);
    info->region_size = end > addr ? end - addr : 0;
    info->state = kMemFree;
    info->protect = kPageNoAccess;
    info->type = 0;
    return true;
}

}  // namespace nxrt::os
