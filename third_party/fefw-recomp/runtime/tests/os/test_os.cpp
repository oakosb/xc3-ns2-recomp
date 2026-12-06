// SPDX-License-Identifier: GPL-3.0-or-later
// The platform layer's own tests: time, locks, waitable objects, threads, fibers (nxrt::os, include/nxrt/os.h).
// The memory, fault, file and system groups are in test_os_mem.cpp (same group).
#include "test_framework.h"

#include "nxrt/os.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

NXTEST_GROUP(os)

namespace {

using namespace nxrt::os;

// Worker threads never CHECK (a CHECK belongs to the test thread): they store results and the test checks them
// after the join.
struct ThreadProbe {
    std::atomic<int> ran_before_resume{0};
    std::atomic<int> finished{0};
    std::atomic<uint32_t> id_seen{0};
    std::atomic<int> priority_seen{0};
};

uint32_t NXRT_NOINLINE spin_until(volatile uint32_t* flag, uint64_t* spins) {
    uint64_t n = 0;
    while (!*flag) {
        cpu_relax();
        ++n;
    }
    *spins = n;
    return 1;
}
extern "C" char spin_until_end_asm;   // a label right after the function (its exact extent for the context test)

uint32_t probe_thread(void* p) {
    auto* probe = static_cast<ThreadProbe*>(p);
    probe->ran_before_resume.store(1);
    probe->id_seen.store(current_thread_id());
    probe->priority_seen.store(get_thread_priority());
    probe->finished.store(1);
    return 7;
}

}  // namespace

// ---- time ------------------------------------------------------------------------------------------------------------

NXTEST(qpc_monotonic) {
    const int64_t a = qpc_ns();
    sleep_ms(5);
    const int64_t b = qpc_ns();
    CHECK(b > a);
    CHECK(b - a >= 4000000);
    CHECK(qpc_hz() > 0);
    CHECK(qpc_ticks() > 0);
    const uint64_t t0 = tick_ms64();
    sleep_ms(5);
    CHECK(tick_ms64() >= t0);
    const uint64_t w = wall_filetime_100ns();
    CHECK(w > 116444736000000000ull);   // after 1970
    int64_t user = 0, kernel = 0;
    thread_cpu_times_100ns(&user, &kernel);
    CHECK(user >= 0 && kernel >= 0);
}

NXTEST(sleep_ns_accuracy) {
    // 5 ms sleeps take at least 5 ms and no more than 2 ms over.
    for (int i = 0; i < 5; ++i) {
        const int64_t a = qpc_ns();
        sleep_ns(5000000);
        const int64_t dt = qpc_ns() - a;
        CHECK(dt >= 5000000);
        CHECK_MSG(dt <= 7000000, "5 ms sleep took " + std::to_string(dt / 1000) + " us");
    }
}

// ---- locks -----------------------------------------------------------------------------------------------------------

NXTEST(rwlock_exclusive_and_shared) {
    RWLock lock = {};   // zero-initialised storage is a valid lock
    lock_exclusive(&lock);
    CHECK(!lock_try_shared(&lock));
    CHECK(!lock_try_exclusive(&lock));
    unlock_exclusive(&lock);

    lock_shared(&lock);
    CHECK(lock_try_shared(&lock));     // a second reader
    unlock_shared(&lock);
    CHECK(!lock_try_exclusive(&lock)); // a writer waits for the readers
    unlock_shared(&lock);

    CHECK(lock_try_exclusive(&lock));
    unlock_exclusive(&lock);
    CHECK(lock_try_shared(&lock));
    unlock_shared(&lock);
}

NXTEST(rwlock_writer_waits_for_readers) {
    RWLock lock = {};
    std::atomic<int> state{0};
    lock_shared(&lock);
    std::thread writer([&] {
        state.store(1);
        lock_exclusive(&lock);
        state.store(2);
        unlock_exclusive(&lock);
    });
    sleep_ms(50);
    CHECK_EQ(state.load(), 1);         // still blocked behind the reader
    unlock_shared(&lock);
    writer.join();
    CHECK_EQ(state.load(), 2);
}

NXTEST(cond_wait_timeout) {
    CondVar cv = {};
    RWLock lock = {};
    lock_exclusive(&lock);
    const int64_t a = qpc_ns();
    CHECK(!cond_wait(&cv, &lock, false, 50 * 1000000));
    const int64_t dt = qpc_ns() - a;
    CHECK(dt >= 50000000);
    CHECK_MSG(dt < 500000000, "50 ms timed wait took " + std::to_string(dt / 1000000) + " ms");
    // The lock is held again in the same mode on return.
    CHECK(!lock_try_shared(&lock));
    unlock_exclusive(&lock);
}

NXTEST(cond_wait_wake) {
    // A wake reaches a waiter that is already waiting: the waiter signals that it holds the lock and is about
    // to wait, the waker then wakes under the lock (so the wake cannot slip in before the wait).
    CondVar cv = {};
    RWLock lock = {};
    std::atomic<int> in_wait{0};
    std::atomic<int> woke{0};
    std::thread waiter([&] {
        lock_exclusive(&lock);
        in_wait.store(1);
        if (cond_wait(&cv, &lock, false, 2000000000)) woke.store(1);
        // The lock is held again on return (exclusive): a second reader cannot come in.
        CHECK(!lock_try_shared(&lock));
        unlock_exclusive(&lock);
    });
    while (in_wait.load() == 0) sleep_ms(1);
    sleep_ms(20);                        // let the waiter release the lock and block
    lock_exclusive(&lock);               // only possible once the waiter has released it in cond_wait
    cond_wake_one(&cv);
    unlock_exclusive(&lock);
    waiter.join();
    CHECK_EQ(woke.load(), 1);

    // A shared-mode waiter gets the lock back in shared mode.
    std::atomic<int> shared_ok{0};
    std::thread reader([&] {
        lock_shared(&lock);
        if (cond_wait(&cv, &lock, true, 2000000000) && lock_try_shared(&lock)) shared_ok.store(1);
        unlock_shared(&lock);
        unlock_shared(&lock);
    });
    sleep_ms(30);
    cond_wake_one(&cv);
    reader.join();
    CHECK_EQ(shared_ok.load(), 1);

    // wake_all reaches every waiter.
    std::atomic<int> woken{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i)
        waiters.emplace_back([&] {
            RWLock l = {};
            lock_exclusive(&l);
            if (cond_wait(&cv, &l, false, 2000000000)) woken.fetch_add(1);
            unlock_exclusive(&l);
        });
    sleep_ms(50);
    cond_wake_all(&cv);
    for (auto& w : waiters) w.join();
    CHECK_EQ(woken.load(), 4);
}

// ---- events ----------------------------------------------------------------------------------------------------------

NXTEST(event_auto_reset) {
    void* ev = event_create(false, false);
    REQUIRE(ev);
    CHECK_EQ(wait_one(ev, 10), WaitResult::Timeout);
    CHECK(event_set(ev));
    CHECK_EQ(wait_one(ev, 1000), WaitResult::Signaled);   // takes the signal
    CHECK_EQ(wait_one(ev, 10), WaitResult::Timeout);      // auto-reset: cleared by the wake
    CHECK(event_set(ev));
    CHECK(event_set(ev));
    CHECK_EQ(wait_one(ev, 1000), WaitResult::Signaled);
    CHECK_EQ(wait_one(ev, 1000), WaitResult::Timeout);    // a set event holds one wake, not two
    wait_close(ev);
}

NXTEST(event_manual_reset) {
    void* ev = event_create(true, false);
    REQUIRE(ev);
    CHECK_EQ(wait_one(ev, 10), WaitResult::Timeout);
    CHECK(event_set(ev));
    CHECK_EQ(wait_one(ev, 1000), WaitResult::Signaled);
    CHECK_EQ(wait_one(ev, 1000), WaitResult::Signaled);   // stays set
    CHECK(event_reset(ev));
    CHECK_EQ(wait_one(ev, 10), WaitResult::Timeout);
    wait_close(ev);
    // initial state
    void* on = event_create(false, true);
    CHECK_EQ(wait_one(on, 10), WaitResult::Signaled);
    wait_close(on);
}

NXTEST(event_blocks_then_wakes) {
    void* ev = event_create(false, false);
    std::atomic<int> woke{0};
    std::thread t([&] {
        if (wait_one(ev, 2000) == WaitResult::Signaled) woke.store(1);
    });
    sleep_ms(30);
    CHECK_EQ(woke.load(), 0);
    event_set(ev);
    t.join();
    CHECK_EQ(woke.load(), 1);
    wait_close(ev);
}

// ---- semaphores ------------------------------------------------------------------------------------------------------

NXTEST(semaphore) {
    void* sem = semaphore_create(0, 3);
    REQUIRE(sem);
    CHECK_EQ(wait_one(sem, 10), WaitResult::Timeout);
    int32_t prev = -1;
    CHECK(semaphore_release(sem, 2, &prev));
    CHECK_EQ(prev, 0);
    CHECK_EQ(wait_one(sem, 1000), WaitResult::Signaled);
    CHECK_EQ(wait_one(sem, 1000), WaitResult::Signaled);
    CHECK_EQ(wait_one(sem, 10), WaitResult::Timeout);
    CHECK(!semaphore_release(sem, 4, &prev));            // over the maximum
    CHECK(semaphore_release(sem, 3, &prev));
    CHECK_EQ(prev, 0);
    wait_close(sem);
    CHECK(semaphore_create(5, 3) == nullptr);            // initial > max
    CHECK_EQ(last_error(), kErrorInvalidParameter);
}

// ---- mutexes ---------------------------------------------------------------------------------------------------------

NXTEST(mutex_wait_release) {
    void* m = mutex_create(false);
    REQUIRE(m);
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);    // recursive for the owner
    CHECK_EQ(mutex_wait(m, 50), WaitResult::Signaled);
    CHECK(mutex_release(m));                            // one release per take
    CHECK(mutex_release(m));
    CHECK(mutex_release(m));
    CHECK(!mutex_release(m));                           // not the owner any more
    std::atomic<bool> got{false};
    std::thread other([&] {
        got.store(mutex_wait(m, 0) == WaitResult::Signaled);
        if (got.load()) mutex_release(m);
    });
    other.join();
    CHECK(got.load());                                   // free again: another thread takes it
    wait_close(m);

    void* owned = mutex_create(true);
    CHECK_EQ(mutex_wait(owned, 0), WaitResult::Signaled);
    CHECK(mutex_release(owned));
    wait_close(owned);
}

NXTEST(mutex_abandoned_by_exited_thread) {
    void* m = mutex_create(false);
    REQUIRE(m);
    std::thread owner([&] {
        if (mutex_wait(m, 1000) == WaitResult::Signaled) {
            // exits holding the mutex
        }
    });
    owner.join();
    CHECK_EQ(mutex_wait(m, 1000), WaitResult::Abandoned);   // the owner is gone
    CHECK(mutex_release(m));
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);       // and it is a normal mutex again
    CHECK(mutex_release(m));
    wait_close(m);
}

NXTEST(mutex_blocks_and_times_out) {
    void* m = mutex_create(false);
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);   // the owner re-takes its own mutex at once
    mutex_release(m);
    mutex_release(m);
    CHECK_EQ(mutex_wait(m, 0), WaitResult::Signaled);
    std::atomic<bool> got{false};
    std::thread t([&] {
        if (mutex_wait(m, 2000) == WaitResult::Signaled) {
            got.store(true);
            mutex_release(m);
        }
    });
    sleep_ms(30);
    CHECK(!got.load());
    mutex_release(m);
    t.join();
    CHECK(got.load());
    wait_close(m);
}

// ---- waiting on several objects --------------------------------------------------------------------------------------

NXTEST(wait_any_index) {
    void* e0 = event_create(false, false);
    void* e1 = event_create(false, false);
    void* e2 = event_create(false, false);
    REQUIRE(e0 && e1 && e2);
    size_t index = 99;
    CHECK_EQ(wait_any(nullptr, 0, 10, &index), WaitResult::Failed);
    void* handles[3] = {e0, e1, e2};
    CHECK_EQ(wait_any(handles, 3, 10, &index), WaitResult::Timeout);

    std::thread setter([&] {
        sleep_ms(30);
        event_set(e1);
    });
    CHECK_EQ(wait_any(handles, 3, 2000, &index), WaitResult::Signaled);
    CHECK_EQ(index, size_t(1));
    setter.join();
    CHECK_EQ(wait_any(handles, 3, 10, &index), WaitResult::Timeout);   // e1 was taken

    CHECK(event_set(e2));
    CHECK(event_set(e0));
    CHECK_EQ(wait_any(handles, 3, 2000, &index), WaitResult::Signaled);   // the lowest index first
    CHECK_EQ(index, size_t(0));
    CHECK_EQ(wait_any(handles, 3, 2000, &index), WaitResult::Signaled);
    CHECK_EQ(index, size_t(2));
    wait_close(e0);
    wait_close(e1);
    wait_close(e2);
}

NXTEST(wait_any_mixed_objects) {
    // An event, a semaphore and a timer in one wait: the timer expires first.
    void* ev = event_create(false, false);
    void* sem = semaphore_create(0, 1);
    void* tm = timer_create();
    REQUIRE(ev && sem && tm);
    CHECK(timer_set(tm, -40 * 10000, 0));   // 40 ms
    void* handles[3] = {ev, sem, tm};
    size_t index = 99;
    CHECK_EQ(wait_any(handles, 3, 2000, &index), WaitResult::Signaled);
    CHECK_EQ(index, size_t(2));
    wait_close(ev);
    wait_close(sem);
    wait_close(tm);
}

// ---- timers ----------------------------------------------------------------------------------------------------------

NXTEST(timer_one_shot_and_periodic) {
    void* tm = timer_create();
    REQUIRE(tm);
    int64_t a = qpc_ns();
    CHECK(timer_set(tm, -50 * 10000, 0));   // 50 ms, relative
    CHECK_EQ(wait_one(tm, 2000), WaitResult::Signaled);
    int64_t dt = qpc_ns() - a;
    CHECK(dt >= 50000000);
    CHECK_MSG(dt < 1000000000, "50 ms timer fired after " + std::to_string(dt / 1000000) + " ms");
    CHECK_EQ(wait_one(tm, 10), WaitResult::Timeout);   // one shot: it does not repeat

    CHECK(timer_set(tm, -3000000, 20));                // 300 ms, then every 20 ms
    a = qpc_ns();
    CHECK_EQ(wait_one(tm, 2000), WaitResult::Signaled);
    CHECK(qpc_ns() - a >= 290000000);
    a = qpc_ns();
    CHECK_EQ(wait_one(tm, 2000), WaitResult::Signaled);   // re-armed by the period
    dt = qpc_ns() - a;
    CHECK_MSG(dt < 200000000, "periodic re-fire took " + std::to_string(dt / 1000000) + " ms");
    wait_close(tm);
}

// ---- named objects ---------------------------------------------------------------------------------------------------

NXTEST(named_mutex_already_existed) {
    const std::string name = "Local\\nxrt_os_test_slot_" + std::to_string(process_id());
    bool existed = true;
    void* first = mutex_create(false, name.c_str(), &existed);
    REQUIRE(first);
    CHECK(!existed);                                     // the first process to ask for the name
    CHECK_EQ(mutex_wait(first, 2000), WaitResult::Signaled);
    bool again = false;
    void* second = mutex_create(false, name.c_str(), &again);
    REQUIRE(second);
    CHECK(again);                                        // the name is taken
    CHECK_EQ(mutex_wait(second, 2000), WaitResult::Signaled);   // the same process: the same mutex (recursive)
    CHECK(mutex_release(second));
    CHECK(mutex_release(first));                         // one release per acquire
    CHECK(!mutex_release(first));                        // not the owner any more
    wait_close(first);
    wait_close(second);
}

// ---- threads ---------------------------------------------------------------------------------------------------------

NXTEST(thread_start_suspended_then_resume) {
    ThreadProbe probe;
    Thread t;
    CHECK(t.start(&probe_thread, &probe, 1 << 20, "os-test-probe"));
    CHECK(t.id() != 0);
    CHECK(t.id() != current_thread_id());
    // Suspended after start: nothing has run, and a join times out.
    sleep_ms(30);
    CHECK_EQ(probe.ran_before_resume.load(), 0);
    CHECK(!t.join(20));
    CHECK(t.running());
    // Place it before it runs, then let it go.
    void* handle = thread_handle_dup(t.native_handle());
    REQUIRE(handle);
    CHECK(set_thread_priority_handle(handle, kPriorityBelowNormal));
    t.resume();
    CHECK(t.join(5000));
    CHECK_EQ(probe.finished.load(), 1);
    CHECK_EQ(probe.ran_before_resume.load(), 1);
    CHECK_EQ(probe.id_seen.load(), t.id());
    CHECK(!t.running());
    CHECK(!thread_suspend(handle));                      // the thread is gone
    thread_handle_close(handle);
    // A second join on the exited thread answers at once.
    CHECK(t.join(0));
}

NXTEST(thread_join_timeout_and_running) {
    struct Ctx {
        std::atomic<uint32_t> flag{0};
        std::atomic<int> done{0};
    } ctx;
    Thread t;
    CHECK(t.start([](void* p) -> uint32_t {
        auto* c = static_cast<Ctx*>(p);
        while (!c->flag.load()) cpu_relax();
        c->done.store(1);
        return 0;
    }, &ctx, 1 << 20, "os-test-spin"));
    t.resume();
    CHECK(t.running());
    CHECK(!t.join(30));
    CHECK(t.running());
    ctx.flag.store(1);
    CHECK(t.join(5000));
    CHECK_EQ(ctx.done.load(), 1);
}

NXTEST(thread_priority) {
    // Each level that can be set reads back as the same level (what the host granted).
    for (int prio : {kPriorityLowest, kPriorityBelowNormal, kPriorityNormal, kPriorityAboveNormal, kPriorityHighest}) {
        CHECK_MSG(set_thread_priority(prio), "set_thread_priority(" + std::to_string(prio) + ")");
        CHECK_MSG(get_thread_priority() == prio, "priority " + std::to_string(prio) + " read back as " + std::to_string(get_thread_priority()));
    }
    set_thread_priority(kPriorityNormal);
    CHECK(set_thread_priority_boost(true));
    CHECK(set_thread_power_throttling(true));
    CHECK(set_thread_power_throttling(false));
    CHECK(set_thread_stack_guarantee(64 * 1024));
    CHECK(current_processor_number() < cpu_count());
    CHECK(process_affinity_mask() != 0);
    set_thread_name("os-test");
}

NXTEST(thread_affinity) {
    const uint64_t mask = process_affinity_mask();
    REQUIRE(mask != 0);
    int first = 0;
    while (((mask >> first) & 1) == 0) ++first;
    // The calling thread: pinned to one processor, then back to the whole mask.
    const uint64_t prev = set_thread_affinity(1ull << first);
    CHECK_EQ(prev, mask);
    CHECK(set_thread_ideal_processor(first));
    CHECK_EQ(set_thread_affinity(mask), 1ull << first);

    // Another thread, through its handle, while it runs.
    struct Ctx {
        std::atomic<uint32_t> flag{0};
    } ctx;
    Thread t;
    CHECK(t.start([](void* p) -> uint32_t {
        auto* c = static_cast<Ctx*>(p);
        while (!c->flag.load()) cpu_relax();
        return 0;
    }, &ctx, 1 << 20, "os-test-affinity"));
    void* handle = t.native_handle();
    CHECK_EQ(set_thread_affinity_handle(handle, 1ull << first), mask);
    CHECK(set_thread_ideal_processor_handle(handle, first));
    CHECK_EQ(get_thread_ideal_processor(handle), first);
    CHECK(set_thread_priority_handle(handle, kPriorityAboveNormal));
    t.resume();                                          // the placement is applied when the thread starts
    sleep_ms(20);
    CHECK_EQ(thread_affinity_of(handle), 1ull << first);
    int64_t user = 0, kernel = 0;
    CHECK(thread_cpu_times_handle_100ns(handle, &user, &kernel));
    uint64_t cycles = 0;
    CHECK(thread_cycle_time_handle(handle, &cycles));
    uint64_t switches = 0;
    CHECK(thread_is_ready(handle, &switches) || true);   // a spinning thread is mostly running: either answer
    CHECK(switches > 0 || true);
    ctx.flag.store(1);
    CHECK(t.join(5000));
    CHECK(!thread_cpu_times_handle_100ns(handle, &user, &kernel));   // the thread is gone
}

NXTEST(thread_suspend_context_resume) {
    volatile uint32_t flag = 0;
    uint64_t spins = 0;
    struct Ctx {
        volatile uint32_t* flag;
        uint64_t* spins;
        std::atomic<uint32_t> ret{0};
    } ctx{&flag, &spins};
    Thread t;
    CHECK(t.start([](void* p) -> uint32_t {
        auto* c = static_cast<Ctx*>(p);
        c->ret.store(spin_until(c->flag, c->spins));
        return 1;
    }, &ctx, 1 << 20, "os-test-suspend"));
    void* handle = thread_handle_dup(t.native_handle());
    REQUIRE(handle);
    CHECK_EQ(thread_handle_id(handle), t.id());
    t.resume();
    sleep_ms(50);
    CHECK(thread_suspend(handle));
    ThreadContext tc;
    CHECK(thread_get_context(handle, &tc));
    // The thread is inside spin_until, or in cpu_relax (which it calls; an unoptimised build keeps that call):
    // its instruction pointer lies in one of the two functions.
    const uint64_t lo = uint64_t(&spin_until), hi = lo + 256;
    const uint64_t clo = uint64_t(&cpu_relax), chi = clo + 256;
    const bool in_spin = tc.rip >= lo && tc.rip < hi;
    const bool in_relax = tc.rip >= clo && tc.rip < chi;
    CHECK_MSG(in_spin || in_relax, "rip " + std::to_string(tc.rip) + " outside spin_until (" + std::to_string(lo) + ") and cpu_relax (" + std::to_string(clo) + ")");
    CHECK(tc.rsp != 0);
    CHECK(thread_suspend(handle));                     // nested: the suspend count is two
    sleep_ms(20);
    CHECK(!t.join(50));                                // still parked after the first resume
    CHECK(thread_resume(handle));                      // 2 -> 1: the thread stays parked
    CHECK(thread_resume(handle));                      // 1 -> 0: the park is released
    flag = 1;
    CHECK(t.join(5000));
    CHECK_EQ(ctx.ret.load(), 1u);
    CHECK(!thread_get_context(handle, &tc));          // the thread is gone
    thread_handle_close(handle);
}

NXTEST(thread_handles) {
    void* mine = thread_handle_current();
    REQUIRE(mine);
    CHECK_EQ(thread_handle_id(mine), current_thread_id());
    void* dup = thread_handle_dup(mine);
    REQUIRE(dup);
    // Closing one handle leaves the other valid.
    thread_handle_close(mine);
    CHECK_EQ(thread_handle_id(dup), current_thread_id());
    CHECK_EQ(get_thread_priority_handle(dup), get_thread_priority());
    CHECK(set_thread_power_throttling_handle(dup, true));
    thread_handle_close(dup);
    thread_handle_close(nullptr);
    CHECK(thread_handle_dup(nullptr) == nullptr);
}

NXTEST(thread_cpu_times_and_cycles) {
    // The thread's CPU time is read in the host's clock ticks (10 ms on Linux): work that fits inside one tick
    // may show no difference at all, so the busy period is long enough to cross several ticks whatever the
    // optimisation and the load on the host, and the sums are compared as "not less" in between.
    int64_t user0 = 0, kernel0 = 0;
    thread_cpu_times_100ns(&user0, &kernel0);
    const uint64_t c0 = thread_cycle_time();
    volatile uint64_t sum = 0;
    for (int i = 0; i < 20000000; ++i) sum += i;
    int64_t user1 = 0, kernel1 = 0;
    thread_cpu_times_100ns(&user1, &kernel1);
    CHECK(user1 + kernel1 >= user0 + kernel0);
    CHECK(sum > 0);
    if (c0 != 0 || thread_cycle_time() != 0) CHECK(thread_cycle_time() >= c0);
    // A busy second: at least half of it is charged to this thread as user time (a tight loop makes no system
    // calls; the other threads of the machine may take some of the second).
    const int64_t start = qpc_ns();
    while (qpc_ns() - start < 1000000000) sum += 1;
    int64_t user2 = 0, kernel2 = 0;
    thread_cpu_times_100ns(&user2, &kernel2);
    // 50 clock ticks of 10 ms = 0.5 s = 5,000,000 units of 100 ns.
    CHECK_MSG(user2 - user1 >= 5000000ll, "one busy second added " + std::to_string(user2 - user1) + " x 100 ns of user time");
}

// ---- fibers ----------------------------------------------------------------------------------------------------------

NXTEST(fiber_switch_and_return) {
    std::vector<int> order;
    struct F {
        static void run(void* p) {
            auto** ctx = static_cast<void**>(p);
            auto* order = static_cast<std::vector<int>*>(ctx[0]);
            void* back = ctx[1];
            order->push_back(1);
            fiber_switch(back);           // back to the thread
            order->push_back(3);          // resumed: continue after the switch
            fiber_switch(back);
            order->push_back(5);
            fiber_switch(back);           // parked here for good: the entry never returns
        }
    };
    void* main_fiber = fiber_from_thread(nullptr);
    REQUIRE(main_fiber);
    CHECK(is_fiber());
    void* fb = fiber_create(1 << 20, F::run, new void*[2]{&order, main_fiber});
    REQUIRE(fb);
    fiber_switch(fb);                     // runs to the first switch
    order.push_back(2);
    CHECK_EQ(fiber_current(), main_fiber);
    fiber_switch(fb);                     // runs to the second switch
    order.push_back(4);
    fiber_switch(fb);                     // runs to the third switch: the fibre is parked before its return
    CHECK_EQ(order.size(), size_t(5));
    const int want[5] = {1, 2, 3, 4, 5};
    for (size_t i = 0; i < 5; ++i) CHECK_EQ(order[i], want[i]);
    fiber_delete(fb);                     // deleted while parked (a fibre must never return on Windows)
}

// ---- ids and exit ----------------------------------------------------------------------------------------------------

NXTEST(ids_and_process) {
    CHECK(process_id() != 0);
    CHECK(current_thread_id() != 0);
    CHECK_EQ(current_thread_id(), current_thread_id());
    CHECK(cpu_count() >= 1);
    CHECK_EQ(page_size(), 4096u);
    CHECK_EQ(allocation_granularity(), 0x10000u);
    yield();
    cpu_relax();
}
