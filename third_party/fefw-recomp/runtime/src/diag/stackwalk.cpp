// SPDX-License-Identifier: GPL-3.0-or-later
// Pattern from smo-recomp runtime/core/hostrt.c crash_filter (RtlVirtualUnwind loop).
// Two branches (see the header): Windows unwinds another thread's stack from its registers; other hosts use libc's backtrace().
#include "stackwalk.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__ANDROID__)
// Bionic has no execinfo.h/backtrace(). The NDK ships libunwind, whose _Unwind_Backtrace walks the calling thread.
#include <unwind.h>
#else
#include <execinfo.h>
#endif

namespace nxrt::detail {

#if defined(_WIN32)

namespace {

bool stack_readable(uint64_t addr, size_t bytes) {
    if (addr < 0x10000 || (addr & 7) != 0) return false;
    os::MemoryInfo mbi{};
    if (!os::vm_query(addr, &mbi)) return false;
    if (mbi.state != os::kMemCommit) return false;
    if (mbi.protect & (os::kPageGuard | os::kPageNoAccess)) return false;
    const uint32_t kReadable = os::kPageReadonly | os::kPageReadWrite | os::kPageExecuteRead | os::kPageExecuteReadWrite;
    if (!(mbi.protect & kReadable)) return false;
    const uint64_t region_end = mbi.base_address + mbi.region_size;
    return addr + bytes <= region_end;
}

}  // namespace

size_t capture_stack(const os::ThreadContext* ctx, uint64_t* frames, size_t max) {
    if (!ctx || !frames || max == 0) return 0;
    CONTEXT c{};
    c.Rip = ctx->rip;
    c.Rsp = ctx->rsp;
    c.Rbp = ctx->rbp;
    size_t n = 0;
    __try {
        while (n < max && c.Rip) {
            frames[n++] = c.Rip;
            DWORD64 image_base = 0;
            RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
            if (!rf) {  // leaf function without unwind info: the return address is at [rsp]
                if (!stack_readable(c.Rsp, sizeof(DWORD64))) break;
                c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                c.Rsp += 8;
                if (n > 1) break;   // only the first frame may be a leaf; anything else means we lost the chain
                continue;
            }
            if (!stack_readable(c.Rsp, 64)) break;
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Under Wine/Proton, unwinding a thread suspended inside a unix-call transition can fault in ntdll!RtlVirtualUnwind.
    }
    return n;
}

size_t capture_stack_now(uint64_t* frames, size_t max) {
    // The calling thread's registers, then the same walk.
    CONTEXT c{};
    RtlCaptureContext(&c);
    os::ThreadContext tc{};
    tc.rip = c.Rip;
    tc.rsp = c.Rsp;
    tc.rbp = c.Rbp;
    return capture_stack(&tc, frames, max);
}

#else

size_t capture_stack(const os::ThreadContext* ctx, uint64_t* frames, size_t max) {
    // Another thread's stack cannot be unwound from its registers with a public, allocation-free interface here (backtrace() and
    // _Unwind_Backtrace() walk the CALLING thread). What is true is where the thread is: its instruction pointer, once. The
    // watchdog and the sampler show that, and the watchdog adds the thread's saved guest context (watchdog.cpp).
    (void)ctx;
    if (!frames || max == 0) return 0;
    frames[0] = ctx ? ctx->rip : 0;
    return frames[0] ? 1 : 0;
}

size_t capture_stack_now(uint64_t* frames, size_t max) {
#if defined(__ANDROID__)
    if (!frames || max == 0) return 0;
    struct State {
        uint64_t* frames;
        size_t max;
        size_t n;
    } state{frames, max, 0};
    _Unwind_Backtrace(
        [](struct _Unwind_Context* ctx, void* arg) -> _Unwind_Reason_Code {
            auto* s = static_cast<State*>(arg);
            if (s->n >= s->max) return _URC_END_OF_STACK;
            const uintptr_t ip = _Unwind_GetIP(ctx);
            if (ip) s->frames[s->n++] = static_cast<uint64_t>(ip);
            return _URC_NO_REASON;
        },
        &state);
    return state.n;
#else
    if (!frames || max == 0) return 0;
    void* bt[64];
    const int want = static_cast<int>(max < 64 ? max : 64);
    const int n = backtrace(bt, want);
    for (int i = 0; i < n; ++i) frames[i] = reinterpret_cast<uint64_t>(bt[i]);
    return n > 0 ? static_cast<size_t>(n) : 0;
#endif
}

#endif

}  // namespace nxrt::detail
