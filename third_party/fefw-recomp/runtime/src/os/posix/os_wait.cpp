// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: waitable timers, wait_one, wait_any, wait_close.
//
// A wait looks at every object's state under its lock; an object that is signalled is taken. Otherwise the
// eventfd hints are drained, the state is looked at once more, and poll(2) waits on the eventfds for what is
// left of the timeout, or until the earliest armed timer expires (the wait expires the timers itself: a timer
// has no thread). When poll returns, everything is looked at again.
#include "os_posix.h"

#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <vector>

namespace nxrt::os {
namespace posix_detail {

bool timer_expired_locked(Waitable* w, int64_t now) {
    if (w->kind != Waitable::Kind::Timer || !w->due_ns) return w->signaled;
    if (w->due_ns > now) return w->signaled;
    w->signaled = true;
    if (w->period_ns > 0) {
        do {
            w->due_ns += w->period_ns;
        } while (w->due_ns <= now);              // do not fire a burst after a long stall
    } else {
        w->due_ns = 0;
    }
    return true;
}

// The earliest deadline among the armed timers, or -1 when there is none.
static int64_t first_timer_deadline(Waitable* const* ws, size_t n) {
    int64_t first = -1;
    for (size_t i = 0; i < n; ++i) {
        Waitable* w = ws[i];
        if (w->kind != Waitable::Kind::Timer) continue;
        pthread_mutex_lock(&w->mu);
        const int64_t due = w->due_ns;
        pthread_mutex_unlock(&w->mu);
        if (due > 0 && (first < 0 || due < first)) first = due;
    }
    return first;
}

int64_t wait_deadline_ns(Waitable* const* ws, size_t n, int64_t start_ns, int64_t timeout_ns) {
    int64_t deadline = timeout_ns < 0 ? INT64_MAX : start_ns + timeout_ns;
    const int64_t timer = first_timer_deadline(ws, n);
    if (timer > 0 && timer < deadline) deadline = timer;
    return deadline;
}

}  // namespace posix_detail

void* timer_create() {
    using posix_detail::Waitable;
    Waitable* w = posix_detail::waitable_new(Waitable::Kind::Timer);
    if (!w) set_last_error(kErrorNotEnoughMemory);
    return w;
}

bool timer_set(void* timer, int64_t due_100ns, int32_t period_ms) {
    using posix_detail::Waitable;
    Waitable* w = static_cast<Waitable*>(timer);
    if (!posix_detail::waitable_is_valid(timer) || w->kind != Waitable::Kind::Timer) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    // SetWaitableTimer: a negative due time is relative (100 ns units). A positive one is an absolute FILETIME,
    // which the runtime does not use: it is honoured as a UTC deadline. A period > 0 re-arms the timer.
    int64_t delay_ns = 0;
    if (due_100ns < 0) {
        delay_ns = -due_100ns * 100;
    } else {
        const int64_t now_100ns = int64_t(wall_filetime_100ns());
        delay_ns = due_100ns > now_100ns ? (due_100ns - now_100ns) * 100 : 0;
    }
    pthread_mutex_lock(&w->mu);
    w->due_ns = posix_detail::monotonic_ns() + delay_ns;
    w->period_ns = int64_t(period_ms) * 1000000;
    w->signaled = false;
    posix_detail::efd_drain(w->efd);
    if (delay_ns == 0) {
        posix_detail::timer_expired_locked(w, posix_detail::monotonic_ns());
        posix_detail::efd_hint(w->efd);
    }
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return true;
}

WaitResult wait_one(void* handle, uint32_t timeout_ms) {
    size_t index = 0;
    return wait_any(&handle, 1, timeout_ms, &index);
}

namespace posix_detail {
// A thread handle (Thread::native_handle, thread_handle_current) is recognised by the registry of live handles
// (os_thread_life.cpp keeps it): a Waitable starts with its small Kind, a ThreadHandle with a heap pointer.
bool is_thread_handle(void* h) { return g_thread_handles.count(h) != 0; }

// The waitable a handle waits on. A thread handle takes a reference to its thread's exit waitable for the caller
// (drop it with waitable_unref); null when the thread has exited and let it go.
Waitable* resolve_waitable(void* handle) {
    if (!handle) return nullptr;
    if (!is_thread_handle(handle)) return static_cast<Waitable*>(handle);
    auto* h = static_cast<ThreadHandle*>(handle);
    ThreadRec* r = h->rec;
    if (r->done.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard<std::mutex> lk(g_thread_waitable_mu);
    Waitable* w = r->waitable;
    if (w) w->refs.fetch_add(1, std::memory_order_acq_rel);
    return w;
}
}  // namespace posix_detail

WaitResult wait_any(void* const* handles, size_t n, uint32_t timeout_ms, size_t* index) {
    using posix_detail::Waitable;
    if (index) *index = 0;
    if (!handles || n == 0) {
        set_last_error(kErrorInvalidParameter);
        return WaitResult::Failed;
    }
    // Resolve every handle to its waitable: a thread handle waits on the thread's exit signal. A thread that
    // has already exited is signalled at once.
    std::vector<Waitable*> resolved;
    std::vector<Waitable*> borrowed;
    for (size_t i = 0; i < n; ++i) {
        Waitable* w = posix_detail::resolve_waitable(handles[i]);
        if (!w) {
            if (posix_detail::is_thread_handle(handles[i])) {
                if (index) *index = i;
                return WaitResult::Signaled;
            }
            set_last_error(kErrorInvalidHandle);
            return WaitResult::Failed;
        }
        resolved.push_back(w);
        if (posix_detail::is_thread_handle(handles[i])) borrowed.push_back(w);
    }
    struct Release {
        std::vector<Waitable*>& v;
        ~Release() {
            for (Waitable* w : v) posix_detail::waitable_unref(w);
        }
    } release{borrowed};
    Waitable* const* ws = resolved.data();
    const int64_t start = posix_detail::monotonic_ns();
    const int64_t timeout_ns = timeout_ms == kInfinite ? -1 : int64_t(timeout_ms) * 1000000;
    std::vector<pollfd> fds;
    for (;;) {
        // Pass 1: the first object that is signalled now is taken (lowest index first, as on Windows).
        fds.clear();
        for (size_t i = 0; i < n; ++i) {
            Waitable* w = ws[i];
            if (w->kind == Waitable::Kind::Named) {
                // A named mutex is taken with its file lock; a named event is a flag in the file. Both are
                // polled (they are rare and cross-process).
                if (posix_detail::named_flag_is_set(w)) {
                    if (index) *index = i;
                    return WaitResult::Signaled;
                }
                continue;
            }
            pthread_mutex_lock(&w->mu);
            if (posix_detail::waitable_signaled_locked(w)) {
                const bool abandoned = w->abandoned && !w->owner_valid;
                w->abandoned = false;
                const bool reentrant = w->kind == Waitable::Kind::Mutex && w->owner_valid;
                posix_detail::waitable_take_locked(w);
                pthread_mutex_unlock(&w->mu);
                if (w->kind == Waitable::Kind::Mutex && !reentrant) posix_detail::mutex_owned_add(w);
                if (index) *index = i;
                return abandoned ? WaitResult::Abandoned : WaitResult::Signaled;
            }
            pthread_mutex_unlock(&w->mu);
            fds.push_back(pollfd{w->efd, POLLIN, 0});
        }
        const int64_t deadline = posix_detail::wait_deadline_ns(ws, n, start, timeout_ns);
        const int64_t now = posix_detail::monotonic_ns();
        if (deadline <= now) return WaitResult::Timeout;
        // Pass 2: empty the hints, look once more (a change between pass 1 and the drain is not lost), poll.
        for (pollfd& p : fds) posix_detail::efd_drain(p.fd);
        bool again = false;
        for (size_t i = 0; i < n; ++i) {
            Waitable* w = ws[i];
            if (w->kind == Waitable::Kind::Named) continue;
            pthread_mutex_lock(&w->mu);
            const bool up = posix_detail::waitable_signaled_locked(w);
            pthread_mutex_unlock(&w->mu);
            if (up) {
                again = true;
                break;
            }
        }
        if (again) continue;
        // The wait ends at the deadline to the nanosecond (ppoll takes a timespec): a millisecond-rounded timeout
        // made every short timer wait up to a whole millisecond too long, and the frame limiter started each 60 Hz
        // frame about half a millisecond late.
        timespec ts{static_cast<time_t>((deadline - now) / 1000000000ll), static_cast<long>((deadline - now) % 1000000000ll)};
        if (fds.empty()) { ts.tv_sec = 0; ts.tv_nsec = std::min<long>(ts.tv_nsec, 1000000L); }   // only named objects: poll their files
        const int rc = ppoll(fds.data(), nfds_t(fds.size()), &ts, nullptr);
        if (rc < 0 && errno != EINTR) {
            posix_detail::set_error_from_errno(errno);
            return WaitResult::Failed;
        }
    }
}

void wait_close(void* handle) {
    using posix_detail::Waitable;
    if (!posix_detail::waitable_is_valid(handle)) return;
    if (posix_detail::is_thread_handle(handle)) {
        thread_handle_close(handle);
        return;
    }
    Waitable* w = static_cast<Waitable*>(handle);
    if (w->kind == Waitable::Kind::Named) {
        // The named objects of a process share one open file description (the lock follows the description).
        // When the last handle in this process closes and this process holds the lock, the lock is released
        // and the file removed: the name is free again, as it is on Windows when the last handle closes.
        std::lock_guard<std::mutex> lk(posix_detail::g_named_mu);
        if (w->refs.load(std::memory_order_acquire) != 1) {
            w->refs.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
        posix_detail::g_named.erase(w->name);
        if (w->owner_valid) posix_detail::named_mutex_release(w);
        if (w->lock_fd >= 0) {
            close(w->lock_fd);
            w->lock_fd = -1;
        }
        if (!w->path.empty()) unlink(w->path.c_str());
        posix_detail::waitable_unref(w);          // the last reference: frees the object
        return;
    }
    // A mutex still owned by a thread is released as abandoned with the handle (nothing else can free it).
    pthread_mutex_lock(&w->mu);
    const bool owned = w->kind == Waitable::Kind::Mutex && w->owner_valid;
    if (owned) {
        w->owner_valid = false;
        w->owner = pthread_t{};
        w->abandoned = true;
        posix_detail::efd_hint(w->efd);
    }
    pthread_mutex_unlock(&w->mu);
    if (owned) posix_detail::mutex_owned_remove(w);
    posix_detail::waitable_unref(w);
}

}  // namespace nxrt::os
