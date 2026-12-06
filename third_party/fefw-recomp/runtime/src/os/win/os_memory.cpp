// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: virtual memory, sections, the write watch, safe reads and writes.
#include "os_win.h"

// Not in every SDK header set under WIN32_LEAN_AND_MEAN.
#ifndef SEC_WRITE_WATCH
#define SEC_WRITE_WATCH 0x20000000
#endif

namespace nxrt::os {

static DWORD mem_protect(uint32_t protect) { return DWORD(protect); }

uint64_t vm_reserve(uint64_t addr, uint64_t size, uint32_t protect, bool top_down, bool write_watch) {
    if (size == 0) {
        SetLastError(kErrorInvalidParameter);
        return 0;
    }
    DWORD flags = MEM_RESERVE | (write_watch ? MEM_WRITE_WATCH : 0) | (top_down ? MEM_TOP_DOWN : 0);
    void* p = VirtualAlloc(reinterpret_cast<LPVOID>(addr), SIZE_T(size), flags, mem_protect(protect));
    if (!p) {
        // The address is taken, or there is no room: what the caller needs to know is that the reservation did not
        // happen (the contract's code), not which Win32 error VirtualAlloc chose.
        SetLastError(kErrorNotEnoughMemory);
        return 0;
    }
    return uint64_t(p);
}

bool vm_commit(uint64_t addr, uint64_t size, uint32_t protect) {
    if (size == 0) return true;
    // MEM_COMMIT resets the protection of pages that are already committed: the runtime relies on that only
    // where it means it (the heap commits whole ranges it owns).
    return VirtualAlloc(reinterpret_cast<LPVOID>(addr), SIZE_T(size), MEM_COMMIT, mem_protect(protect)) != nullptr;
}

bool vm_decommit(uint64_t addr, uint64_t size) {
    if (size == 0) return true;
    return VirtualFree(reinterpret_cast<LPVOID>(addr), SIZE_T(size), MEM_DECOMMIT) != 0;
}

bool vm_release(uint64_t addr) {
    // MEM_RELEASE: the whole reservation that contains `addr` (the size must be 0).
    return VirtualFree(reinterpret_cast<LPVOID>(addr), 0, MEM_RELEASE) != 0;
}

bool vm_protect(uint64_t addr, uint64_t size, uint32_t protect, uint32_t* old_protect) {
    if (size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    DWORD old = 0;
    const BOOL ok = VirtualProtect(reinterpret_cast<LPVOID>(addr), SIZE_T(size), mem_protect(protect), &old);
    if (ok && old_protect) *old_protect = old;
    return ok != 0;
}

bool vm_query(uint64_t addr, MemoryInfo* info) {
    if (!info) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) != sizeof mbi) return false;
    info->base_address = uint64_t(mbi.BaseAddress);
    info->allocation_base = uint64_t(mbi.AllocationBase);
    info->allocation_protect = mbi.AllocationProtect;
    info->region_size = uint64_t(mbi.RegionSize);
    info->state = mbi.State;
    // VirtualQuery reports no protection for a reserved (MEM_RESERVE) region and for free memory; the contract is
    // a kPage* value, and a reserved page is one the guest cannot access.
    info->protect = mbi.State == kMemReserve ? kPageNoAccess : (mbi.State == kMemFree ? 0 : mbi.Protect);
    info->type = mbi.Type;
    return true;
}

bool read_memory(uint64_t addr, void* out, size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, SIZE_T(size), &got) != 0 && got == SIZE_T(size);
}

bool write_memory(uint64_t addr, const void* in, size_t size) {
    SIZE_T put = 0;
    return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<LPVOID>(addr), in, SIZE_T(size), &put) != 0 && put == SIZE_T(size);
}

// ---- sections ------------------------------------------------------------------------------------------------------

bool section_create(Section* out, uint64_t size, bool write_watch) {
    if (!out || size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const DWORD protect = PAGE_READWRITE | SEC_RESERVE | (write_watch ? SEC_WRITE_WATCH : 0);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, protect, DWORD(size >> 32), DWORD(size & 0xFFFFFFFFu), nullptr);
    if (!h) return false;
    out->handle = h;
    out->size = size;
    return true;
}

void section_close(Section* s) {
    if (!s || !s->handle) return;
    CloseHandle(HANDLE(s->handle));
    s->handle = nullptr;
    s->size = 0;
}

uint64_t section_view(Section* s, uint64_t offset, uint64_t size, uint64_t at, uint32_t protect, bool commit) {
    if (!s || !s->handle) {
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    // The view's access: the protection asked for (a reserved view is still mapped with its eventual access and
    // touched later by section_commit; nothing is charged until then with SEC_RESERVE).
    DWORD access = (protect & (kPageReadWrite | kPageExecuteReadWrite | kPageWriteCombine)) ? FILE_MAP_ALL_ACCESS
                 : (protect & kPageExecuteRead) ? (FILE_MAP_READ | FILE_MAP_EXECUTE) : FILE_MAP_READ;
    if (commit && (protect & (kPageReadWrite | kPageExecuteReadWrite))) access = FILE_MAP_ALL_ACCESS;
    void* p = MapViewOfFileEx(HANDLE(s->handle), access, DWORD(offset >> 32), DWORD(offset & 0xFFFFFFFFu), SIZE_T(size),
                              reinterpret_cast<LPVOID>(at));
    if (!p) return 0;
    if (commit && !(protect & kPageNoAccess)) {
        // A committed view: charge its pages now (the reserved mapping stays otherwise).
        if (!VirtualAlloc(p, SIZE_T(size), MEM_COMMIT, mem_protect(protect))) {
            UnmapViewOfFile(p);
            return 0;
        }
    }
    return uint64_t(p);
}

bool section_unmap(uint64_t addr) { return addr && UnmapViewOfFile(reinterpret_cast<LPCVOID>(addr)) != 0; }

bool section_commit(uint64_t addr, uint64_t size, uint32_t protect) {
    if (size == 0) return true;
    return VirtualAlloc(reinterpret_cast<LPVOID>(addr), SIZE_T(size), MEM_COMMIT, mem_protect(protect)) != nullptr;
}

bool section_decommit(uint64_t addr, uint64_t size) {
    if (size == 0) return true;
    return VirtualFree(reinterpret_cast<LPVOID>(addr), SIZE_T(size), MEM_DECOMMIT) != 0;
}

// ---- write watch ----------------------------------------------------------------------------------------------------

bool write_watch_arm(uint64_t addr, uint64_t size, bool reset_first) {
    if (size == 0) return true;
    if (reset_first) return ResetWriteWatch(reinterpret_cast<PVOID>(addr), SIZE_T(size)) == 0;
    // Nothing to do on Windows: MEM_WRITE_WATCH allocations record every written page as they are written.
    MemoryInfo info;
    if (!vm_query(addr, &info)) return false;
    return (info.allocation_protect & kMemCommit) != 0 || info.state == kMemCommit;
}

bool write_watch_poll(uint64_t addr, uint64_t size, uint64_t* pages_out, size_t cap, size_t* count_out) {
    if (count_out) *count_out = 0;
    if (size == 0) return true;
    // GetWriteWatch answers in one call only while the buffer is large enough; grow it when it is not.
    ULONG_PTR count = ULONG_PTR(cap);
    ULONG granularity = 0;
    PVOID* slots = reinterpret_cast<PVOID*>(pages_out);
    if (pages_out) {
        DWORD r = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<PVOID>(addr), SIZE_T(size), slots, &count, &granularity);
        if (r == ERROR_MORE_DATA) {
            // More pages than the caller's buffer: report the count (the caller must assume everything).
            if (count_out) *count_out = size_t(count);
            return false;
        }
        if (r != ERROR_SUCCESS) return false;
        if (count_out) *count_out = size_t(count);
        return true;
    }
    // Count only.
    DWORD r = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<PVOID>(addr), SIZE_T(size), nullptr, &count, &granularity);
    if (r != ERROR_SUCCESS) return false;
    if (count_out) *count_out = size_t(count);
    return true;
}

bool write_watch_reset(uint64_t addr, uint64_t size) {
    if (size == 0) return true;
    return ResetWriteWatch(reinterpret_cast<PVOID>(addr), SIZE_T(size)) == 0;
}

void* write_watch_private_view(uint64_t, uint64_t) { return nullptr; }
void write_watch_private_view_unmap(void*, uint64_t) {}

}  // namespace nxrt::os
