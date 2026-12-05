// SPDX-License-Identifier: GPL-3.0-or-later
// Shared internals of the Windows backend (src/os/win/*.cpp). Not installed. The backend is a thin wrapper
// around the Win32 API (the runtime was written against it); the compile definitions NOMINMAX and
// WIN32_LEAN_AND_MEAN come from the build.
#pragma once

#include "nxrt/os.h"

#include <windows.h>

#include <cstdint>
#include <string>

namespace nxrt::os {
namespace win_detail {

// ---- errors -----------------------------------------------------------------------------------------------------------
// last_error(): GetLastError is the thread's last error already, but the runtime reads it after calls that
// may have run other Win32 functions of their own, so the backend records the failures that matter.
void record_error(uint32_t e);

// ---- time -------------------------------------------------------------------------------------------------------------
constexpr uint64_t kUnixEpochFiletime = 116444736000000000ull;
int64_t monotonic_ns();
int64_t filetime_now_100ns();

// ---- waitables ------------------------------------------------------------------------------------------------------
// Every waitable handle is what Win32 gave us (CreateEvent / CreateSemaphore / CreateMutex / CreateWaitableTimer
// / a thread handle). wait_any is WaitForMultipleObjects.
bool is_waitable_handle(void* h);

// ---- threads --------------------------------------------------------------------------------------------------------
// A thread handle is a real Win32 handle (DuplicateHandle for thread_handle_dup). For Thread::start the
// thread is created with CREATE_SUSPENDED and resume() is ResumeThread.
struct ThreadStart {
    Thread::Fn fn;
    void* arg;
    const char* name;
};
DWORD WINAPI thread_trampoline(void* p);

// The NtQuerySystemInformation thread records of this process (starvation guard), by thread id.
struct NtThreadInfo {
    ULONG context_switches = 0;
    ULONG state = 0;
};
bool nt_thread_info(uint32_t tid, NtThreadInfo* out);

// ---- faults ---------------------------------------------------------------------------------------------------------

}  // namespace win_detail
}  // namespace nxrt::os
