// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: process and system information. Memory status, the process's memory and CPU time, handle and
// thread counts, processors (count, groups, cores, brand), the executable's path, libraries, random bytes,
// console output and control, process termination.
#include "os_posix.h"

#include <dlfcn.h>
#include <link.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <unistd.h>
#if defined(__ANDROID__)
#include <android/log.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
namespace fs = std::filesystem;
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace nxrt::os {
namespace {

// Reads a whole small file (the /proc and /sys files below); "" when it cannot be read.
std::string read_small_file(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::string();
    std::string out;
    char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) out.append(buf, size_t(n));
    close(fd);
    return out;
}

// The value of "key:" in a /proc/.../status text, 0 when it is not there.
uint64_t status_value(const std::string& text, const char* key) {
    size_t pos = 0;
    const size_t klen = std::strlen(key);
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        if (text.compare(pos, klen, key) == 0) {
            unsigned long long v = 0;
            if (sscanf(text.c_str() + pos + klen, " %llu", &v) == 1) return v;
        }
        pos = eol + 1;
    }
    return 0;
}

}  // namespace

[[noreturn]] void terminate_process(uint32_t code) {
    // TerminateProcess: no destructors, no atexit handlers (guest threads are still running).
    _exit(int(code & 0xFFu));
}

[[noreturn]] void exit_thread(uint32_t code) {
    // ExitThread ends the calling thread; a join on it returns from then on. The code is kept in the thread's
    // record (the trampoline's cleanup publishes the exit) for whoever asks for it.
    if (posix_detail::ThreadRec* r = posix_detail::current_thread_rec()) r->ret = code;
    if (sigjmp_buf* jb = posix_detail::current_thread_exit_jmp()) siglongjmp(*jb, 1);
    pthread_exit(reinterpret_cast<void*>(uintptr_t(code)));
}

bool system_memory_status(MemoryStatus* out) {
    if (!out) return false;
    *out = MemoryStatus();
    struct sysinfo si;
    if (sysinfo(&si) != 0) return false;
    const uint64_t unit = uint64_t(si.mem_unit);
    out->total_phys = uint64_t(si.totalram) * unit;
    out->avail_phys = uint64_t(si.freeram) * unit;
    // The page file is the swap; the available part is what is still free in it.
    out->total_page_file = out->total_phys + uint64_t(si.totalswap) * unit;
    out->avail_page_file = out->avail_phys + uint64_t(si.freeswap) * unit;
    // MemAvailable is the kernel's estimate of what it can give out without swapping (it counts the reclaimable
    // caches), which is the useful "free" number.
    const std::string meminfo = read_small_file("/proc/meminfo");
    unsigned long long total_kb = 0, avail_kb = 0;
    for (const char* key : {"MemTotal:", "MemAvailable:"}) {
        const size_t pos = meminfo.find(key);
        if (pos == std::string::npos) continue;
        unsigned long long v = 0;
        if (sscanf(meminfo.c_str() + pos + std::strlen(key), " %llu kB", &v) == 1) {
            if (key[4] == 'T') total_kb = v;
            else avail_kb = v;
        }
    }
    if (total_kb) out->total_phys = total_kb * 1024;
    if (avail_kb) out->avail_phys = std::min<uint64_t>(out->total_phys, avail_kb * 1024);
    out->avail_page_file = out->avail_phys + uint64_t(si.freeswap) * unit;
    // Virtual: the user half of the address space, minus what is mapped.
    out->total_virtual = 0x800000000000ull;
    out->avail_virtual = out->total_virtual;
    unsigned long pages = 0;
    if (FILE* f = fopen("/proc/self/statm", "r")) {
        if (fscanf(f, "%lu", &pages) == 1) out->avail_virtual -= std::min<uint64_t>(out->avail_virtual, pages * 4096ull);
        fclose(f);
    }
    out->memory_load = out->total_phys ? uint32_t(100 - out->avail_phys * 100 / out->total_phys) : 0;
    return true;
}

bool process_memory_info(ProcessMemory* out) {
    if (!out) return false;
    *out = ProcessMemory();
    // Read /proc/self/status once: O(1) per-CPU kernel RSS counters, avoiding /proc/self/smaps_rollup's ~38 ms
    // mmap_lock VMA walk over hundreds of thousands of sparse guest mappings that stalled the render thread every 2 s.
    const std::string status = read_small_file("/proc/self/status");
    const uint64_t rss_kb = status_value(status, "VmRSS:");
    const uint64_t anon_kb = status_value(status, "RssAnon:");
    const uint64_t shmem_kb = status_value(status, "RssShmem:");
    const uint64_t swap_kb = status_value(status, "VmSwap:");
    out->peak_working_set = status_value(status, "VmHWM:") * 1024;
    if (rss_kb || anon_kb || shmem_kb) {
        out->working_set = rss_kb * 1024;
        out->private_bytes = (anon_kb + shmem_kb + swap_kb) * 1024;
        out->peak_pagefile_usage = out->private_bytes;
        out->pagefile_usage = out->private_bytes;
    } else if (FILE* f = fopen("/proc/self/statm", "r")) {
        const long ps = sysconf(_SC_PAGESIZE);
        unsigned long size = 0, resident = 0, shared = 0, text = 0, lib = 0, data = 0;
        if (fscanf(f, "%lu %lu %lu %lu %lu %lu", &size, &resident, &shared, &text, &lib, &data) >= 6) {
            out->working_set = uint64_t(resident) * uint64_t(ps);
            out->private_bytes = uint64_t(data) * uint64_t(ps);
            out->peak_pagefile_usage = out->private_bytes;
            out->pagefile_usage = out->private_bytes;
        }
        fclose(f);
    }
    if (out->peak_working_set < out->working_set) out->peak_working_set = out->working_set;
    // Peak resident set and the minor + major faults: /proc/self/stat fields 10, 12 (after the comm field).
    const std::string stat = read_small_file("/proc/self/stat");
    if (const char* rp = std::strrchr(stat.c_str(), ')')) {
        unsigned long long majflt = 0, minflt = 0;
        // after ')': " S ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime ..."
        if (sscanf(rp + 1, " %*c %*llu %*llu %*llu %*llu %*llu %*u %llu %*llu %llu", &minflt, &majflt) == 2)
            out->page_faults = uint32_t(minflt + majflt);
    }
    return true;
}

uint32_t process_handle_count() {
    // The open descriptors of the process.
    uint32_t n = 0;
    std::error_code ec;
    for (fs::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}

uint32_t process_thread_count() {
    const std::string status = read_small_file("/proc/self/status");
    return uint32_t(status_value(status, "Threads:"));
}

bool process_cpu_times_100ns(int64_t* user, int64_t* kernel) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return false;
    if (user) *user = (int64_t(ru.ru_utime.tv_sec) * 1000000 + ru.ru_utime.tv_usec) * 10;
    if (kernel) *kernel = (int64_t(ru.ru_stime.tv_sec) * 1000000 + ru.ru_stime.tv_usec) * 10;
    return true;
}

bool system_cpu_times_100ns(int64_t* idle, int64_t* kernel, int64_t* user) {
    // /proc/stat, the "cpu " line: user nice system idle iowait irq softirq steal ... in clock ticks. Win32's
    // kernel figure includes the idle time, so the split here does too.
    if (idle) *idle = 0;
    if (kernel) *kernel = 0;
    if (user) *user = 0;
    const std::string stat = read_small_file("/proc/stat");
    if (stat.compare(0, 4, "cpu ") != 0) return false;
    unsigned long long v[10] = {};
    int n = sscanf(stat.c_str(), "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4],
                   &v[5], &v[6], &v[7], &v[8], &v[9]);
    if (n < 4) return false;
    for (int i = n; i < 10; ++i) v[i] = 0;
    long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0) ticks = 100;
    const int64_t per = 10000000 / ticks, rest = 10000000 % ticks;
    const auto units = [&](unsigned long long t) { return int64_t(t) * per + int64_t(t) * rest / ticks; };
    const unsigned long long idle_ticks = v[3] + v[4];            // idle + iowait
    const unsigned long long user_ticks = v[0] + v[1];            // user + nice
    const unsigned long long sys_ticks = v[2] + v[5] + v[6];      // system + irq + softirq
    if (idle) *idle = units(idle_ticks);
    if (user) *user = units(user_ticks);
    if (kernel) *kernel = units(sys_ticks + idle_ticks);          // includes idle, as GetSystemTimes does
    return true;
}

uint32_t cpu_count() {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? uint32_t(n) : 1;
}

uint32_t page_size() { return uint32_t(posix_detail::page_size_cached()); }

uint64_t allocation_granularity() { return 0x10000; }

size_t processor_groups(ProcessorGroup* out, size_t cap) {
    // One group (Linux has no processor groups): the processors the process may run on.
    if (cap == 0 || !out) return 0;
    out[0].first_cpu = 0;
    out[0].count = cpu_count();
    out[0].mask = process_affinity_mask();
    return 1;
}

namespace {
size_t processor_cores_scan(CoreInfo* out, size_t cap) {
    // The physical cores from /sys/devices/system/cpu/cpuN/topology: the processors sharing a (package, core)
    // id are one core. The efficiency class comes from the maximum frequency where the kernel exposes it.
    struct Cpu {
        int package = 0, core = 0;
        uint64_t max_freq = 0;
    };
    std::map<int, Cpu> cpus;
    for (int n = 0; n < 1024; ++n) {
        char path[160];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_id", n);
        std::ifstream id(path);
        if (!id) break;
        Cpu c;
        id >> c.core;
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", n);
        {
            std::ifstream p(path);
            if (p) p >> c.package;
        }
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", n);
        {
            std::ifstream f(path);
            if (f) f >> c.max_freq;
        }
        cpus[n] = c;
    }
    std::map<std::pair<int, int>, uint64_t> cores;      // (package, core) -> processor mask
    std::map<std::pair<int, int>, uint64_t> freq;       // and the top frequency seen on it
    for (const auto& [n, c] : cpus) {
        if (n >= 64) continue;
        cores[{c.package, c.core}] |= 1ull << n;
        freq[{c.package, c.core}] = std::max(freq[{c.package, c.core}], c.max_freq);
    }
    // On Intel hybrid CPUs, Linux exposes exact P-core / E-core CPU lists under /sys/devices/cpu_core/cpus and
    // /sys/devices/cpu_atom/cpus. Fall back to a max-frequency spread (>20%) when those sysfs nodes are absent.
    auto parse_cpu_list = [](const char* path) -> uint64_t {
        const std::string s = read_small_file(path);
        if (s.empty()) return 0;
        uint64_t mask = 0;
        const char* p = s.c_str();
        while (*p) {
            while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r') ++p;
            if (!*p) break;
            char* end = nullptr;
            const unsigned long a = std::strtoul(p, &end, 10);
            if (end == p) break;
            unsigned long b = a;
            if (*end == '-') {
                p = end + 1;
                b = std::strtoul(p, &end, 10);
            }
            for (unsigned long i = a; i <= b && i < 64; ++i) mask |= 1ull << i;
            p = end;
        }
        return mask;
    };
    const uint64_t sysfs_p = parse_cpu_list("/sys/devices/cpu_core/cpus");
    const uint64_t sysfs_e = parse_cpu_list("/sys/devices/cpu_atom/cpus");
    const bool sysfs_hybrid = sysfs_p != 0 && sysfs_e != 0;
    uint64_t lo = 0, hi = 0;
    for (const auto& [k, f] : freq) {
        if (!f) continue;
        if (!lo || f < lo) lo = f;
        if (f > hi) hi = f;
    }
    const bool freq_hybrid = !sysfs_hybrid && lo && hi && lo * 5 < hi * 4;
    size_t n = 0;
    for (const auto& [k, mask] : cores) {
        if (out && n < cap) {
            out[n].mask = mask;
            if (sysfs_hybrid) {
                out[n].efficiency_class = (mask & sysfs_p) ? 1u : 0u;
            } else {
                out[n].efficiency_class = freq_hybrid && freq[k] ? (freq[k] * 2 > lo + hi ? 1u : 0u) : 0u;
            }
        }
        ++n;
    }
    return n;
}
}  // namespace

size_t processor_cores(CoreInfo* out, size_t cap) {
    // Built once: /sys topology does not change while the process runs, and this query opens three files per CPU. The scheduler
    // asks for the core list several times per decision and twice per call (once for the count, once to fill), which came to 14
    // full scans in the first six seconds of a run - the boot stall's dominant cost (perf: half the samples in seq_read).
    static const std::vector<CoreInfo> all = [] {
        std::vector<CoreInfo> v(64);            // the mask width the scan builds against
        v.resize(processor_cores_scan(v.data(), v.size()));
        return v;
    }();
    const size_t n = (out && cap) ? std::min(cap, all.size()) : 0;
    if (n) std::copy(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n), out);
    return all.size();
}

void cpu_info(char vendor[13], char* brand, size_t brand_cap) {
    if (vendor) std::memset(vendor, 0, 13);
    if (brand && brand_cap) brand[0] = 0;
    const std::string info = read_small_file("/proc/cpuinfo");
    size_t pos = 0;
    bool have_vendor = false, have_brand = false;
    while (pos < info.size() && !(have_vendor && have_brand)) {
        size_t eol = info.find('\n', pos);
        if (eol == std::string::npos) eol = info.size();
        const std::string line = info.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            const std::string key = line.substr(0, colon);
            std::string val = line.substr(colon + 1);
            while (!val.empty() && val.front() == ' ') val.erase(val.begin());
            while (!val.empty() && (val.back() == ' ' || val.back() == '\r')) val.pop_back();
            if (!have_vendor && key.find("vendor_id") != std::string::npos && vendor) {
                std::strncpy(vendor, val.c_str(), 12);
                vendor[12] = 0;
                have_vendor = true;
            } else if (!have_brand && (key.find("model name") != std::string::npos || key == "Hardware" || key == "Model") && brand) {
                std::snprintf(brand, brand_cap, "%s", val.c_str());
                have_brand = true;
            }
        }
        pos = eol + 1;
    }
    // Without /proc/cpuinfo: the CPUID of this processor.
    if (!have_vendor && vendor) {
#if defined(__x86_64__) || defined(__i386__)
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __get_cpuid(0, &eax, &ebx, &ecx, &edx);
        char v[13] = {};
        *reinterpret_cast<unsigned int*>(v + 0) = ebx;
        *reinterpret_cast<unsigned int*>(v + 4) = edx;
        *reinterpret_cast<unsigned int*>(v + 8) = ecx;
        std::memcpy(vendor, v, 12);
#else
        std::strncpy(vendor, "unknown", 12);
#endif
    }
}

uint64_t image_base() {
    // The main executable's load address: dladdr on a function that lives in it (the test and game
    // executables export their symbols), else the first link map entry, which is the executable.
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(&image_base), &info) && info.dli_fbase) return uint64_t(info.dli_fbase);
#if !defined(__ANDROID__)
    void* main = dlopen(nullptr, RTLD_NOW);
    struct link_map* lm = nullptr;
    if (main && dlinfo(main, RTLD_DI_LINKMAP, &lm) == 0 && lm) return uint64_t(lm->l_addr);
#endif
    // Android: the game code lives in libmain.so, whose dladdr base was returned above. Bionic has no dlinfo/link_map.
    return 0;
}

std::string executable_path() {
#if defined(__ANDROID__)
    // /proc/self/exe is the zygote's /system/bin/app_process64 on Android. The game/runtime code is in libmain.so; its
    // dladdr path is the meaningful "program" location (directories beside it are on the app's read-only lib dir).
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(&executable_path), &info) && info.dli_fname && *info.dli_fname) return info.dli_fname;
#endif
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return std::string();
    buf[n] = 0;
    return std::string(buf);
}

std::string executable_dir() {
    const std::string p = executable_path();
    const size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? std::string() : p.substr(0, slash);
}

bool read_memory(uint64_t addr, void* out, size_t size) {
    // process_vm_readv on ourselves: an unmapped or protected page answers with a failure instead of a fault.
    if (size == 0) return true;
    iovec local{out, size};
    iovec remote{reinterpret_cast<void*>(addr), size};
    const ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return r == ssize_t(size);
}

bool write_memory(uint64_t addr, const void* in, size_t size) {
    if (size == 0) return true;
    iovec local{const_cast<void*>(in), size};
    iovec remote{reinterpret_cast<void*>(addr), size};
    const ssize_t r = process_vm_writev(getpid(), &local, 1, &remote, 1, 0);
    return r == ssize_t(size);
}

void* library_load(const char* name) {
    if (!name) return nullptr;
    void* h = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (!h && !std::strchr(name, '/')) {
        // A bare name ("nvml.dll", "SDL3"): look for the shared object of this host.
        std::string so = std::string("lib") + name;
        const size_t dot = so.find_last_of('.');
        if (dot != std::string::npos) so.erase(dot);
        so += ".so";
        h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    return h;
}

void* library_symbol(void* lib, const char* name) {
    return lib && name ? dlsym(lib, name) : nullptr;
}

void library_free(void* lib) {
    if (lib) dlclose(lib);
}

bool random_bytes(void* out, size_t n) {
    if (n == 0) return true;
    size_t done = 0;
    while (done < n) {
        const ssize_t r = getrandom(static_cast<char*>(out) + done, n - done, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            // The urandom device still works where the syscall is filtered.
            const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            while (done < n) {
                const ssize_t k = read(fd, static_cast<char*>(out) + done, n - done);
                if (k <= 0) break;
                done += size_t(k);
            }
            close(fd);
            return done == n;
        }
        done += size_t(r);
    }
    return true;
}

void debug_write(const char* utf8) {
    if (!utf8) return;
    const size_t n = std::strlen(utf8);
#if defined(__ANDROID__)
    // ADB logcat is the only console an Android app has; keep the stderr write for adb shell runs as well.
    __android_log_write(ANDROID_LOG_INFO, "nxrt", utf8);
#endif
    if (n) ::write(2, utf8, n);
    if (!n || utf8[n - 1] != '\n') ::write(2, "\n", 1);
}

int message_box(const char* utf8_text, const char* utf8_caption) {
    // No desktop message box from the runtime: the message goes to stderr (the log mirrors it).
    char line[2048];
    std::snprintf(line, sizeof line, "%s%s%s", utf8_caption && *utf8_caption ? utf8_caption : "",
                  utf8_caption && *utf8_caption ? ": " : "", utf8_text ? utf8_text : "");
    debug_write(line);
    return 1;
}

namespace {
bool (*g_ctrl_handler)(uint32_t) = nullptr;
void ctrl_signal(int sig) {
    // CTRL_C_EVENT = 0, CTRL_BREAK_EVENT = 1, CTRL_CLOSE_EVENT = 2 (the Win32 values).
    const uint32_t event = sig == SIGINT ? 0 : sig == SIGQUIT ? 1 : 2;
    bool (*fn)(uint32_t) = g_ctrl_handler;
    if (fn && fn(event)) return;                      // handled: the process goes on
    signal(sig, SIG_DFL);
    raise(sig);
}
}  // namespace

bool set_console_ctrl_handler(bool (*fn)(uint32_t event), bool add) {
    // One handler at a time (the runtime installs one).
    if (add) {
        g_ctrl_handler = fn;
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_handler = ctrl_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGQUIT, &sa, nullptr);
    } else {
        if (g_ctrl_handler != fn && fn) return false;
        g_ctrl_handler = nullptr;
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
    }
    return true;
}

}  // namespace nxrt::os
