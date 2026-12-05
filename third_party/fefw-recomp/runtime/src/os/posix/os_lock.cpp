// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: reader-writer locks and condition variables.
//
// pthread_rwlock_t (56 bytes) and pthread_cond_t (48 bytes) do not fit in the two pointers the header gives
// them, so the first user of a lock allocates the real object and publishes it with a compare-and-swap; the
// loser of the race frees its copy. Zero-initialised storage is therefore a valid, unlocked lock and a valid
// condition variable, and the fast path is one pointer load.
#include "os_posix.h"

#include <cerrno>

namespace nxrt::os {
namespace posix_detail {

pthread_rwlock_t* rw(RWLock* l) {
    void* p = l->impl[0];
    if (p) return static_cast<pthread_rwlock_t*>(p);
    auto* r = new pthread_rwlock_t;
    pthread_rwlock_init(r, nullptr);
    void* expected = nullptr;
    if (__atomic_compare_exchange_n(&l->impl[0], &expected, r, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return r;
    pthread_rwlock_destroy(r);
    delete r;
    return static_cast<pthread_rwlock_t*>(expected);
}

CondImpl* cond_impl(CondVar* c) {
    void* p = c->impl[0];
    if (p) return static_cast<CondImpl*>(p);
    auto* ci = new CondImpl;
    pthread_cond_init(&ci->cv, nullptr);
    pthread_mutex_init(&ci->wait_mu, nullptr);
    void* expected = nullptr;
    if (__atomic_compare_exchange_n(&c->impl[0], &expected, ci, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return ci;
    pthread_cond_destroy(&ci->cv);
    pthread_mutex_destroy(&ci->wait_mu);
    delete ci;
    return static_cast<CondImpl*>(expected);
}

}  // namespace posix_detail

void lock_exclusive(RWLock* l) { pthread_rwlock_wrlock(posix_detail::rw(l)); }
bool lock_try_exclusive(RWLock* l) { return pthread_rwlock_trywrlock(posix_detail::rw(l)) == 0; }
void lock_shared(RWLock* l) { pthread_rwlock_rdlock(posix_detail::rw(l)); }
bool lock_try_shared(RWLock* l) { return pthread_rwlock_tryrdlock(posix_detail::rw(l)) == 0; }
void unlock_exclusive(RWLock* l) { pthread_rwlock_unlock(posix_detail::rw(l)); }
void unlock_shared(RWLock* l) { pthread_rwlock_unlock(posix_detail::rw(l)); }

bool cond_wait(CondVar* c, RWLock* l, bool shared, int64_t timeout_ns) {
    using posix_detail::CondImpl;
    CondImpl* ci = posix_detail::cond_impl(c);
    // SleepConditionVariableSRW: release the rwlock, wait, take it again in the same mode.
    const timespec deadline = posix_detail::deadline_from_now(timeout_ns);
    const bool infinite = timeout_ns < 0;
    pthread_mutex_lock(&ci->wait_mu);
    ++ci->waiters;
    const uint64_t seen_gen = ci->gen;
    // The rwlock is released with `wait_mu` held: a waker that takes `wait_mu` to count and signal orders
    // either before this waiter registered (it sees nobody waiting: nothing to do) or after it has registered
    // and is about to sleep (the signal reaches it).
    pthread_rwlock_unlock(posix_detail::rw(l));
    bool timed_out = false;
    for (;;) {
        if (ci->gen != seen_gen) break;                       // a broadcast: everybody leaves
        if (ci->wakes > 0) {
            --ci->wakes;                                      // claim this wake-one for this waiter
            break;
        }
        const int rc = infinite ? pthread_cond_wait(&ci->cv, &ci->wait_mu)
                                : pthread_cond_timedwait(&ci->cv, &ci->wait_mu, &deadline);
        if (rc == ETIMEDOUT) {
            timed_out = true;
            break;
        }
    }
    --ci->waiters;
    pthread_mutex_unlock(&ci->wait_mu);
    if (shared) pthread_rwlock_rdlock(posix_detail::rw(l));
    else pthread_rwlock_wrlock(posix_detail::rw(l));
    return !timed_out;
}

void cond_wake_one(CondVar* c) {
    posix_detail::CondImpl* ci = posix_detail::cond_impl(c);
    pthread_mutex_lock(&ci->wait_mu);
    // One waiter at most, and only one that is waiting now: nothing is remembered for later waiters. The
    // woken waiter claims the wake; if the signal happens to reach a waiter that finds no wake to claim (it
    // was woken for another reason), it sleeps again, so the wake is never lost.
    if (ci->waiters > 0) {
        ++ci->wakes;
        pthread_cond_signal(&ci->cv);
    }
    pthread_mutex_unlock(&ci->wait_mu);
}

void cond_wake_all(CondVar* c) {
    posix_detail::CondImpl* ci = posix_detail::cond_impl(c);
    pthread_mutex_lock(&ci->wait_mu);
    ++ci->gen;
    ci->wakes = 0;
    pthread_cond_broadcast(&ci->cv);
    pthread_mutex_unlock(&ci->wait_mu);
}

}  // namespace nxrt::os
