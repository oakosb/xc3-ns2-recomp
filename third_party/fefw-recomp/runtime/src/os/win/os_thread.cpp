// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: threads. Thread::start (created suspended), thread handles, placement of the calling thread
// and of another thread, priorities, affinity, names, CPU time, scheduler state, fibers.
#include "os_win.h"

#include <avrt.h>
#include <mmsystem.h>
#include <psapi.h>

#include <vector>

namespace nxrt::os {

uint32_t current_thread_id() { return GetCurrentThreadId(); }
uint32_t process_id() { return GetCurrentProcessId(); }
uint32_t current_processor_number() {
    PROCESSOR_NUMBER pn{};
    GetCurrentProcessorNumberEx(&pn);
    return pn.Group == 0 ? pn.Number : 0;
}

// ---- Thread ---------------------------------------------------------------------------------------------------------

namespace win_detail {
DWORD WINAPI thread_trampoline(void* p) {
    auto* s = static_cast<ThreadStart*>(p);
    Thread::Fn fn = s->fn;
    void* arg = s->arg;
    delete s;
    return fn ? fn(arg) : 0;
}
}  // namespace win_detail

Thread::~Thread() {
    if (handle_) CloseHandle(HANDLE(handle_));
}

bool Thread::start(Fn fn, void* arg, size_t stack_bytes, const char* name) {
    if (handle_) return false;
    auto* s = new win_detail::ThreadStart{fn, arg, name};
    DWORD tid = 0;
    // Created suspended: the caller places it (priority, affinity, name) and then resumes it.
    HANDLE h = CreateThread(nullptr, stack_bytes, win_detail::thread_trampoline, s, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
    if (!h) {
        delete s;
        return false;
    }
    if (name && *name) SetThreadDescription(h, widen(name).c_str());
    handle_ = h;
    id_ = tid;
    return true;
}

void Thread::resume() {
    if (handle_) ResumeThread(HANDLE(handle_));
}

bool Thread::join(uint32_t timeout_ms) {
    if (!handle_) return true;
    return WaitForSingleObject(HANDLE(handle_), timeout_ms) == WAIT_OBJECT_0;
}

bool Thread::running() {
    if (!handle_) return false;
    return WaitForSingleObject(HANDLE(handle_), 0) == WAIT_TIMEOUT;
}

void Thread::detach() {
    if (!handle_) return;
    CloseHandle(HANDLE(handle_));
    handle_ = nullptr;
    id_ = 0;
}

// ---- thread handles -------------------------------------------------------------------------------------------------

void* thread_handle_current() {
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return nullptr;
    return h;
}

void* thread_handle_dup(void* handle) {
    if (!handle) return nullptr;
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), HANDLE(handle), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return nullptr;
    return h;
}

void thread_handle_close(void* handle) {
    if (handle) CloseHandle(HANDLE(handle));
}

uint32_t thread_handle_id(void* handle) { return handle ? GetThreadId(HANDLE(handle)) : 0; }

// ---- priority / affinity --------------------------------------------------------------------------------------------

bool set_thread_priority(int priority) { return SetThreadPriority(GetCurrentThread(), priority) != 0; }
int get_thread_priority() { return GetThreadPriority(GetCurrentThread()); }
bool set_thread_priority_boost(bool disable) { return SetThreadPriorityBoost(GetCurrentThread(), disable ? TRUE : FALSE) != 0; }
uint64_t set_thread_affinity(uint64_t mask) {
    const DWORD_PTR old = SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(mask));
    return uint64_t(old);
}
uint64_t process_affinity_mask() {
    DWORD_PTR proc = 0, sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys)) return 1;
    return uint64_t(proc);
}
bool set_thread_ideal_processor(int cpu) {
    PROCESSOR_NUMBER pn{};
    pn.Number = BYTE(cpu);
    return SetThreadIdealProcessorEx(GetCurrentThread(), &pn, nullptr) != 0;
}

bool set_priority_class(uint32_t cls) { return SetPriorityClass(GetCurrentProcess(), cls) != 0; }
uint32_t get_priority_class() {
    const DWORD c = GetPriorityClass(GetCurrentProcess());
    return c ? c : kPriorityClassNormal;
}

bool set_thread_priority_handle(void* handle, int priority) {
    return handle && SetThreadPriority(HANDLE(handle), priority) != 0;
}
int get_thread_priority_handle(void* handle) {
    return handle ? GetThreadPriority(HANDLE(handle)) : kPriorityNormal;
}
bool set_thread_priority_boost_handle(void* handle, bool disable) {
    return handle && SetThreadPriorityBoost(HANDLE(handle), disable ? TRUE : FALSE) != 0;
}
uint64_t set_thread_affinity_handle(void* handle, uint64_t mask) {
    return uint64_t(SetThreadAffinityMask(HANDLE(handle), DWORD_PTR(mask)));
}
bool set_thread_ideal_processor_handle(void* handle, int cpu) {
    if (!handle) return false;
    PROCESSOR_NUMBER pn{};
    pn.Number = BYTE(cpu);
    return SetThreadIdealProcessorEx(HANDLE(handle), &pn, nullptr) != 0;
}
int get_thread_ideal_processor(void* handle) {
    if (!handle) return -1;
    PROCESSOR_NUMBER pn{};
    if (!GetThreadIdealProcessorEx(HANDLE(handle), &pn)) return -1;
    return pn.Group == 0 ? int(pn.Number) : -1;
}
uint64_t thread_affinity_of(void* handle) {
    if (!handle) return 0;
    // The affinity a thread was last given (Windows has no getter): the process mask while none was set.
    return process_affinity_mask();
}

// ---- multimedia class scheduling, EcoQoS, names, stack guarantee ----------------------------------------------------

void* mm_thread_boost(const char* task_name) {
    // "Pro Audio": the multimedia class scheduling service raises the priority and the timer resolution.
    const std::wstring w = task_name ? widen(task_name) : std::wstring(L"Pro Audio");
    DWORD task = 0;
    HANDLE h = AvSetMmThreadCharacteristicsW(w.c_str(), &task);
    if (!h) {
        // Without MMCSS: the best priority the process may grant itself.
        return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) ? reinterpret_cast<void*>(intptr_t(-1)) : nullptr;
    }
    AvSetMmThreadPriority(h, AVRT_PRIORITY_HIGH);
    timeBeginPeriod(1);
    return h;
}

bool mm_thread_revert(void* token) {
    if (!token) return false;
    if (token == reinterpret_cast<void*>(intptr_t(-1))) return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL) != 0;
    const BOOL ok = AvRevertMmThreadCharacteristics(HANDLE(token));
    timeEndPeriod(1);
    return ok != 0;
}

bool set_thread_power_throttling(bool on) {
    THREAD_POWER_THROTTLING_STATE st{};
    st.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    st.StateMask = on ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0;
    return SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &st, sizeof st) != 0;
}

bool set_thread_power_throttling_handle(void* handle, bool on) {
    if (!handle) return false;
    THREAD_POWER_THROTTLING_STATE st{};
    st.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    st.StateMask = on ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0;
    return SetThreadInformation(HANDLE(handle), ThreadPowerThrottling, &st, sizeof st) != 0;
}

void set_thread_name(const char* name) {
    if (name && *name) SetThreadDescription(GetCurrentThread(), widen(name).c_str());
}

bool set_thread_stack_guarantee(uint32_t bytes) {
    ULONG guarantee = bytes;
    return SetThreadStackGuarantee(&guarantee) != 0;
}

// ---- CPU time -------------------------------------------------------------------------------------------------------

bool thread_cpu_times_handle_100ns(void* handle, int64_t* user, int64_t* kernel) {
    FILETIME created{}, exited{}, k{}, u{};
    if (!GetThreadTimes(HANDLE(handle), &created, &exited, &k, &u)) return false;
    if (user) *user = int64_t((uint64_t(u.dwHighDateTime) << 32) | u.dwLowDateTime);
    if (kernel) *kernel = int64_t((uint64_t(k.dwHighDateTime) << 32) | k.dwLowDateTime);
    return true;
}

uint64_t thread_cycle_time() {
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? uint64_t(cycles) : 0;
}

bool thread_cycle_time_handle(void* handle, uint64_t* cycles) {
    if (cycles) *cycles = 0;
    ULONG64 c = 0;
    if (!handle || !QueryThreadCycleTime(HANDLE(handle), &c)) return false;
    if (cycles) *cycles = uint64_t(c);
    return true;
}

// ---- suspension and registers ---------------------------------------------------------------------------------------

static void context_from(const CONTEXT& c, ThreadContext* out) {
    out->rip = c.Rip;
    out->rsp = c.Rsp;
    out->rbp = c.Rbp;
    out->rax = c.Rax;
    out->rbx = c.Rbx;
    out->rcx = c.Rcx;
    out->rdx = c.Rdx;
    out->rsi = c.Rsi;
    out->rdi = c.Rdi;
    out->r8 = c.R8;
    out->r9 = c.R9;
    out->r10 = c.R10;
    out->r11 = c.R11;
    out->r12 = c.R12;
    out->r13 = c.R13;
    out->r14 = c.R14;
    out->r15 = c.R15;
    out->arm64 = false;
}

bool thread_suspend(void* handle) { return handle && SuspendThread(HANDLE(handle)) != DWORD(-1); }
bool thread_resume(void* handle) { return handle && ResumeThread(HANDLE(handle)) != DWORD(-1); }

bool thread_get_context(void* handle, ThreadContext* out) {
    if (!out || !handle) return false;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(HANDLE(handle), &c)) return false;
    context_from(c, out);
    return true;
}

bool thread_set_context(void* handle, const ThreadContext* in) {
    if (!in || !handle) return false;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    c.Rip = in->rip;
    c.Rsp = in->rsp;
    c.Rbp = in->rbp;
    c.Rax = in->rax;
    c.Rbx = in->rbx;
    c.Rcx = in->rcx;
    c.Rdx = in->rdx;
    c.Rsi = in->rsi;
    c.Rdi = in->rdi;
    c.R8 = in->r8;
    c.R9 = in->r9;
    c.R10 = in->r10;
    c.R11 = in->r11;
    c.R12 = in->r12;
    c.R13 = in->r13;
    c.R14 = in->r14;
    c.R15 = in->r15;
    return SetThreadContext(HANDLE(handle), &c) != 0;
}

// ---- scheduler state (the starvation guard) -----------------------------------------------------------------------

namespace win_detail {

// The parts of the NtQuerySystemInformation(SystemProcessInformation) records that are used (stable since
// Windows Vista, x64 layout).
struct NtThreadRec {
    LARGE_INTEGER kernel_time, user_time, create_time;
    ULONG wait_time;
    PVOID start_address;
    PVOID unique_process, unique_thread;
    LONG priority, base_priority;
    ULONG context_switches, thread_state, wait_reason;
};
static_assert(sizeof(NtThreadRec) == 0x50, "SYSTEM_THREAD_INFORMATION");
struct NtProcRec {
    ULONG next_entry_offset, number_of_threads;
    uint8_t body[0x100 - 8];
};
static_assert(sizeof(NtProcRec) == 0x100, "SYSTEM_PROCESS_INFORMATION");

bool nt_thread_info(uint32_t tid, NtThreadInfo* out) {
    using NtQuery = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static NtQuery nt_query = reinterpret_cast<NtQuery>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation"));
    if (!nt_query) return false;
    std::vector<uint8_t> buf(1 << 20);
    for (int attempt = 0; attempt < 4; ++attempt) {
        ULONG need = 0;
        const LONG st = nt_query(5 /* SystemProcessInformation */, buf.data(), ULONG(buf.size()), &need);
        if (st < 0) {
            if (need > buf.size()) buf.resize(need + (need >> 3));
            continue;
        }
        const uint32_t pid = GetCurrentProcessId();
        for (size_t off = 0;;) {
            const NtProcRec* p = reinterpret_cast<const NtProcRec*>(buf.data() + off);
            const uint64_t rec_pid = *reinterpret_cast<const uint64_t*>(buf.data() + off + 0x50);
            if (rec_pid == pid) {
                const NtThreadRec* threads = reinterpret_cast<const NtThreadRec*>(buf.data() + off + sizeof(NtProcRec));
                for (ULONG i = 0; i < p->number_of_threads; ++i) {
                    if (uint32_t(reinterpret_cast<uintptr_t>(threads[i].unique_thread)) != tid) continue;
                    out->context_switches = threads[i].context_switches;
                    out->state = threads[i].thread_state;
                    return true;
                }
                return false;   // the thread is gone
            }
            if (!p->next_entry_offset) break;
            off += p->next_entry_offset;
        }
        return false;
    }
    return false;
}

}  // namespace win_detail

bool thread_is_ready(void* handle, uint64_t* context_switches) {
    if (context_switches) *context_switches = 0;
    if (!handle) return false;
    const DWORD tid = GetThreadId(HANDLE(handle));
    if (!tid) return false;
    win_detail::NtThreadInfo info;
    if (!win_detail::nt_thread_info(tid, &info)) return false;
    if (context_switches) *context_switches = info.context_switches;
    return info.state == 1 /* Ready */ || info.state == 3 /* Standby */;
}

// ---- fibers ---------------------------------------------------------------------------------------------------------

void* fiber_from_thread(void* param) { return ConvertThreadToFiber(param); }
void* fiber_create(size_t stack_bytes, void (*fn)(void*), void* param) { return CreateFiber(stack_bytes, fn, param); }
void fiber_switch(void* fiber) {
    if (fiber) SwitchToFiber(fiber);
}
void fiber_delete(void* fiber) {
    if (fiber) DeleteFiber(fiber);
}
void* fiber_current() { return GetCurrentFiber(); }
bool is_fiber() { return IsThreadAFiber() != 0; }

}  // namespace nxrt::os
