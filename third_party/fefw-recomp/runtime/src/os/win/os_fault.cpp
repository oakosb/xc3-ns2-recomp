// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: fault handlers (AddVectoredExceptionHandler), the crash handler (SetUnhandledExceptionFilter),
// raise_fault (RaiseException), guarded_run (__try / __except) and fault_context.
#include "os_win.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace nxrt::os {
namespace win_detail {

thread_local ThreadContext t_fault_context;
thread_local bool t_fault_context_valid = false;

std::mutex g_fault_mu;
static std::vector<PVOID> g_veh_tokens;          // the AddVectoredExceptionHandler tokens, in call order
static std::vector<FaultHandler> g_handlers;      // the handlers, in call order
static std::atomic<CrashHandler> g_crash_handler{nullptr};
// The exception pointers of the fault being reported, valid only for the duration of the crash handler call.
static std::atomic<PEXCEPTION_POINTERS> g_last_ep{nullptr};

// The fault in Win32 terms.
static void fault_info_from_record(const EXCEPTION_RECORD* rec, FaultInfo* out) {
    out->code = rec ? rec->ExceptionCode : kFaultAccessViolation;
    out->address = 0;
    out->write = false;
    out->execute = false;
    if (rec && rec->NumberParameters >= 2 && (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR)) {
        const ULONG_PTR kind = rec->ExceptionInformation[0];
        out->write = kind == 1;
        out->execute = kind == 8;
        out->address = uint64_t(rec->ExceptionInformation[1]);
    }
}

static void context_from_win(const CONTEXT* c, ThreadContext* out) {
    if (!c) return;
    out->rip = c->Rip;
    out->rsp = c->Rsp;
    out->rbp = c->Rbp;
    out->rax = c->Rax;
    out->rbx = c->Rbx;
    out->rcx = c->Rcx;
    out->rdx = c->Rdx;
    out->rsi = c->Rsi;
    out->rdi = c->Rdi;
    out->r8 = c->R8;
    out->r9 = c->R9;
    out->r10 = c->R10;
    out->r11 = c->R11;
    out->r12 = c->R12;
    out->r13 = c->R13;
    out->r14 = c->R14;
    out->r15 = c->R15;
    out->arm64 = false;
}

// The vectored dispatcher: every registered handler, in order, on the faulting thread.
LONG CALLBACK vectored_dispatcher(PEXCEPTION_POINTERS ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    FaultInfo fi;
    fault_info_from_record(ep->ExceptionRecord, &fi);
    fi.pc = ep->ContextRecord ? ep->ContextRecord->Rip : 0;
    context_from_win(ep->ContextRecord, &t_fault_context);
    t_fault_context_valid = true;
    // A handler that returns Continue ends the walk: the instruction is resumed. The list may change while we
    // run: copy it first and hold no lock while a handler runs (it may allocate, take locks, commit memory).
    std::vector<FaultHandler> list;
    {
        std::lock_guard<std::mutex> lk(g_fault_mu);
        list = g_handlers;
    }
    LONG result = EXCEPTION_CONTINUE_SEARCH;
    for (FaultHandler h : list) {
        if (h(fi) == FaultResult::Continue) {
            result = EXCEPTION_CONTINUE_EXECUTION;
            break;
        }
    }
    t_fault_context_valid = false;
    return result;
}

// The unhandled-exception filter: no vectored handler dealt with the fault and the process would die.
LONG WINAPI unhandled_filter(PEXCEPTION_POINTERS ep) {
    CrashHandler ch = g_crash_handler.load(std::memory_order_acquire);
    if (!ch) return EXCEPTION_CONTINUE_SEARCH;
    FaultInfo fi;
    fault_info_from_record(ep ? ep->ExceptionRecord : nullptr, &fi);
    fi.pc = ep && ep->ContextRecord ? ep->ContextRecord->Rip : 0;
    context_from_win(ep ? ep->ContextRecord : nullptr, &t_fault_context);
    t_fault_context_valid = true;
    // Hand the exception pointers to the crash handler so it can write a minidump carrying the real exception record
    // and context. Windows Error Reporting does not produce one in this environment (LocalDumps is configured,
    // WerSvc runs, and even a deliberate null write in a test program leaves no dump), so the report path makes its
    // own. Read back with crash_last_exception_pointers().
    g_last_ep.store(ep, std::memory_order_relaxed);
    const bool quiet = ch(fi);
    g_last_ep.store(nullptr, std::memory_order_relaxed);
    t_fault_context_valid = false;
    if (quiet) TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace win_detail

using namespace win_detail;

void* fault_handler_add(FaultHandler handler, bool first) {
    if (!handler) return nullptr;
    // AddVectoredExceptionHandler(first): `first` puts it before the handlers registered earlier.
    PVOID token = AddVectoredExceptionHandler(first ? 1 : 0, vectored_dispatcher);
    if (!token) return nullptr;
    std::lock_guard<std::mutex> lk(g_fault_mu);
    if (first) g_handlers.insert(g_handlers.begin(), handler);
    else g_handlers.push_back(handler);
    g_veh_tokens.push_back(token);
    return token;
}

bool fault_handler_remove(void* token) {
    if (!token) return false;
    {
        std::lock_guard<std::mutex> lk(g_fault_mu);
        for (size_t i = 0; i < g_veh_tokens.size(); ++i)
            if (g_veh_tokens[i] == token) {
                g_veh_tokens.erase(g_veh_tokens.begin() + i);
                if (i < g_handlers.size()) g_handlers.erase(g_handlers.begin() + i);
                break;
            }
    }
    return RemoveVectoredExceptionHandler(token) != 0;
}

CrashHandler set_crash_handler(CrashHandler handler) {
    const CrashHandler prev = g_crash_handler.exchange(handler, std::memory_order_acq_rel);
    // The filter itself is installed once: it reads the current handler.
    static std::once_flag once;
    std::call_once(once, [] { SetUnhandledExceptionFilter(unhandled_filter); });
    return prev;
}

CrashHandler crash_handler_current() { return g_crash_handler.load(std::memory_order_acquire); }

const ThreadContext* fault_context() { return t_fault_context_valid ? &t_fault_context : nullptr; }

[[noreturn]] void raise_fault(uint32_t code) {
    RaiseException(code, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    TerminateProcess(GetCurrentProcess(), code);   // a filter that swallowed it
    for (;;) Sleep(INFINITE);
}

void raise_fault_contained(uint32_t code) {
    // A continuable raise: the vectored handlers see it, and an innermost __except (guarded_run) catches it.
    RaiseException(code, 0, 0, nullptr);
}

// ---- guarded execution ---------------------------------------------------------------------------------------------

// The body runs in its own frame: a function with no C++ objects to unwind, so __try is allowed.
bool guarded_body(bool (*fn)(void*), void* arg) {
    __try {
        return fn(arg);
    } __except (GetExceptionCode() == kFaultAccessViolation || GetExceptionCode() == kFaultIllegalInstruction
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool guarded_run(bool (*fn)(void*), void* arg) {
    __try {
        return guarded_body(fn, arg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // A continuable raise (raise_fault_contained) that no inner frame caught: contained like a fault.
        return false;
    }
}

}  // namespace nxrt::os

namespace nxrt {
// The exception pointers of the fault currently being reported, or nullptr. Valid only inside the crash handler: it
// is what MiniDumpWriteDump needs to record the faulting thread's context.
void* crash_last_exception_pointers() { return os::win_detail::g_last_ep.load(std::memory_order_relaxed); }
}  // namespace nxrt
