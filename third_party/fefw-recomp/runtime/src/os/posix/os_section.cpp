// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: pagefile-backed sections: one backing store, many aliasing views.
//
// A section is a memfd; a view is mmap(MAP_SHARED) of it, at a fixed address when the caller names one. Two views
// of the same offset show the same pages, which is what the heap's alias window needs. A view mapped reserved
// is PROT_NONE until section_commit; section_decommit makes pages PROT_NONE again (the memfd keeps its pages:
// nothing is returned to the system until the section is closed).
#include "os_posix.h"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <vector>

namespace {
inline uint64_t round_up(uint64_t n, uint64_t unit) { return (n + unit - 1) & ~(unit - 1); }
}  // namespace

namespace nxrt::os {
namespace posix_detail {

std::mutex g_views_mu;
std::vector<ViewRec> g_views;

// The views that back [addr, addr + size), and the same section offsets in each of them.
struct Sibling {
    uint64_t addr;      // where in that view
    uint64_t size;
};
static std::vector<Sibling> siblings_of(uint64_t addr, uint64_t size) {
    std::vector<Sibling> out;
    std::lock_guard<std::mutex> lk(g_views_mu);
    for (const ViewRec& v : g_views) {
        if (addr < v.base || addr >= v.base + v.size) continue;
        const uint64_t off = v.offset + (addr - v.base);        // the section offset the range starts at
        for (const ViewRec& o : g_views) {
            if (o.section != v.section || o.base == v.base) continue;
            if (off < o.offset || off >= o.offset + o.size) continue;
            const uint64_t start = o.base + (off - o.offset);
            const uint64_t len = std::min(size, o.base + o.size - start);
            if (len) out.push_back(Sibling{start, len});
        }
        break;
    }
    return out;
}

void section_protect_siblings(uint64_t addr, uint64_t size, int prot) {
    for (const Sibling& s : siblings_of(addr, size)) {
        if (mprotect(reinterpret_cast<void*>(s.addr), s.size, prot) != 0) continue;
        mem_commit_range(s.addr, s.size, protect_from_prot(prot), kMemMapped);
    }
}

}  // namespace posix_detail


bool section_create(Section* out, uint64_t size, bool write_watch) {
    (void)write_watch;   // the host write watch is emulated for private memory (os_write_watch.cpp)
    if (!out || size == 0) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    const int fd = int(syscall(SYS_memfd_create, "nxrt-section", 0u));
    if (fd < 0) {
        posix_detail::set_error_from_errno(errno);
        return false;
    }
    if (ftruncate(fd, off_t(size)) != 0) {
        close(fd);
        posix_detail::set_error_from_errno(errno);
        set_last_error(kErrorNotEnoughMemory);
        return false;
    }
    out->handle = reinterpret_cast<void*>(intptr_t(fd));
    out->size = size;
    return true;
}

void section_close(Section* s) {
    if (!s || !s->handle) return;
    close(int(intptr_t(s->handle)));
    s->handle = nullptr;
    s->size = 0;
}

uint64_t section_view(Section* s, uint64_t offset, uint64_t size, uint64_t at, uint32_t protect, bool commit) {
    using namespace posix_detail;
    if (!s || !s->handle) {
        set_last_error(kErrorInvalidHandle);
        return 0;
    }
    if (size == 0) size = s->size > offset ? s->size - offset : 0;
    if (size == 0) {
        set_last_error(kErrorInvalidParameter);
        return 0;
    }
    const int fd = int(intptr_t(s->handle));
    const int prot = commit ? prot_from_win32(protect) : PROT_NONE;
    int flags = MAP_SHARED;
    if (at) flags |= MAP_FIXED_NOREPLACE;
    void* p = mmap(reinterpret_cast<void*>(at), size, prot, flags, fd, off_t(offset));
    if (p == MAP_FAILED) {
        if (errno == EEXIST) set_last_error(kErrorInvalidAddress);
        else set_error_from_errno(errno);
        return 0;
    }
    {
        mem_record(uint64_t(p), size, commit ? kMemCommit : kMemReserve, commit ? protect : kPageNoAccess, kMemMapped, uint64_t(p));
        std::lock_guard<std::mutex> lk(posix_detail::g_views_mu);
        posix_detail::g_views.push_back(posix_detail::ViewRec{uint64_t(p), size, offset, fd});
    }
    return uint64_t(p);
}

bool section_unmap(uint64_t addr) {
    using namespace posix_detail;
    uint64_t seg_base = 0;
    Seg seg;
    if (!mem_seg_at(addr, &seg_base, &seg) || seg_base != addr || seg.type != kMemMapped) {
        set_last_error(kErrorInvalidAddress);
        return false;
    }
    const uint64_t end = mem_alloc_end(addr, seg.alloc_base);
    if (munmap(reinterpret_cast<void*>(addr), end - addr) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    mem_drop_unlocked(addr, end - addr);
    drop_write_watch(addr, end - addr);
    {
        std::lock_guard<std::mutex> lk(posix_detail::g_views_mu);
        for (size_t i = 0; i < posix_detail::g_views.size(); ++i)
            if (posix_detail::g_views[i].base == addr) {
                posix_detail::g_views.erase(posix_detail::g_views.begin() + i);
                break;
            }
    }
    return true;
}

bool section_commit(uint64_t addr, uint64_t size, uint32_t protect) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t base = addr & ~(ps - 1);
    const uint64_t sz = round_up(addr + size - base, ps);
    if (mprotect(reinterpret_cast<void*>(base), sz, prot_from_win32(protect)) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    mem_commit_range(base, sz, protect, kMemMapped);
    posix_detail::section_protect_siblings(base, sz, prot_from_win32(protect));   // the same pages, seen through another view
    return true;
}

bool section_decommit(uint64_t addr, uint64_t size) {
    using namespace posix_detail;
    if (size == 0) return true;
    const uint64_t ps = page_size_cached();
    const uint64_t base = addr & ~(ps - 1);
    const uint64_t sz = round_up(addr + size - base, ps);
    if (mprotect(reinterpret_cast<void*>(base), sz, PROT_NONE) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    mem_reserve_range(base, sz, kMemMapped);
    posix_detail::section_protect_siblings(base, sz, PROT_NONE);
    drop_write_watch(base, sz);
    return true;
}

}  // namespace nxrt::os
