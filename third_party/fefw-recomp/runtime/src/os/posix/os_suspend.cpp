// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: thread suspension (SuspendThread / GetThreadContext / SetThreadContext).
//
// A thread is suspended by a signal it handles itself: SIGUSR1 (blocked on every thread the runtime made) is
// sent with pthread_kill; its handler runs on the thread's alternate stack, copies the interrupted registers
// into the thread's record and parks the thread in sigwait() until thread_resume sends SIGUSR2. When the
// handler returns, the interrupted instruction continues. A thread inside the fault dispatcher is never
// suspended: it may hold locks the suspending thread needs, and its registers are not a clean sample anyway.
#include "os_posix.h"

#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace nxrt::os {
namespace posix_detail {

// The registers of the interrupted context.
void context_from_ucontext(const ucontext_t* uc, ThreadContext* out) {
#if defined(__x86_64__)
    const mcontext_t& m = uc->uc_mcontext;
    out->arm64 = false;
    out->rip = uint64_t(m.gregs[REG_RIP]);
    out->rsp = uint64_t(m.gregs[REG_RSP]);
    out->rbp = uint64_t(m.gregs[REG_RBP]);
    out->rax = uint64_t(m.gregs[REG_RAX]);
    out->rbx = uint64_t(m.gregs[REG_RBX]);
    out->rcx = uint64_t(m.gregs[REG_RCX]);
    out->rdx = uint64_t(m.gregs[REG_RDX]);
    out->rsi = uint64_t(m.gregs[REG_RSI]);
    out->rdi = uint64_t(m.gregs[REG_RDI]);
    out->r8 = uint64_t(m.gregs[REG_R8]);
    out->r9 = uint64_t(m.gregs[REG_R9]);
    out->r10 = uint64_t(m.gregs[REG_R10]);
    out->r11 = uint64_t(m.gregs[REG_R11]);
    out->r12 = uint64_t(m.gregs[REG_R12]);
    out->r13 = uint64_t(m.gregs[REG_R13]);
    out->r14 = uint64_t(m.gregs[REG_R14]);
    out->r15 = uint64_t(m.gregs[REG_R15]);
#elif defined(__aarch64__)
    const mcontext_t& m = uc->uc_mcontext;
    out->arm64 = true;
    for (int i = 0; i < 31; ++i) out->x[i] = uint64_t(m.regs[i]);
    out->sp = uint64_t(m.sp);
    out->pc = uint64_t(m.pc);
    out->rip = out->pc;
    out->rsp = out->sp;
#endif
}

static void ucontext_from_context(const ThreadContext* in, ucontext_t* uc) {
#if defined(__x86_64__)
    mcontext_t& m = uc->uc_mcontext;
    if (!in->arm64) {
        m.gregs[REG_RIP] = greg_t(in->rip);
        m.gregs[REG_RSP] = greg_t(in->rsp);
        m.gregs[REG_RBP] = greg_t(in->rbp);
        m.gregs[REG_RAX] = greg_t(in->rax);
        m.gregs[REG_RBX] = greg_t(in->rbx);
        m.gregs[REG_RCX] = greg_t(in->rcx);
        m.gregs[REG_RDX] = greg_t(in->rdx);
        m.gregs[REG_RSI] = greg_t(in->rsi);
        m.gregs[REG_RDI] = greg_t(in->rdi);
        m.gregs[REG_R8] = greg_t(in->r8);
        m.gregs[REG_R9] = greg_t(in->r9);
        m.gregs[REG_R10] = greg_t(in->r10);
        m.gregs[REG_R11] = greg_t(in->r11);
        m.gregs[REG_R12] = greg_t(in->r12);
        m.gregs[REG_R13] = greg_t(in->r13);
        m.gregs[REG_R14] = greg_t(in->r14);
        m.gregs[REG_R15] = greg_t(in->r15);
    }
#elif defined(__aarch64__)
    mcontext_t& m = uc->uc_mcontext;
    if (in->arm64) {
        for (int i = 0; i < 31; ++i) m.regs[i] = in->x[i];
        m.sp = in->sp;
        m.pc = in->pc;
    }
#endif
}

// The suspend signal handler, on the target thread's alternate stack. It copies the interrupted registers into
// the thread's record, says "parked", and blocks until thread_resume sends the resume signal (which it takes
// with sigwait, so the thread continues afterwards as if nothing had happened).
void suspend_handler(int sig, siginfo_t* info, void* uctx) {
    (void)sig;
    (void)info;
    ThreadRec* r = t_thread_rec;   // the signal handler must not allocate: the record this thread already has
    if (!r || !r->started.load(std::memory_order_acquire)) {
        // A thread the runtime did not start as a guest thread: it cannot be suspended. Say so and go on.
        if (r) r->suspend_failed.store(true, std::memory_order_release);
        return;
    }
    if (r->in_fault.load(std::memory_order_acquire)) {
        // The thread is running a fault handler: it may hold the allocator or a handler lock.
        r->suspend_failed.store(true, std::memory_order_release);
        return;
    }
    // The suspension count is the truth. While this handler runs, the kernel blocks SIGUSR1, so a suspend
    // signal that arrives meanwhile (a nested suspend) stays pending and is delivered only when this handler
    // returns. By then the resuming thread may have brought the count back to 0: such a stale signal must not
    // park the thread again. Likewise a signal that arrives while the count is already 0 parks nothing.
    if (r->suspend_depth.load(std::memory_order_acquire) <= 0) return;
    // The interrupted registers.
    std::memcpy(&r->context, uctx, sizeof(ucontext_t));
    // Block the resume signal before saying "parked": a SIGUSR2 that arrives from now on stays pending and is
    // taken by sigwait below, whatever the timing (it must not be delivered as a plain signal).
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, kSigResume);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    r->parked.store(true, std::memory_order_release);
    // Park until SIGUSR2. sigwait consumes it, so the thread continues afterwards as if nothing happened.
    sigset_t wait_set;
    sigemptyset(&wait_set);
    sigaddset(&wait_set, kSigResume);
    int got = 0;
    for (;;) {
        const int rc = sigwait(&wait_set, &got);
        if (rc == 0 && got == kSigResume) break;
        if (rc == EINTR) continue;
        // Anything else (a wait that cannot be done): stop parking rather than hang the thread.
        break;
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    r->parked.store(false, std::memory_order_release);
    r->resume_ack.store(true, std::memory_order_release);   // "the thread has left the handler"
}

// Waits (bounded) for `flag` to become set; false on timeout.
static bool wait_flag(std::atomic<bool>* flag, const std::atomic<bool>* fail, int spins) {
    for (int i = 0; i < spins; ++i) {
        if (flag->load(std::memory_order_acquire)) return true;
        if (fail && fail->load(std::memory_order_acquire)) return false;
        cpu_relax();
    }
    return flag->load(std::memory_order_acquire);
}

bool thread_suspend_rec(ThreadRec* r) {
    if (!r || r->done.load(std::memory_order_acquire)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    if (r->in_fault.load(std::memory_order_acquire)) {
        // The thread is running a fault handler: it may hold the allocator or a handler lock.
        set_last_error(kErrorNotSupported);
        return false;
    }
    r->suspend_failed.store(false, std::memory_order_release);
    r->resume_ack.store(false, std::memory_order_release);
    // One more suspension: the handler parks the thread (or, for a nested one, only counts it).
    r->suspend_depth.fetch_add(1, std::memory_order_acq_rel);
    const int rc = pthread_kill(r->pthread, kSigSuspend);
    if (rc != 0) {
        r->suspend_depth.fetch_sub(1, std::memory_order_acq_rel);
        set_error_from_errno(rc);
        return false;
    }
    // Wait (bounded) until the thread is parked: the caller reads its registers right after this. (A thread
    // that is parked already stays parked: the nested signal only counted it.)
    if (!wait_flag(&r->parked, &r->suspend_failed, 100000000)) {
        if (r->suspend_failed.load(std::memory_order_acquire)) {
            r->suspend_depth.fetch_sub(1, std::memory_order_acq_rel);
            set_last_error(kErrorNotSupported);
            return false;
        }
        r->suspend_depth.fetch_sub(1, std::memory_order_acq_rel);
        set_last_error(kErrorNotEnoughMemory);   // it did not stop in time
        return false;
    }
    return true;
}

bool thread_resume_rec(ThreadRec* r) {
    if (!r) return false;
    // Only the last resume releases the park: an inner resume just lowers the count (the thread stays
    // suspended until every suspend has been answered).
    if (r->suspend_depth.load(std::memory_order_acquire) <= 0) return false;
    if (r->suspend_depth.fetch_sub(1, std::memory_order_acq_rel) != 1) return true;
    // The resume signal is only meaningful to a parked thread: it is taken by sigwait in the handler.
    if (pthread_kill(r->pthread, kSigResume) != 0) {
        set_error_from_errno(errno);
        return false;
    }
    // Do not return until the thread has left the handler, so the next suspend cannot race this resume.
    const bool left = wait_flag(&r->resume_ack, &r->done, 100000000);
    return left || r->done.load(std::memory_order_acquire);
}

}  // namespace posix_detail

bool thread_suspend(void* handle) {
    if (!handle || !posix_detail::is_thread_handle(handle)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    // The suspend signal must have its handler before it is sent (install_fault_signals also installs it when
    // a fault handler is registered, but a suspension may be the first thing that ever needs it).
    posix_detail::install_fault_signals();
    return posix_detail::thread_suspend_rec(static_cast<posix_detail::ThreadHandle*>(handle)->rec);
}

bool thread_resume(void* handle) {
    if (!handle || !posix_detail::is_thread_handle(handle)) return false;
    return posix_detail::thread_resume_rec(static_cast<posix_detail::ThreadHandle*>(handle)->rec);
}

bool thread_get_context(void* handle, ThreadContext* out) {
    if (!out) return false;
    if (!handle || !posix_detail::is_thread_handle(handle)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    posix_detail::ThreadRec* r = static_cast<posix_detail::ThreadHandle*>(handle)->rec;
    if (r == posix_detail::thread_rec()) {
        // The caller's own registers: a clean sample is not possible from inside; report what the last
        // suspension captured, else only the stack pointer.
#if defined(__x86_64__)
        if (r->context.uc_mcontext.gregs[0] || r->context.uc_mcontext.gregs[REG_RIP]) {
#elif defined(__aarch64__)
        if (r->context.uc_mcontext.pc) {
#else
        if (false) {
#endif
            posix_detail::context_from_ucontext(&r->context, out);
            return true;
        }
        return false;
    }
    // Wait (bounded) for the thread to be parked.
    for (int i = 0; i < 2000000 && !r->parked.load(std::memory_order_acquire); ++i) cpu_relax();
    if (!r->parked.load(std::memory_order_acquire)) return false;
    posix_detail::context_from_ucontext(&r->context, out);
    return true;
}

bool thread_set_context(void* handle, const ThreadContext* in) {
    if (!in) return false;
    if (!handle || !posix_detail::is_thread_handle(handle)) return false;
    posix_detail::ThreadRec* r = static_cast<posix_detail::ThreadHandle*>(handle)->rec;
    if (!r->parked.load(std::memory_order_acquire)) return false;
    posix_detail::ucontext_from_context(in, &r->context);
    return true;
}

}  // namespace nxrt::os
