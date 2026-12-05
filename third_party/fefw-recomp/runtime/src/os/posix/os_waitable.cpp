// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: waitable objects: the core, events, semaphores, mutexes.
#include "os_posix.h"

#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>

namespace nxrt::os {
namespace posix_detail {

Waitable* waitable_new(Waitable::Kind kind) {
    Waitable* w = new Waitable(kind);
    w->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (w->efd < 0) {
        delete w;
        return nullptr;
    }
    return w;
}

void waitable_unref(Waitable* w) {
    if (!w) return;
    if (w->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (w->efd >= 0) close(w->efd);
    if (w->lock_fd >= 0) close(w->lock_fd);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    delete w;
}

bool waitable_is_valid(void* handle) { return handle != nullptr; }

void efd_hint(int fd) {
    const uint64_t one = 1;
    ssize_t r;
    do {
        r = write(fd, &one, sizeof one);
    } while (r < 0 && errno == EINTR);
}

void efd_drain(int fd) {
    uint64_t v = 0;
    for (;;) {
        const ssize_t r = read(fd, &v, sizeof v);
        if (r >= 0) return;                       // one read takes the whole counter
        if (errno == EINTR) continue;
        return;                                   // EAGAIN: it was empty
    }
}

bool waitable_signaled_locked(Waitable* w) {
    switch (w->kind) {
        case Waitable::Kind::Event: return w->signaled;
        case Waitable::Kind::Semaphore: return w->count > 0;
        case Waitable::Kind::Mutex:
            if (!w->owner_valid) return true;
            if (w->owner == pthread_self()) return true;     // recursive re-acquire by the owner
            // An owner that is gone (its thread exited without releasing: any thread, not only one made by
            // Thread::start) has abandoned the mutex: the next waiter gets it, and is told so.
            if (syscall(SYS_tgkill, getpid(), w->owner_id, 0) != 0 && errno == ESRCH) {
                w->owner_valid = false;
                w->owner = pthread_t{};
                w->recursion = 0;
                w->abandoned = true;
                return true;
            }
            return false;
        case Waitable::Kind::Timer: return timer_expired_locked(w, monotonic_ns());
        case Waitable::Kind::Thread: return w->thread_done;
        case Waitable::Kind::Named: return false;  // the state is in the file: waited for by mutex_wait
    }
    return false;
}

void waitable_take_locked(Waitable* w) {
    switch (w->kind) {
        case Waitable::Kind::Event:
            if (!w->manual_reset) w->signaled = false;
            break;
        case Waitable::Kind::Semaphore:
            if (w->count > 0) w->count -= 1;
            break;
        case Waitable::Kind::Mutex:
            if (w->owner_valid && w->owner == pthread_self()) {
                ++w->recursion;                  // re-taken by the owner: one more release is owed
            } else {
                w->owner = pthread_self();
                w->owner_valid = true;
                w->owner_id = current_tid();
                w->recursion = 0;
            }
            break;
        case Waitable::Kind::Timer:
            w->signaled = false;
            break;
        case Waitable::Kind::Thread:
        case Waitable::Kind::Named:
            break;
    }
}

}  // namespace posix_detail

// ---- events ---------------------------------------------------------------------------------------------------------

void* event_create(bool manual_reset, bool initial) {
    using posix_detail::Waitable;
    Waitable* w = posix_detail::waitable_new(Waitable::Kind::Event);
    if (!w) {
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    pthread_mutex_lock(&w->mu);
    w->manual_reset = manual_reset;
    w->signaled = initial;
    if (initial) posix_detail::efd_hint(w->efd);
    pthread_mutex_unlock(&w->mu);
    return w;
}

bool event_set(void* ev) {
    using posix_detail::Waitable;
    if (!posix_detail::waitable_is_valid(ev)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    Waitable* w = static_cast<Waitable*>(ev);
    if (w->kind == Waitable::Kind::Named) return posix_detail::named_flag_set(w, 1);
    pthread_mutex_lock(&w->mu);
    w->signaled = true;
    posix_detail::efd_hint(w->efd);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return true;
}

bool event_reset(void* ev) {
    using posix_detail::Waitable;
    if (!posix_detail::waitable_is_valid(ev)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    Waitable* w = static_cast<Waitable*>(ev);
    if (w->kind == Waitable::Kind::Named) return posix_detail::named_flag_set(w, 0);
    pthread_mutex_lock(&w->mu);
    w->signaled = false;
    posix_detail::efd_drain(w->efd);
    pthread_mutex_unlock(&w->mu);
    return true;
}

// ---- semaphores -----------------------------------------------------------------------------------------------------

void* semaphore_create(int32_t initial, int32_t max) {
    using posix_detail::Waitable;
    if (initial < 0 || max <= 0 || initial > max) {
        set_last_error(kErrorInvalidParameter);
        return nullptr;
    }
    Waitable* w = posix_detail::waitable_new(Waitable::Kind::Semaphore);
    if (!w) {
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    pthread_mutex_lock(&w->mu);
    w->count = initial;
    w->max_count = max;
    if (initial > 0) posix_detail::efd_hint(w->efd);
    pthread_mutex_unlock(&w->mu);
    return w;
}

bool semaphore_release(void* sem, int32_t count, int32_t* previous) {
    using posix_detail::Waitable;
    Waitable* w = static_cast<Waitable*>(sem);
    if (!posix_detail::waitable_is_valid(sem) || w->kind != Waitable::Kind::Semaphore || count < 1) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    pthread_mutex_lock(&w->mu);
    if (w->count + count > w->max_count) {
        pthread_mutex_unlock(&w->mu);
        set_last_error(kErrorInvalidParameter);   // the semaphore is full
        return false;
    }
    if (previous) *previous = int32_t(w->count);
    w->count += count;
    posix_detail::efd_hint(w->efd);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return true;
}

// ---- mutexes --------------------------------------------------------------------------------------------------------

void* mutex_create(bool initial_owner, const char* name, bool* already_existed) {
    using posix_detail::Waitable;
    if (already_existed) *already_existed = false;
    if (name && *name) return posix_detail::named_open(Waitable::Kind::Named, name, already_existed);
    Waitable* w = posix_detail::waitable_new(Waitable::Kind::Mutex);
    if (!w) {
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    pthread_mutex_lock(&w->mu);
    if (initial_owner) {
        w->owner = pthread_self();
        w->owner_valid = true;
        w->owner_id = posix_detail::current_tid();
        posix_detail::mutex_owned_add(w);         // abandoned when this thread exits
    } else {
        posix_detail::efd_hint(w->efd);           // free: signalled for the first taker
    }
    pthread_mutex_unlock(&w->mu);
    return w;
}

WaitResult mutex_wait(void* m, uint32_t timeout_ms) {
    using posix_detail::Waitable;
    Waitable* w = static_cast<Waitable*>(m);
    if (!posix_detail::waitable_is_valid(m)) {
        set_last_error(kErrorInvalidHandle);
        return WaitResult::Failed;
    }
    if (w->kind == Waitable::Kind::Named) return posix_detail::named_mutex_wait(w, timeout_ms);
    const timespec deadline = posix_detail::deadline_from_now(int64_t(timeout_ms) * 1000000);
    pthread_mutex_lock(&w->mu);
    for (;;) {
        if (posix_detail::waitable_signaled_locked(w)) break;
        const int rc = timeout_ms == kInfinite ? pthread_cond_wait(&w->cv, &w->mu)
                                               : pthread_cond_timedwait(&w->cv, &w->mu, &deadline);
        if (rc == ETIMEDOUT && !posix_detail::waitable_signaled_locked(w)) {
            pthread_mutex_unlock(&w->mu);
            return WaitResult::Timeout;
        }
    }
    const bool abandoned = w->abandoned && !w->owner_valid;
    w->abandoned = false;
    const bool reentrant = w->owner_valid;
    posix_detail::waitable_take_locked(w);
    if (!reentrant) posix_detail::mutex_owned_add(w);
    pthread_mutex_unlock(&w->mu);
    return abandoned ? WaitResult::Abandoned : WaitResult::Signaled;
}

bool mutex_release(void* m) {
    using posix_detail::Waitable;
    Waitable* w = static_cast<Waitable*>(m);
    if (!posix_detail::waitable_is_valid(m)) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    if (w->kind == Waitable::Kind::Named) return posix_detail::named_mutex_release(w);
    pthread_mutex_lock(&w->mu);
    if (!w->owner_valid || w->owner != pthread_self()) {
        pthread_mutex_unlock(&w->mu);
        set_last_error(kErrorNotSupported);       // not the owner
        return false;
    }
    if (w->recursion > 0) {
        --w->recursion;                           // still owned: one release per take
        pthread_mutex_unlock(&w->mu);
        return true;
    }
    w->owner_valid = false;
    w->owner = pthread_t{};
    posix_detail::efd_hint(w->efd);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    posix_detail::mutex_owned_remove(w);
    return true;
}

}  // namespace nxrt::os
