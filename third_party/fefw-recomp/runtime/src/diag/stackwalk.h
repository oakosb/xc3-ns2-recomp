// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: host stack capture without allocation (safe to call while another thread is suspended).
//
// This header and its .cpp are the runtime's one platform exception: the Windows branch of the .cpp includes <windows.h> for
// RtlLookupFunctionEntry / RtlVirtualUnwind, and the other branch includes <execinfo.h> for backtrace(). Nothing else in the runtime
// names a host API outside nxrt/os.h.
#pragma once
#include <cstddef>
#include <cstdint>

#include "nxrt/os.h"

namespace nxrt::detail {

// Walks the host stack described by *ctx. Windows: RtlVirtualUnwind from the thread's registers, starting at ctx->rip (the
// first frame written is the instruction pointer). Other hosts: another thread's stack cannot be unwound from its registers, so
// only ctx->rip is written (one frame: where the thread is). Writes up to `max` addresses. Does not modify *ctx. Never
// allocates on the Windows branch.
size_t capture_stack(const os::ThreadContext* ctx, uint64_t* frames, size_t max);

// The host stack of the CALLING thread right now (libc backtrace() where that is the only walk; the same register walk on
// Windows). What the crash handler uses on a host that gives it no fault registers to unwind.
// Writes up to `max` addresses; returns how many.
size_t capture_stack_now(uint64_t* frames, size_t max);

}  // namespace nxrt::detail
