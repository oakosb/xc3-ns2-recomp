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
#include <map>
#include <vector>

namespace {
inline uint64_t round_up(uint64_t n, uint64_t unit) { return (n + unit - 1) & ~(unit - 1); }
}  // namespace

namespace nxrt::os {
namespace posix_detail {

std::mutex g_views_mu;
std::vector<ViewRec> g_views;
std::map<int, std::vector<SectionRange>> g_section_state;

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

// The section offsets that back [addr, addr + size): the view the address lies in.
static bool view_of(uint64_t addr, uint64_t* offset, int* section) {
    std::lock_guard<std::mutex> lk(g_views_mu);
    for (const ViewRec& v : g_views) {
        if (addr < v.base || addr >= v.base + v.size) continue;
        *offset = v.offset + (addr - v.base);
        *section = v.section;
        return true;
    }
    return false;
}

// Records the protection of a range of section offsets (the last change wins, per page).
static void section_range_set(int section, uint64_t offset, uint64_t size, int prot) {
    std::lock_guard<std::mutex> lk(g_views_mu);
    std::vector<SectionRange>& st = g_section_state[section];
    std::vector<SectionRange> kept;
    const uint64_t lo = offset, hi = offset + size;
    for (const SectionRange& r : st) {
        if (r.offset + r.size <= lo || r.offset >= hi) {
            kept.push_back(r);
        } else {
            if (r.offset < lo) kept.push_back(SectionRange{r.offset, lo - r.offset, r.prot});
            if (r.offset + r.size > hi) kept.push_back(SectionRange{hi, r.offset + r.size - hi, r.prot});
        }
    }
    kept.push_back(SectionRange{lo, hi - lo, prot});
    st.swap(kept);
}

void section_state_set(uint64_t addr, uint64_t size, int prot) {
    uint64_t offset = 0;
    int section = -1;
    if (view_of(addr, &offset, &section)) section_range_set(section, offset, size, prot);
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
    const int fd = int(intptr_t(s->handle));
    {
        // The state of its pages goes with it (the descriptor number is reused by the next section).
        std::lock_guard<std::mutex> lk(posix_detail::g_views_mu);
        posix_detail::g_section_state.erase(fd);
        for (auto it = posix_detail::g_views.begin(); it != posix_detail::g_views.end();)
            if (it->section == fd) it = posix_detail::g_views.erase(it);
            else ++it;
    }
    close(fd);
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
    // `protect` reaches this function with two meanings, and the two overlap numerically: kPageReadWrite ==
    // kFileMapRead (0x04) and kPageReadonly == kFileMapWrite (0x02). The callers tell them apart by `commit`:
    // a view that is committed here and now carries a kPage* protection (the tests: kPageReadWrite), while a
    // reserved view that is committed later through section_commit carries a kFileMap* access (the runtime's
    // heap and alias views, always commit = false). So a committed view is mapped by its page protection,
    // with kPageNoAccess / an unknown value taken as read-write (a view asked for "committed" must be
    // usable), and kFileMapAllAccess (a value of its own) always means read-write.
    uint32_t page_protect = protect;
    if (protect == kFileMapAllAccess) page_protect = kPageReadWrite;
    if (commit && (page_protect & (kPageReadonly | kPageReadWrite | kPageExecute | kPageExecuteRead | kPageExecuteReadWrite)) == 0)
        page_protect = kPageReadWrite;
    const int prot = commit ? prot_from_win32(page_protect) : PROT_NONE;
    int flags = MAP_SHARED;
    if (at) flags |= MAP_FIXED_NOREPLACE;
    // The offsets this view shows may be committed already (through another view): it starts with their state.
    std::vector<posix_detail::SectionRange> inherited;
    {
        std::lock_guard<std::mutex> lk(posix_detail::g_views_mu);
        auto it = posix_detail::g_section_state.find(fd);
        if (it != posix_detail::g_section_state.end()) inherited = it->second;
    }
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
    // The state those offsets already had (a commit through another view) applies to the new view too.
    for (const posix_detail::SectionRange& r : inherited) {
        const uint64_t lo = std::max(r.offset, offset), hi = std::min(r.offset + r.size, offset + size);
        if (lo >= hi || r.prot == PROT_NONE) continue;
        const uint64_t at_view = uint64_t(p) + (lo - offset);
        if (mprotect(reinterpret_cast<void*>(at_view), hi - lo, r.prot) == 0)
            mem_record(at_view, hi - lo, kMemCommit, protect_from_prot(r.prot), kMemMapped, uint64_t(p));
    }
    if (commit) posix_detail::section_state_set(uint64_t(p), size, prot);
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
    posix_detail::section_state_set(base, sz, prot_from_win32(protect));            // and for views mapped later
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
    posix_detail::section_state_set(base, sz, PROT_NONE);
    drop_write_watch(base, sz);
    return true;
}

}  // namespace nxrt::os
