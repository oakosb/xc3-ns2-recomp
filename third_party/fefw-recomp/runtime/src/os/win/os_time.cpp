// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: errors, time, thread CPU time, yielding, exit.
#include "os_win.h"

namespace nxrt::os {

uint32_t last_error() { return GetLastError(); }
void set_last_error(uint32_t e) { SetLastError(e); }

int64_t qpc_ticks() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t qpc_hz() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

int64_t qpc_ns() {
    static const int64_t hz = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    // 64-bit ticks at 10 MHz fit for ~29 years; keep the full precision without overflow.
    const uint64_t ticks = uint64_t(v.QuadPart);
    const uint64_t sec = ticks / uint64_t(hz);
    const uint64_t rem = ticks % uint64_t(hz);
    return int64_t(sec * 1000000000ull + rem * 1000000000ull / uint64_t(hz));
}

uint64_t tick_ms64() { return GetTickCount64(); }

uint64_t wall_filetime_100ns() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

void sleep_ms(uint32_t ms) { Sleep(ms); }

void sleep_ns(int64_t ns) {
    // A high-resolution waitable timer (Windows 10 1803+), else the coarse sleep.
    if (ns <= 0) {
        SwitchToThread();
        return;
    }
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h) CloseHandle(h);
        }
    };
    thread_local Timer timer;
    if (!timer.h) {
        Sleep(DWORD((ns + 999999) / 1000000));
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(ns / 100);   // relative, in 100 ns units
    if (!SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE)) {
        Sleep(DWORD((ns + 999999) / 1000000));
        return;
    }
    WaitForSingleObject(timer.h, INFINITE);
}

void yield() { SwitchToThread(); }

void thread_cpu_times_100ns(int64_t* user, int64_t* kernel) {
    FILETIME created{}, exited{}, k{}, u{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &k, &u)) {
        if (user) *user = 0;
        if (kernel) *kernel = 0;
        return;
    }
    if (user) *user = int64_t((uint64_t(u.dwHighDateTime) << 32) | u.dwLowDateTime);
    if (kernel) *kernel = int64_t((uint64_t(k.dwHighDateTime) << 32) | k.dwLowDateTime);
}

[[noreturn]] void terminate_process(uint32_t code) {
    TerminateProcess(GetCurrentProcess(), code);
    TerminateThread(GetCurrentThread(), code);
    for (;;) Sleep(INFINITE);
}

[[noreturn]] void exit_thread(uint32_t code) { ExitThread(code); }

}  // namespace nxrt::os
