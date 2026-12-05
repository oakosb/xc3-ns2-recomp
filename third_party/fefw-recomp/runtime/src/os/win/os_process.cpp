// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: process and system information, libraries, random bytes, console output and control.
#include "os_win.h"

#include <bcrypt.h>
#include <intrin.h>
#include <psapi.h>
#include <sysinfoapi.h>   // GetLogicalProcessorInformationEx (left out by WIN32_LEAN_AND_MEAN)
#include <tlhelp32.h>

#include <cstring>
#include <vector>

namespace nxrt::os {

bool system_memory_status(MemoryStatus* out) {
    if (!out) return false;
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms)) return false;
    out->total_phys = ms.ullTotalPhys;
    out->avail_phys = ms.ullAvailPhys;
    out->total_page_file = ms.ullTotalPageFile;
    out->avail_page_file = ms.ullAvailPageFile;
    out->total_virtual = ms.ullTotalVirtual;
    out->avail_virtual = ms.ullAvailVirtual;
    out->memory_load = ms.dwMemoryLoad;
    return true;
}

bool process_memory_info(ProcessMemory* out) {
    if (!out) return false;
    PROCESS_MEMORY_COUNTERS_EX pm;
    pm.cb = sizeof pm;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm)) return false;
    out->peak_working_set = pm.PeakWorkingSetSize;
    out->working_set = pm.WorkingSetSize;
    out->pagefile_usage = pm.PagefileUsage;
    out->peak_pagefile_usage = pm.PeakPagefileUsage;
    out->private_bytes = pm.PrivateUsage;
    out->page_faults = 0;   // not reported by this API
    return true;
}

uint32_t process_handle_count() {
    DWORD n = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &n) ? n : 0;
}

uint32_t cpu_count() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors;
}

uint32_t page_size() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize;
}

uint64_t allocation_granularity() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwAllocationGranularity;
}

size_t processor_groups(ProcessorGroup* out, size_t cap) {
    if (!out || cap == 0) return 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationGroup, nullptr, &len);
    if (!len) {
        out[0].first_cpu = 0;
        out[0].count = cpu_count();
        out[0].mask = process_affinity_mask();
        return 1;
    }
    std::vector<uint8_t> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationGroup, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) return 0;
    size_t n = 0;
    for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Relationship == RelationGroup) {
            auto* g = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
            const WORD active = g->Group.ActiveGroupCount;
            for (WORD i = 0; i < active && n < cap; ++i) {
                out[n].first_cpu = 0;
                out[n].count = g->Group.GroupInfo[i].ActiveProcessorCount;
                out[n].mask = g->Group.GroupInfo[i].ActiveProcessorMask;
                ++n;
            }
        }
        off += e->Size;
    }
    return n;
}

size_t processor_cores(CoreInfo* out, size_t cap) {
    if (!out || cap == 0) return 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return 0;
    std::vector<uint8_t> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) return 0;
    size_t n = 0;
    for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore && n < cap) {
            out[n].mask = e->Processor.GroupMask[0].Mask;
            out[n].efficiency_class = e->Processor.EfficiencyClass;
            ++n;
        }
        off += e->Size;
    }
    return n;
}

bool process_cpu_times_100ns(int64_t* user, int64_t* kernel) {
    FILETIME created{}, exited{}, k{}, u{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &k, &u)) return false;
    if (user) *user = int64_t((uint64_t(u.dwHighDateTime) << 32) | u.dwLowDateTime);
    if (kernel) *kernel = int64_t((uint64_t(k.dwHighDateTime) << 32) | k.dwLowDateTime);
    return true;
}

bool system_cpu_times_100ns(int64_t* idle, int64_t* kernel, int64_t* user) {
    FILETIME i{}, k{}, u{};
    if (!GetSystemTimes(&i, &k, &u)) return false;
    const auto ft = [](const FILETIME& f) { return int64_t((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime); };
    if (idle) *idle = ft(i);
    if (kernel) *kernel = ft(k);   // includes the idle time, as Win32 reports it
    if (user) *user = ft(u);
    return true;
}

uint32_t process_thread_count() {
    // The threads of this process in the system's process information.
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    uint32_t n = 0;
    THREADENTRY32 te;
    te.dwSize = sizeof te;
    const DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == pid) ++n;
    CloseHandle(snap);
    return n;
}

void cpu_info(char vendor[13], char* brand, size_t brand_cap) {
    if (vendor) std::memset(vendor, 0, 13);
    if (brand && brand_cap) brand[0] = 0;
    int regs[4];
    char v[13] = {};
    __cpuid(regs, 0);
    *reinterpret_cast<int*>(v + 0) = regs[1];
    *reinterpret_cast<int*>(v + 4) = regs[3];
    *reinterpret_cast<int*>(v + 8) = regs[2];
    if (vendor) std::memcpy(vendor, v, 12);
    if (brand && brand_cap >= 48) {
        // The brand string: three CPUID leaves of 16 bytes each (null-padded in a 48-byte buffer).
        char* b = brand;
        __cpuid(regs, 0x80000000);
        const unsigned max_leaf = unsigned(regs[0]);
        if (max_leaf >= 0x80000004) {
            for (unsigned leaf = 0x80000002; leaf <= 0x80000004; ++leaf) {
                __cpuid(regs, int(leaf));
                std::memcpy(b, regs, 16);
                b += 16;
            }
            brand[47] = 0;
        }
    }
}

uint64_t image_base() { return uint64_t(GetModuleHandleW(nullptr)); }

std::string executable_path() {
    std::wstring w(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, w.data(), DWORD(w.size()));
        if (n == 0) return std::string();
        if (n < w.size()) {
            w.resize(n);
            break;
        }
        w.resize(w.size() * 2);
    }
    return narrow(w);
}

std::string executable_dir() {
    const std::string p = executable_path();
    const size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : p.substr(0, slash);
}

void* library_load(const char* name) {
    if (!name) return nullptr;
    HMODULE h = LoadLibraryA(name);
    if (!h && !std::strchr(name, '\\') && !std::strchr(name, '/')) {
        // A bare name: try the DLL of this host (a "libfoo.so"-style name from a portable caller).
        std::string dll = name;
        if (dll.size() < 4 || std::strcmp(dll.c_str() + dll.size() - 4, ".dll") != 0) dll += ".dll";
        h = LoadLibraryA(dll.c_str());
    }
    return h;
}

void* library_symbol(void* lib, const char* name) { return lib && name ? reinterpret_cast<void*>(GetProcAddress(HMODULE(lib), name)) : nullptr; }
void library_free(void* lib) {
    if (lib) FreeLibrary(HMODULE(lib));
}

bool random_bytes(void* out, size_t n) {
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

void debug_write(const char* utf8) {
    if (utf8) OutputDebugStringA(utf8);
}

int message_box(const char* utf8_text, const char* utf8_caption) {
    const int r = MessageBoxW(nullptr, widen(utf8_text ? utf8_text : "").c_str(), widen(utf8_caption ? utf8_caption : "").c_str(), MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return r ? IDOK : 0;
}

bool (*g_ctrl_handler)(uint32_t) = nullptr;
BOOL WINAPI ctrl_dispatcher(DWORD type) {
    // The handler says whether it dealt with the event; otherwise the default action (exit) runs.
    bool (*fn)(uint32_t) = g_ctrl_handler;
    return fn && fn(type) ? TRUE : FALSE;
}

bool set_console_ctrl_handler(bool (*fn)(uint32_t event), bool add) {
    if (add) {
        g_ctrl_handler = fn;
        return SetConsoleCtrlHandler(ctrl_dispatcher, TRUE) != 0;
    }
    g_ctrl_handler = nullptr;
    return SetConsoleCtrlHandler(ctrl_dispatcher, FALSE) != 0;
}

}  // namespace nxrt::os
