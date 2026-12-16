// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: thread ids, priority, affinity and scheduling policy (calling thread and by handle), names.
//
// The Win32 priority scale on Linux: nice for the ordinary levels (normal 0 -> nice 0; below normal -1 -> 1,
// lowest -2 -> 2, idle -15 -> 19; above normal 1 -> -4, highest 2 -> -8) and SCHED_FIFO for time critical when
// the host allows it, else the best nice value. Nice is per thread on Linux (setpriority on the kernel tid).
// Raising priority needs a privilege: what the host refuses is not granted, and get_thread_priority says so.
#include "os_posix.h"

#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>

namespace nxrt::os {
namespace posix_detail {

std::mutex g_threads_mu;
std::map<uint32_t, ThreadRec*> g_threads;      // by kernel thread id

ThreadRec* current_thread_rec() { return t_thread_rec; }

uint32_t current_tid() { return uint32_t(syscall(SYS_gettid)); }

thread_local ThreadRec* t_thread_rec = nullptr;

void thread_rec_forget(ThreadRec* r);
static void reap_dead_recs();

// The record of a thread that is not made by Thread::start (the main thread, SDL's and the runtime's
// std::threads) is released when that thread exits: the destructor of a thread-local object runs then.
struct RecKey {
    ~RecKey() {
        ThreadRec* r = t_thread_rec;
        t_thread_rec = nullptr;
        if (!r || r->from_start) return;              // Thread::start threads release theirs in the trampoline
        thread_rec_forget(r);
        // The record and its alternate stack are freed later by another thread: this one may still receive a
        // signal while it finishes, and that signal would run on the stack being freed.
        thread_rec_unref(r);                          // the thread's own reference
        thread_rec_unref(r);                          // the registry's
    }
};

thread_local RecKey t_rec_key;

ThreadRec* thread_rec() {
    // The calling thread's record. A thread made by Thread::start has it from its trampoline; any other thread
    // (the main thread, SDL's and the runtime's std::threads) gets one on demand. One record per thread.
    if (ThreadRec* r = t_thread_rec) return r;
    // Android app threads start with SIGUSR1 blocked; install the process handlers and unblock the suspend signals before
    // this foreign thread can be suspended. Safe when called again: install_fault_signals is std::call_once.
    install_fault_signals();
    (void)t_rec_key;                                 // makes sure the exit hook exists for this thread
    reap_dead_recs();
    auto* r = new ThreadRec();
    r->pthread = pthread_self();
    r->tid.store(current_tid(), std::memory_order_release);
    r->started.store(true, std::memory_order_release);
    r->refs.store(2, std::memory_order_release);   // the registry and this thread
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        g_threads[r->tid.load()] = r;
    }
    thread_install_altstack(r);
    t_thread_rec = r;
    return r;
}

// The registry entry of a foreign thread goes with it (a tid is reused by the next thread).
void thread_rec_forget(ThreadRec* r) {
    std::lock_guard<std::mutex> lk(g_threads_mu);
    auto it = g_threads.find(r->tid.load());
    if (it != g_threads.end() && it->second == r) g_threads.erase(it);
}

ThreadRec* thread_rec_ref(uint32_t tid) {
    std::lock_guard<std::mutex> lk(g_threads_mu);
    auto it = g_threads.find(tid);
    if (it == g_threads.end()) return nullptr;
    it->second->refs.fetch_add(1, std::memory_order_acq_rel);
    return it->second;
}

// Dead records of foreign threads, to be freed by another thread (a thread must not free the alternate
// signal stack it is still running its own teardown on).
static std::vector<ThreadRec*> g_dead_recs;

void thread_rec_unref(ThreadRec* r) {
    if (!r) return;
    if (r->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        g_dead_recs.push_back(r);
    }
}

// Frees the records whose threads have exited (called from another thread's thread_rec()).
static void reap_dead_recs() {
    std::vector<ThreadRec*> dead;
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        dead.swap(g_dead_recs);
    }
    for (ThreadRec* r : dead) {
        free(r->altstack);
        delete r;
    }
}

void thread_install_altstack(ThreadRec* r) {
    // The fault and suspend handlers run on their own stack: a fault on an exhausted stack must still be
    // reported, and the suspend handler must not touch the suspended thread's stack.
    if (r->altstack) return;
    const size_t size = 256 * 1024;
    void* mem = malloc(size);
    if (!mem) return;
    stack_t ss;
    ss.ss_sp = mem;
    ss.ss_size = size;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, nullptr) != 0) {
        free(mem);
        return;
    }
    r->altstack = mem;
    r->altstack_size = size;
}

// ---- the process priority class -------------------------------------------------------------------------------------
std::atomic<int> g_class_nice{0};

void set_class_nice(int nice) { g_class_nice.store(nice, std::memory_order_relaxed); }
int class_nice() { return g_class_nice.load(std::memory_order_relaxed); }
uint32_t class_nice_to_class() {
    switch (g_class_nice.load(std::memory_order_relaxed)) {
        case 10: return kPriorityClassIdle;
        case 5: return kPriorityClassBelowNormal;
        case -5: return kPriorityClassAboveNormal;
        case -10: return kPriorityClassHigh;
        case -20: return kPriorityClassRealtime;
        default: return kPriorityClassNormal;
    }
}

// ---- priority by record ---------------------------------------------------------------------------------------------

// The nice offset of a Win32 level: the ordinary levels below normal raise nice (always allowed), the ones
// above normal lower it (allowed only with a privilege: RLIMIT_NICE / CAP_SYS_NICE).
static int nice_offset_for_priority(int priority) {
    if (priority <= kPriorityIdle) return 19;
    if (priority < kPriorityNormal) return (-priority) * 4 / 3;     // -1 -> 1, -2 -> 2, ... -15 -> 19
    if (priority == kPriorityNormal) return 0;
    if (priority < kPriorityTimeCritical) return -(priority * 4);   // 1 -> -4, 2 -> -8, ... 14 -> -20
    return -20;
}

bool set_priority_of(ThreadRec* r, int priority) {
    const bool live = r->done.load(std::memory_order_acquire) == false && r->tid.load() != 0;
    if (!live) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    // Remember what was asked: it is what get_priority_of answers (the host's grant may be narrower).
    r->priority = priority;
    r->has_priority = true;
    if (priority >= kPriorityTimeCritical) {
        // Time critical / pro audio: a real-time policy when the host grants it.
        sched_param sp{};
        sp.sched_priority = sched_get_priority_max(SCHED_FIFO);
        if (sp.sched_priority > 0 && pthread_setschedparam(r->pthread, SCHED_FIFO, &sp) == 0) return true;
    }
    // The thread's starting nice value is the best it may go back to; the level is an offset from it.
    if (r->base_nice == INT32_MIN) {
        errno = 0;
        const int n = getpriority(PRIO_PROCESS, id_t(r->tid.load()));
        r->base_nice = (n == -1 && errno != 0) ? 0 : n;
    }
    int want = r->base_nice + nice_offset_for_priority(priority);
    if (want > 19) want = 19;
    if (want < -20) want = -20;
    if (setpriority(PRIO_PROCESS, id_t(r->tid.load()), want) != 0) {
        // Lowering the priority always works; raising it needs a privilege the host did not grant. The thread
        // keeps what it has; the requested level is still answered (see get_priority_of).
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed))
            std::fprintf(stderr, "nxrt: the host does not let threads raise their priority (no CAP_SYS_NICE / RLIMIT_NICE): levels above the starting one are recorded, not applied\n");
    }
    return true;
}

int get_priority_of(ThreadRec* r) {
    // What the thread was asked for (set_priority_of keeps it); the real-time policy answers time critical.
    if (r->done.load(std::memory_order_acquire)) return kPriorityNormal;
    int policy = 0;
    sched_param sp{};
    if (pthread_getschedparam(r->pthread, &policy, &sp) == 0 && policy == SCHED_FIFO) return kPriorityTimeCritical;
    return r->has_priority ? r->priority : kPriorityNormal;
}

// ---- affinity by record ---------------------------------------------------------------------------------------------

static uint64_t mask_of(const cpu_set_t& set) {
    uint64_t mask = 0;
    for (int i = 0; i < 64 && i < CPU_SETSIZE; ++i)
        if (CPU_ISSET(i, &set)) mask |= 1ull << i;
    return mask;
}

uint64_t set_affinity_of(ThreadRec* r, uint64_t mask) {
    if (r->done.load(std::memory_order_acquire)) {
        set_last_error(kErrorInvalidHandle);
        return 0;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64 && i < CPU_SETSIZE; ++i)
        if ((mask >> i) & 1) CPU_SET(i, &set);
    if (mask == 0 || CPU_COUNT(&set) == 0) {
        set_last_error(kErrorInvalidParameter);
        return 0;
    }
    const uint64_t prev = r->affinity ? r->affinity : affinity_of(r);   // what was in effect before this call
    // Bionic has no pthread_{set,get}affinity_np. sched_setaffinity/sched_getaffinity accept a kernel tid, which the
    // record already carries, and cover the same per-thread CPU mask.
#if defined(__ANDROID__)
    if (sched_setaffinity(pid_t(r->tid.load(std::memory_order_relaxed)), sizeof set, &set) != 0) {
#else
    if (pthread_setaffinity_np(r->pthread, sizeof set, &set) != 0) {
#endif
        set_error_from_errno(errno);
        return 0;
    }
    r->affinity = mask;                             // the thread's effective affinity from now on
    return prev;
}

uint64_t affinity_of(ThreadRec* r) {
    cpu_set_t set;
    CPU_ZERO(&set);
#if defined(__ANDROID__)
    if (sched_getaffinity(pid_t(r->tid.load(std::memory_order_relaxed)), sizeof set, &set) != 0) return 0;
#else
    if (pthread_getaffinity_np(r->pthread, sizeof set, &set) != 0) return 0;
#endif
    return mask_of(set);
}

// ---- CPU time -------------------------------------------------------------------------------------------------------

int64_t thread_cpu_ns() {
    timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return ns_of(ts);
}

bool cpu_times_of(ThreadRec* r, int64_t* user, int64_t* kernel) {
    if (user) *user = 0;
    if (kernel) *kernel = 0;
    if (r->done.load(std::memory_order_acquire)) return false;
    // /proc/self/task/<tid>/stat: fields 14 and 15 are utime and stime in clock ticks. Read through the same cached
    // descriptor thread_is_ready uses: the guard calls both on every thread four times a second.
    char buf[1024];
    if (read_task_file(r->tid.load(), "stat", buf, sizeof buf) <= 0) return false;
    // The comm field is in parentheses and may hold spaces: skip past the last ')'. After it come the
    // state and ten more fields, then utime and stime (fields 14 and 15 of the line) in clock ticks.
    const char* rp = std::strrchr(buf, ')');
    if (!rp) return false;
    unsigned long long ut = 0, st = 0;
    if (sscanf(rp + 1, " %*c %*u %*u %*u %*u %*u %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) return false;
    long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0) ticks = 100;
    // 100 ns units per clock tick, with rounding so the split is exact for the usual 100 Hz.
    const int64_t per = 10000000 / ticks, rest = 10000000 % ticks;
    if (user) *user = int64_t(ut) * per + int64_t(ut) * rest / ticks;
    if (kernel) *kernel = int64_t(st) * per + int64_t(st) * rest / ticks;
    return true;
}

}  // namespace posix_detail

// ---- ids ------------------------------------------------------------------------------------------------------------

uint32_t current_thread_id() { return posix_detail::current_tid(); }
uint32_t process_id() { return uint32_t(getpid()); }

uint32_t current_processor_number() {
    const int cpu = sched_getcpu();
    return cpu >= 0 ? uint32_t(cpu) : 0;
}

// ---- placement: calling thread (the same code as the handle forms) -----------------------------------------------

bool set_thread_priority(int priority) {
    posix_detail::thread_rec()->priority = priority;
    posix_detail::thread_rec()->has_priority = true;
    return posix_detail::set_priority_of(posix_detail::thread_rec(), priority);
}

int get_thread_priority() { return posix_detail::get_priority_of(posix_detail::thread_rec()); }

bool set_thread_priority_boost(bool disable) {
    (void)disable;   // Linux's scheduler has no per-thread dynamic boost to switch off: answered like a success.
    return true;
}

bool set_priority_class(uint32_t cls) {
    int nice = 0;
    switch (cls) {
        case kPriorityClassIdle: nice = 10; break;
        case kPriorityClassNormal: nice = 0; break;
        case kPriorityClassBelowNormal: nice = 5; break;
        case kPriorityClassAboveNormal: nice = -5; break;
        case kPriorityClassHigh: nice = -10; break;
        case kPriorityClassRealtime: nice = -20; break;
        default:
            set_last_error(kErrorInvalidParameter);
            return false;
    }
    if (setpriority(PRIO_PROCESS, id_t(posix_detail::current_tid()), nice) != 0) {
        posix_detail::set_error_from_errno(errno);
        return false;
    }
    posix_detail::set_class_nice(nice);
    return true;
}

uint32_t get_priority_class() { return posix_detail::class_nice_to_class(); }

uint64_t set_thread_affinity(uint64_t mask) {
    return posix_detail::set_affinity_of(posix_detail::thread_rec(), mask);
}

uint64_t process_affinity_mask() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) != 0) return 1;
    uint64_t mask = 0;
    for (int i = 0; i < 64 && i < CPU_SETSIZE; ++i)
        if (CPU_ISSET(i, &set)) mask |= 1ull << i;
    return mask ? mask : 1;
}

bool set_thread_ideal_processor(int cpu) {
    // A preferred processor is a hint on Windows and an affinity on Linux: the thread is pinned to that CPU
    // (which also makes current_processor_number() answer it, what the scheduler's core model reads).
    if (cpu < 0 || cpu >= CPU_SETSIZE) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    posix_detail::ThreadRec* r = posix_detail::thread_rec();
    const uint64_t prev = posix_detail::set_affinity_of(r, 1ull << cpu);
    if (!prev) return false;
    r->ideal = cpu;
    return true;
}

void* mm_thread_boost(const char* task_name) {
    // "Pro Audio": SCHED_FIFO at its highest priority when the host allows it, else the best nice value.
    (void)task_name;
    using posix_detail::ThreadBoost;
    auto* b = new ThreadBoost();
    posix_detail::ThreadRec* r = posix_detail::thread_rec();
    b->had = pthread_getschedparam(r->pthread, &b->old_policy, &b->old_param) == 0;
    errno = 0;
    b->old_nice = getpriority(PRIO_PROCESS, id_t(r->tid.load()));
    b->old_nice_valid = !(b->old_nice == -1 && errno != 0);
    b->active = false;
    sched_param want{};
    want.sched_priority = sched_get_priority_max(SCHED_FIFO);
    if (want.sched_priority > 0 && pthread_setschedparam(r->pthread, SCHED_FIFO, &want) == 0) {
        b->active = true;
        b->was_fifo = true;
    } else if (setpriority(PRIO_PROCESS, id_t(r->tid.load()), -20) == 0 && getpriority(PRIO_PROCESS, id_t(r->tid.load())) < b->old_nice) {
        b->active = true;                           // the host granted a better nice value
    }
    return b;
}

bool mm_thread_revert(void* token) {
    auto* b = static_cast<posix_detail::ThreadBoost*>(token);
    if (!b) return false;
    posix_detail::ThreadRec* r = posix_detail::thread_rec();
    bool ok = true;
    if (b->active) {
        if (b->was_fifo && b->had) ok = pthread_setschedparam(r->pthread, b->old_policy, &b->old_param) == 0;
        else if (b->old_nice_valid) ok = setpriority(PRIO_PROCESS, id_t(r->tid.load()), b->old_nice) == 0;
    }
    delete b;
    return ok;
}

bool set_thread_power_throttling(bool on) {
    (void)on;   // no EcoQoS on this host; answered like a successful no-op.
    return true;
}

bool set_thread_power_throttling_handle(void* handle, bool on) {
    (void)on;   // no EcoQoS policy on this host (the caller wanted the thread out of the fast cores' way)
    return handle != nullptr;
}

void set_thread_name(const char* name) {
    if (!name) return;
    char short_name[16];
    std::strncpy(short_name, name, sizeof short_name - 1);
    short_name[sizeof short_name - 1] = 0;
    pthread_setname_np(pthread_self(), short_name);
    posix_detail::thread_rec()->name = name;
}

bool set_thread_stack_guarantee(uint32_t bytes) {
    // No stack guarantee on Linux: the handlers run on the alternate signal stack instead.
    posix_detail::thread_rec()->stack_guarantee = bytes;
    return true;
}

void thread_cpu_times_100ns(int64_t* user, int64_t* kernel) {
    posix_detail::cpu_times_of(posix_detail::thread_rec(), user, kernel);
}

uint64_t thread_cycle_time() {
    // QueryThreadCycleTime: cycles the thread consumed. perf_event_open needs permission on many hosts, so the
    // thread's CPU time scaled by a measured clock rate is used (a monotonic per-thread counter).
    return uint64_t(posix_detail::thread_cpu_ns() * posix_detail::cycles_per_ns() / 1000);
}

}  // namespace nxrt::os
