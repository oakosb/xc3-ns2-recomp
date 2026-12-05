// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: fibers. Cooperatively scheduled contexts on one thread, each with its own stack (ucontext).
#include "os_posix.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace nxrt::os {
namespace posix_detail {

struct Fiber {
    ucontext_t ctx;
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
    // A guard page below the stack, and room for the alternate signal stack is separate (the thread's own).
    f->stack = mmap(nullptr, f->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (f->stack == MAP_FAILED) {
        delete f;
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    f->fn = fn;
    f->param = param;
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
    if (swapcontext(&from->ctx, &to->ctx) != 0) {
        t_current_fiber = from;
        set_last_error(kErrorNotEnoughMemory);
    }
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
            swapcontext(&f->ctx, &back->ctx);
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
