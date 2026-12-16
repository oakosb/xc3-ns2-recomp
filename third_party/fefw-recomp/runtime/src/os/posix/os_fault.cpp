// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: fault handlers (AddVectoredExceptionHandler), the crash handler (SetUnhandledExceptionFilter),
// raise_fault (RaiseException) and guarded_run (__try / __except).
//
// The synchronous faults SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGTRAP are taken with SA_SIGINFO | SA_ONSTACK on
// every thread (each thread has an alternate stack: the main thread at the first registration, the threads of
// Thread::start in their trampoline). The dispatcher, on the faulting thread and on the alternate stack:
//   1. builds the FaultInfo from the ucontext and fills fault_context();
//   2. a store to a write-watch page is recorded and the store resumes;
//   3. the registered handlers run in order (those added with `first` before the others, newest first within
//      each group); a handler that returns Continue resumes the faulting instruction;
//   4. when the thread is inside a guarded_run and no handler dealt with the fault, the guard's siglongjmp
//      unwinds the body (the fault is contained);
//   5. else the crash handler runs; it may end the process quietly, or the fault is re-raised with the default
//      disposition so the process dies as it would have.
// A fault inside a handler (the handler itself crashed) goes straight to step 5 without recursion.
#include "os_posix.h"
#include "nxrt/log.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>

#if defined(__ANDROID__) && defined(__aarch64__)
#include <asm/sigcontext.h>   // _aarch64_ctx / ESR_MAGIC / esr_context in uc_mcontext.__reserved
#endif

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <set>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace nxrt::os {
namespace posix_detail {

thread_local ThreadContext t_fault_context;
thread_local bool t_fault_context_valid = false;
std::mutex g_fault_mu;
HandlerList g_handlers;
std::set<HandlerNode*> g_live_tokens;

thread_local uint32_t t_raised_code = 0;          // raise_fault_contained: the code the handlers report
thread_local bool t_in_crash_handler = false;    // the crash handler runs: a fault now ends the process at once

thread_local FaultState t_fault_state;
FaultState& fault_state() { return t_fault_state; }

static std::atomic<CrashHandler> g_crash{nullptr};

void fault_handler(int sig, siginfo_t* info, void* uctx);
void resume_noop(int);
void run_crash_path(const FaultInfo& fi, bool reraise);
void context_from_ucontext(const ucontext_t* uc, ThreadContext* out);   // os_suspend.cpp
bool guarded_take_jump(void** jmp_out);
constexpr int kCrashExitCode = 3;

// The fault signals and the suspend signals, installed once for the process.
// Android app threads start with SIGUSR1 blocked (the runtime's suspend signal), and a blocked signal is never delivered.
// The handlers are process-wide, the mask is per thread, so every runtime thread calls this after it starts.
void ensure_suspend_signals_unblocked() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, kSigSuspend);
    sigaddset(&set, kSigResume);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
}

void install_fault_signals() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = fault_handler;
        // SA_NODEFER: a fault inside a handler re-enters the dispatcher, which ends the process at once
        // (without it the blocked signal would kill the process with the default action before that).
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) sigaction(sig, &sa, nullptr);
        // The suspend protocol's signals (os_suspend.cpp): SIGUSR1 is blocked on every runtime thread and taken
        // by its handler when sent; SIGUSR2 has a handler so a stray one never kills the process.
        struct sigaction ss;
        std::memset(&ss, 0, sizeof ss);
        ss.sa_sigaction = suspend_handler;
        // SA_RESTART: an interrupted system call (a wait, a poll) continues after the suspension ends.
        ss.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&ss.sa_mask);
        sigaction(kSigSuspend, &ss, nullptr);
        ss.sa_handler = resume_noop;
        ss.sa_flags = SA_RESTART;
        sigaction(kSigResume, &ss, nullptr);
    });
    ensure_suspend_signals_unblocked();
}

void fault_info_from_ucontext(int sig, siginfo_t* info, void* uctx, FaultInfo* out) {
    const ucontext_t* uc = static_cast<const ucontext_t*>(uctx);
    out->address = info && info->si_addr ? uint64_t(info->si_addr) : 0;
    out->write = false;
    out->execute = false;
#if defined(__x86_64__)
    out->pc = uint64_t(uc->uc_mcontext.gregs[REG_RIP]);
    if (sig == SIGSEGV || sig == SIGBUS) {
        const unsigned long err = static_cast<unsigned long>(uc->uc_mcontext.gregs[REG_ERR]);
        out->write = (err & 2) != 0;
        out->execute = (err & 16) != 0;
    }
#elif defined(__aarch64__)
    out->pc = uint64_t(uc->uc_mcontext.pc);
    if (sig == SIGSEGV || sig == SIGBUS) {
#if defined(__ANDROID__)
        // Bionic's sigcontext carries the kernel's ESR record in __reserved (record chain: FPSIMD -> ESR -> SVE).
        // Data abort: EC 0x24/0x25, WnR = bit 6; instruction abort: EC 0x20/0x21.
        const uint8_t* base = uc->uc_mcontext.__reserved;
        const size_t end = sizeof(uc->uc_mcontext.__reserved);
        for (size_t off = 0; off + sizeof(_aarch64_ctx) <= end;) {
            const auto* h = reinterpret_cast<const _aarch64_ctx*>(base + off);
            if (h->magic == 0 || h->size < sizeof(_aarch64_ctx) || h->size > end - off) break;
            if (h->magic == ESR_MAGIC && h->size >= sizeof(esr_context)) {
                const uint64_t esr = reinterpret_cast<const esr_context*>(h)->esr;
                const unsigned ec = unsigned((esr >> 26) & 0x3f);
                out->write = ((esr >> 6) & 1) != 0;
                out->execute = (ec == 0x20 || ec == 0x21);
                break;
            }
            off += h->size;
        }
#else
        (void)0;   // glibc's aarch64 mcontext has no ESR record; write/execute stay unknown
#endif
    }
#endif
    switch (sig) {
        case SIGSEGV:
        case SIGBUS: out->code = kFaultAccessViolation; break;
        case SIGILL: out->code = kFaultIllegalInstruction; break;
        case SIGFPE: out->code = kFaultDivideByZero; break;
        case SIGTRAP: out->code = kFaultBreakpoint; break;
        default: out->code = kFaultAccessViolation; break;
    }
    // A stack overflow is an access violation on the guard page at the end of the stack: the faulting access
    // (a push, or a load / store of a frame that was just allocated) is within one large frame of the stack
    // pointer, on either side of it (the pointer may already point past the end). The comparison is against
    // the STACK POINTER, never the instruction pointer: code and data live terabytes away from the stack, so
    // a fault on a heap page never falls in this window and stays an access violation.
    if ((sig == SIGSEGV || sig == SIGBUS) && out->address) {
        uint64_t sp = 0;
#if defined(__x86_64__)
        sp = uint64_t(uc->uc_mcontext.gregs[REG_RSP]);
#elif defined(__aarch64__)
        sp = uint64_t(uc->uc_mcontext.sp);
#endif
        const uint64_t dist = out->address > sp ? out->address - sp : sp - out->address;
        if (sp && dist <= 1024 * 1024) out->code = kFaultStackOverflow;
    }
    // The registers, for fault_context().
    ThreadContext ctx;
    context_from_ucontext(uc, &ctx);
    t_fault_context = ctx;
    t_fault_context_valid = true;
}

// Whether the calling thread has a guarded_run region, and the jump buffer to unwind to (the innermost one).
bool guarded_take_jump(void** jmp_out) {
    ThreadRec* r = t_thread_rec;   // no allocation here: the record guarded_run registered on this thread
    if (!r || r->guard_top <= 0) return false;
    if (jmp_out) *jmp_out = r->guards[r->guard_top - 1];
    return true;
}

// The dispatcher. `from_signal` is false for raise_fault (no faulting instruction to resume).
static bool dispatch(const FaultInfo& fi, bool can_continue) {
    FaultState& fs = fault_state();
    if (fs.in_handler.exchange(true, std::memory_order_acq_rel)) {
        // A fault inside a handler: the handler itself crashed. Nothing more may run on this stack.
        return false;
    }
    ThreadRec* r = t_thread_rec;   // set for Thread::start threads and for any thread that called thread_rec()
    if (r) r->in_fault.store(true, std::memory_order_release);
    bool handled = false;
    // The handlers, in registration order. The list may change under us: copy it first.
    std::vector<FaultHandler> list;
    {
        std::lock_guard<std::mutex> lk(g_fault_mu);
        for (const HandlerNode* n : g_handlers.order) list.push_back(n->handler);
    }
    for (FaultHandler h : list) {
        if (h(fi) == FaultResult::Continue && can_continue) {
            handled = true;
            break;
        }
    }
    if (!handled) {
        // A guarded region: unwind the body instead of dying.
        void* jmp = nullptr;
        if (guarded_take_jump(&jmp)) {
            // `in_fault` stays set until the body has been left (guarded_run resets it after the longjmp).
            fs.in_handler.store(false, std::memory_order_release);
            t_fault_context_valid = false;
            t_raised_code = 0;                         // a pending raise leaves with the body: it must not stay behind
            siglongjmp(*static_cast<sigjmp_buf*>(jmp), 1);
        }
    }
    if (r) r->in_fault.store(false, std::memory_order_release);
    fs.in_handler.store(false, std::memory_order_release);
    t_fault_context_valid = false;
    return handled;
}

void resume_noop(int) {}

void fault_handler(int sig, siginfo_t* info, void* uctx) {
    FaultInfo fi;
    fault_info_from_ucontext(sig, info, uctx, &fi);
    // raise_fault_contained: a synchronous SIGTRAP carrying a code (address 0, pc 0). The code belongs to
    // this fault alone: it is taken here, so a later fault on the thread is never mislabelled by it.
    const uint32_t raised = t_raised_code;
    t_raised_code = 0;
    if (raised) {
        fi.code = raised;
        fi.address = 0;
        fi.pc = 0;
        fi.write = false;
        fi.execute = false;
    }
    if (t_in_crash_handler) {
        // The crash handler itself faulted (a full disk while writing the report, a broken stack): nothing
        // more can be trusted. End the process at once; no recursion.
        _exit(3);
    }
    FaultState& fs = fault_state();
    if (fs.in_handler.load(std::memory_order_acquire)) {
        // Recursion: a vectored handler crashed. Straight to the crash path, on the alternate stack we are on.
        run_crash_path(fi, false);
        return;
    }
    if (dispatch(fi, true)) {
        t_fault_context_valid = false;
        return;
    }
    // Nobody handled it: the crash path decides between ending quietly and dying by the default disposition.
    if (raised) {
        // A raise that nobody handled: the crash handler path (it ends the process, or this does).
        run_crash_path(fi, false);
    }
    run_crash_path(fi, true);
}

// The last-chance path. `reraise`: restore the default disposition and re-raise the signal so the process
// dies with the host's own exit status (and a core dump where that is enabled).
void run_crash_path(const FaultInfo& fi, bool reraise) {
    CrashHandler ch = g_crash.load(std::memory_order_acquire);
    FaultState& fs = fault_state();
    fs.in_handler.store(true, std::memory_order_release);
    if (ch) {
        // While it runs, a fault ends the process (see fault_handler). The handler may end the process itself
        // with terminate_process(code) — the code is the runtime's choice — or return true for the quiet exit.
        t_in_crash_handler = true;
        const bool quiet = ch(fi);
        t_in_crash_handler = false;
        if (quiet) _exit(kCrashExitCode);
    } else {
        static std::atomic<bool> said{false};
        if (!said.exchange(true, std::memory_order_acq_rel)) {
            // Android apps have no stderr: put the fault details in the log file (and logcat for warnings) too.
            NXLOG_E("crash", "unhandled fault 0x%08x at %p (pc %p, write=%d execute=%d)", fi.code, (void*)fi.address,
                    (void*)fi.pc, fi.write ? 1 : 0, fi.execute ? 1 : 0);
            nxrt::log_flush();   // keep the buffered Info lines of the crash in the log file
            std::fprintf(stderr, "nxrt: unhandled fault 0x%08x at %p (pc %p)\n", fi.code, (void*)fi.address, (void*)fi.pc);
            std::fflush(stderr);
        }
    }
    fs.in_handler.store(false, std::memory_order_release);
    if (!reraise) abort();
    // Let the process die as it would have: the default action for the fault.
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGTRAP, &sa, nullptr);
    int sig = SIGSEGV;
    if (fi.code == kFaultIllegalInstruction) sig = SIGILL;
    else if (fi.code == kFaultDivideByZero) sig = SIGFPE;
    else if (fi.code == kFaultBreakpoint) sig = SIGTRAP;
    // Unblock the fault signals first (the handler blocks its own signal on entry) and die by the default action.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    raise(sig);
    abort();
}

}  // namespace posix_detail

// ---- registration ---------------------------------------------------------------------------------------------------

void* fault_handler_add(FaultHandler handler, bool first) {
    using namespace posix_detail;
    if (!handler) return nullptr;
    posix_detail::install_fault_signals();
    thread_rec();                                      // makes sure this thread has an alternate stack
    auto* node = new posix_detail::HandlerNode{handler, first};
    std::lock_guard<std::mutex> lk(posix_detail::g_fault_mu);
    if (first) posix_detail::g_handlers.push_front(node);
    else posix_detail::g_handlers.push_back(node);
    posix_detail::g_live_tokens.insert(node);
    return node;
}

bool fault_handler_remove(void* token) {
    using namespace posix_detail;
    // Only a token that is registered now is touched: an unknown one (never given out, or removed earlier)
    // answers false. The token is the handler's list node.
    if (!token) return false;
    std::lock_guard<std::mutex> lk(g_fault_mu);
    auto* node = static_cast<HandlerNode*>(token);
    if (g_live_tokens.find(node) == g_live_tokens.end()) return false;
    g_live_tokens.erase(node);
    g_handlers.erase(node);
    delete node;
    return true;
}

CrashHandler set_crash_handler(CrashHandler handler) {
    using namespace posix_detail;
    install_fault_signals();
    return g_crash.exchange(handler, std::memory_order_acq_rel);
}

CrashHandler crash_handler_current() { return posix_detail::g_crash.load(std::memory_order_acquire); }

const ThreadContext* fault_context() {
    return posix_detail::t_fault_context_valid ? &posix_detail::t_fault_context : nullptr;
}

void raise_fault_contained(uint32_t code) {
    // A synchronous trap on this thread: the handlers see `code`, a guarded_run body is left (the longjmp
    // skips the rest of raise()), and outside a guard the crash handler path runs.
    posix_detail::install_fault_signals();
    posix_detail::t_raised_code = code;
    raise(SIGTRAP);
}

[[noreturn]] void raise_fault(uint32_t code) {
    // RaiseException for a host-side trap: the crash handler sees it like a fault; it ends the process
    // (true) or the process dies with a message.
    FaultInfo fi;
    fi.code = code;
    fi.address = 0;
    fi.pc = 0;
    ThreadContext* c = nullptr;
    (void)c;
    posix_detail::run_crash_path(fi, false);
    abort();
}

bool guarded_run(bool (*fn)(void*), void* arg) {
    using namespace posix_detail;
    // The guard works through the fault dispatcher: make sure it is installed (a guarded body may be the first
    // thing that ever faults) and that this thread has the alternate stack the dispatcher runs on.
    install_fault_signals();
    ThreadRec* r = thread_rec();
    if (r->guard_top >= int(sizeof(r->guards) / sizeof(r->guards[0]))) {
        // Too deep to guard: run unguarded rather than fail the operation.
        return fn(arg);
    }
    sigjmp_buf jb;
    // savemask = 1: the longjmp comes out of the SIGSEGV handler, where the kernel has SIGSEGV blocked in
    // this thread; restoring the mask unblocks it, so the next fault on the thread reaches the dispatcher.
    if (sigsetjmp(jb, 1) == 0) {
        r->guards[r->guard_top] = &jb;
        ++r->guard_top;
        bool ok = fn(arg);
        --r->guard_top;
        r->in_fault.store(false, std::memory_order_release);
        return ok;
    }
    // The longjmp landed here from the fault dispatcher: the body is left without unwinding it.
    --r->guard_top;
    r->in_fault.store(false, std::memory_order_release);
    return false;
}

}  // namespace nxrt::os
