// SPDX-License-Identifier: GPL-3.0-or-later
// POSIX backend: fibers. Cooperatively scheduled contexts on one thread, each with its own stack.
//
// Linux uses ucontext. Bionic has ucontext_t (for signal contexts) but no getcontext/makecontext/swapcontext, so on
// Android arm64 a small AAPCS64 context switch saves/restores the callee-saved integer and FP registers and swaps SP;
// a new fiber starts on a hand-built 160-byte frame whose x19 holds the Fiber* and whose x30 is the entry trampoline.
#include "os_posix.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace nxrt::os {
namespace posix_detail {

#if defined(__ANDROID__) && defined(__aarch64__)
extern "C" void nxrt_fiber_switch_asm(uint64_t* from_sp, uint64_t to_sp);
extern "C" [[noreturn]] void nxrt_fiber_entry_c(void* fiber);
extern "C" [[noreturn]] void nxrt_fiber_entry_trampoline();

// Frame layout at the saved SP, shared with the assembly below:
//   [0] x19  [1] x20  [2] x21  [3] x22  [4] x23  [5] x24  [6] x25  [7] x26  [8] x27  [9] x28
//   [10] x29 [11] x30  [12..19] d8..d15
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".global nxrt_fiber_switch_asm\n"
    ".hidden nxrt_fiber_switch_asm\n"
    ".type nxrt_fiber_switch_asm,%function\n"
    "nxrt_fiber_switch_asm:\n"
    "  sub sp, sp, #160\n"
    "  stp x19, x20, [sp, #0]\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n"
    "  stp x27, x28, [sp, #64]\n"
    "  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n"
    "  stp d10, d11, [sp, #112]\n"
    "  stp d12, d13, [sp, #128]\n"
    "  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n"
    "  str x2, [x0]\n"
    "  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n"
    "  ldp x21, x22, [sp, #16]\n"
    "  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n"
    "  ldp x27, x28, [sp, #64]\n"
    "  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n"
    "  ldp d10, d11, [sp, #112]\n"
    "  ldp d12, d13, [sp, #128]\n"
    "  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #160\n"
    "  ret\n"
    ".size nxrt_fiber_switch_asm, .-nxrt_fiber_switch_asm\n"
    ".p2align 4\n"
    ".global nxrt_fiber_entry_trampoline\n"
    ".hidden nxrt_fiber_entry_trampoline\n"
    ".type nxrt_fiber_entry_trampoline,%function\n"
    "nxrt_fiber_entry_trampoline:\n"
    "  mov x0, x19\n"
    "  bl nxrt_fiber_entry_c\n"
    "  brk #0\n"
    ".size nxrt_fiber_entry_trampoline, .-nxrt_fiber_entry_trampoline\n");
#endif

struct Fiber {
#if defined(__ANDROID__) && defined(__aarch64__)
    uint64_t sp = 0;              // saved stack pointer of the suspended context (initial frame for a new fiber)
#else
    ucontext_t ctx;
#endif
    void* stack = nullptr;
    size_t stack_size = 0;
    void (*fn)(void*) = nullptr;
    void* param = nullptr;
    Fiber* caller = nullptr;     // the fiber that switched here (returned to when the entry ends)
    bool is_thread = false;      // the thread's own context (fiber_from_thread)
    bool finished = false;
    bool deleted = false;
};

thread_local Fiber* t_current_fiber = nullptr;
thread_local Fiber* t_thread_fiber = nullptr;

#if defined(__ANDROID__) && defined(__aarch64__)
// Build the first frame of a fiber: on the first switch the context restore pops x19 = this and rets to the trampoline.
void fiber_init_frame(Fiber* f) {
    constexpr size_t kFrame = 160;
    uintptr_t top = (reinterpret_cast<uintptr_t>(f->stack) + f->stack_size) & ~uintptr_t(15);
    uint64_t* frame = reinterpret_cast<uint64_t*>(top - kFrame);
    for (size_t i = 0; i < kFrame / sizeof(uint64_t); ++i) frame[i] = 0;
    frame[0] = reinterpret_cast<uint64_t>(f);                                 // x19: Fiber*
    frame[11] = reinterpret_cast<uint64_t>(&nxrt_fiber_entry_trampoline);     // x30: first return address
    f->sp = reinterpret_cast<uint64_t>(frame);
}

[[noreturn]] void nxrt_fiber_entry_c(void* p) {
    Fiber* f = static_cast<Fiber*>(p);
    if (f && f->fn) f->fn(f->param);
    // The entry returned: back to the fiber that switched here (as a fiber that has ended).
    if (f) f->finished = true;
    Fiber* back = f ? f->caller : nullptr;
    if (back) {
        t_current_fiber = back;
        nxrt_fiber_switch_asm(&f->sp, back->sp);
    }
    // Nothing to go back to: end the thread.
    _exit(0);
}

void fiber_entry() {
    Fiber* f = t_current_fiber;
    if (f && f->fn) f->fn(f->param);
    f->finished = true;
    Fiber* back = f->caller;
    if (back) {
        t_current_fiber = back;
        nxrt_fiber_switch_asm(&f->sp, back->sp);
    }
    _exit(0);
}
#else
void fiber_entry() {
    Fiber* f = t_current_fiber;
    if (f && f->fn) f->fn(f->param);
    // The entry returned: back to the fiber that switched here (as a fiber that has ended).
    f->finished = true;
    Fiber* back = f->caller;
    if (back) {
        t_current_fiber = back;
        swapcontext(&f->ctx, &back->ctx);
    }
    // Nothing to go back to: end the thread.
    _exit(0);
}
#endif

}  // namespace posix_detail

void* fiber_from_thread(void* param) {
    using namespace posix_detail;
    (void)param;
    if (!t_thread_fiber) {
        t_thread_fiber = new Fiber();
        t_thread_fiber->is_thread = true;
    }
    t_current_fiber = t_thread_fiber;
    return t_thread_fiber;
}

void* fiber_create(size_t stack_bytes, void (*fn)(void*), void* param) {
    using namespace posix_detail;
    auto* f = new Fiber();
    f->stack_size = stack_bytes ? stack_bytes : size_t(1) << 20;
    // Room for the alternate signal stack is separate (the thread's own).
    f->stack = mmap(nullptr, f->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (f->stack == MAP_FAILED) {
        delete f;
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    f->fn = fn;
    f->param = param;
#if defined(__ANDROID__) && defined(__aarch64__)
    fiber_init_frame(f);
#else
    if (getcontext(&f->ctx) != 0) {
        munmap(f->stack, f->stack_size);
        delete f;
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = f->stack_size;
    f->ctx.uc_link = nullptr;
    makecontext(&f->ctx, fiber_entry, 0);
#endif
    return f;
}

void fiber_switch(void* fiber) {
    using namespace posix_detail;
    Fiber* to = static_cast<Fiber*>(fiber);
    if (!to) return;
    if (!t_current_fiber) fiber_from_thread(nullptr);
    Fiber* from = t_current_fiber;
    if (from == to) return;
    to->caller = from;
    t_current_fiber = to;
#if defined(__ANDROID__) && defined(__aarch64__)
    nxrt_fiber_switch_asm(&from->sp, to->sp);
#else
    if (swapcontext(&from->ctx, &to->ctx) != 0) {
        t_current_fiber = from;
        set_last_error(kErrorNotEnoughMemory);
    }
#endif
}

void fiber_delete(void* fiber) {
    using namespace posix_detail;
    Fiber* f = static_cast<Fiber*>(fiber);
    if (!f || f->is_thread) return;
    if (t_current_fiber == f) {
        // Deleting the running fiber: back to its caller first (the caller continues the delete).
        Fiber* back = f->caller;
        if (back) {
            t_current_fiber = back;
#if defined(__ANDROID__) && defined(__aarch64__)
            nxrt_fiber_switch_asm(&f->sp, back->sp);
#else
            swapcontext(&f->ctx, &back->ctx);
#endif
        }
        return;
    }
    munmap(f->stack, f->stack_size);
    delete f;
}

void* fiber_current() {
    using namespace posix_detail;
    if (t_current_fiber) return t_current_fiber;
    return nullptr;
}

bool is_fiber() { return posix_detail::t_current_fiber != nullptr; }

}  // namespace nxrt::os
