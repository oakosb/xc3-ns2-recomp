// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: errors, time, thread CPU time, yielding.
#include "os_posix.h"

#include <fcntl.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace nxrt::os {
namespace posix_detail {

thread_local uint32_t t_last_error = 0;

uint32_t error_from_errno(int e) {
    switch (e) {
        case 0: return kErrorSuccess;
        case ENOENT: return kErrorFileNotFound;
        case ENOTDIR: return kErrorPathNotFound;
        case EACCES:
        case EPERM: return kErrorAccessDenied;
        case EEXIST: return kErrorAlreadyExists;
        case EBADF: return kErrorInvalidHandle;
        case ENOMEM: return kErrorNotEnoughMemory;
        case EINVAL: return kErrorInvalidParameter;
        case ENOSYS: return kErrorNotSupported;
        case EFAULT: return kErrorInvalidAddress;
        case EOVERFLOW: return kErrorInsufficientBuffer;
        default: return uint32_t(e) | 0x20000000u;   // a host error the callers only print
    }
}
void set_error_from_errno(int e) { t_last_error = e ? error_from_errno(e) : 0; }

int64_t monotonic_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ns_of(ts);
}
int64_t realtime_ns() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ns_of(ts);
}

timespec deadline_from_now(int64_t ns) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (ns < 0) ns = int64_t(1) << 62;   // ~146 years: "forever" without the EOVERFLOW of a real infinity
    ts.tv_sec += time_t(ns / 1000000000ll);
    ts.tv_nsec += long(ns % 1000000000ll);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

void warn_once(const char* what) {
    // The callers pass string literals (static storage), so the set is keyed on the pointer.
    static std::mutex mu;
    static const char* seen[64] = {};
    static int next = 0;
    std::lock_guard<std::mutex> lk(mu);
    for (int i = 0; i < next; ++i)
        if (seen[i] == what) return;
    if (next < 64) seen[next++] = what;
    std::fprintf(stderr, "nxrt: %s (not supported by this host)\n", what);
    std::fflush(stderr);
}

}  // namespace posix_detail

uint32_t last_error() { return posix_detail::t_last_error; }
void set_last_error(uint32_t e) { posix_detail::t_last_error = e; }

int64_t qpc_ticks() { return posix_detail::monotonic_ns(); }
int64_t qpc_hz() { return 1000000000; }
int64_t qpc_ns() { return posix_detail::monotonic_ns(); }

uint64_t tick_ms64() {
    // Milliseconds since the process started (GetTickCount64 counts from boot; the runtime only uses differences).
    static const uint64_t start = posix_detail::monotonic_ns();
    return (posix_detail::monotonic_ns() - start) / 1000000ull;
}

uint64_t wall_filetime_100ns() { return uint64_t(posix_detail::realtime_ns()) / 100 + posix_detail::kUnixEpochFiletime; }

void sleep_ms(uint32_t ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }
    timespec ts;
    ts.tv_sec = time_t(ms / 1000);
    ts.tv_nsec = long(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

void sleep_ns(int64_t ns) {
    if (ns <= 0) {
        sched_yield();
        return;
    }
    timespec req;
    req.tv_sec = time_t(ns / 1000000000ll);
    req.tv_nsec = long(ns % 1000000000ll);
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == -1 && errno == EINTR) {}
}

void yield() {
    // SwitchToThread: hand the processor to another thread of equal priority when there is one.
    sched_yield();
}

namespace posix_detail {
double cycles_per_ns() {
    // Measured once: TSC cycles per nanosecond of wall time over a short busy loop.
    static const double rate = [] {
#if defined(__x86_64__) || defined(__i386__)
        const int64_t t0 = monotonic_ns();
        const uint64_t c0 = __builtin_ia32_rdtsc();
        while (monotonic_ns() - t0 < 2000000) {}
        const uint64_t c1 = __builtin_ia32_rdtsc();
        const int64_t t1 = monotonic_ns();
        if (c1 > c0 && t1 > t0) return double(c1 - c0) / double(t1 - t0);
#endif
        return 0.0;
    }();
    return rate;
}
}  // namespace posix_detail

}  // namespace nxrt::os
