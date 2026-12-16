// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: thread lifecycle. Thread::start (suspended, then resumed), join, detach, and the thread
// handles (thread_handle_current / thread_handle_dup / thread_handle_close).
#include "os_posix.h"

#include <sched.h>
#include <unistd.h>

#include <fcntl.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace nxrt::os {
namespace posix_detail {

namespace {
// One descriptor and one recent copy per (thread, file). Threads come and go, so the table is bounded and dropped in full
// when it fills: a stale tid costs one failed read and is re-opened only if that tid is ever seen again.
struct TaskFds { int stat_fd = -1; int status_fd = -1; };
struct CachedRead {
    char buf[4096];
    ssize_t n = -1;
    int64_t at_ns = 0;
};
struct TaskCache {
    TaskFds fds;
    CachedRead stat, status;
    void reset() {
        if (fds.stat_fd >= 0) ::close(fds.stat_fd);
        if (fds.status_fd >= 0) ::close(fds.status_fd);
        fds = TaskFds{};
        stat = CachedRead{};
        status = CachedRead{};
    }
};

std::mutex g_task_fds_mu;
std::map<uint32_t, TaskCache> g_task_fds;
constexpr size_t kMaxCachedThreads = 512;

// The guard asks for the same thread twice in one poll: thread_is_ready (scheduler state) and then its CPU time, both from
// /proc/self/task/<tid>/stat. Formatting that line is `do_task_stat` in the kernel, which was 19% of the process's samples
// once the descriptors were cached, so a read within kReuseNs of the previous one is served from the copy: those values
// change at CLK_TCK (10 ms) granularity, so a few milliseconds of staleness is below what the file can show.
constexpr int64_t kReuseNs = 4'000'000;

int64_t mono_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

ssize_t read_task_file(uint32_t tid, const char* leaf, char* buf, size_t cap) {
    if (!buf || cap < 2 || !tid || !leaf) return -1;
    const bool want_status = std::strcmp(leaf, "status") == 0;
    std::lock_guard<std::mutex> lk(g_task_fds_mu);
    auto it = g_task_fds.find(tid);
    if (it == g_task_fds.end()) {
        if (g_task_fds.size() >= kMaxCachedThreads) {
            for (auto& e : g_task_fds) e.second.reset();
            g_task_fds.clear();
        }
        it = g_task_fds.emplace(tid, TaskCache{}).first;
    }
    TaskCache& tc = it->second;
    CachedRead& cached = want_status ? tc.status : tc.stat;
    int& fd = want_status ? tc.fds.status_fd : tc.fds.stat_fd;
    const int64_t now = mono_ns();
    if (cached.n > 0 && now - cached.at_ns < kReuseNs) {   // same poll, same file: reuse the copy
        const size_t copy = std::min<size_t>(static_cast<size_t>(cached.n), cap - 1);
        std::memcpy(buf, cached.buf, copy);
        buf[copy] = 0;
        return static_cast<ssize_t>(copy);
    }
    if (fd < 0) {
        char path[96];
        std::snprintf(path, sizeof path, "/proc/self/task/%u/%s", tid, leaf);
        fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            g_task_fds.erase(it);
            return -1;
        }
    }
    ssize_t n;
    do {
        n = ::pread(fd, cached.buf, sizeof cached.buf - 1, 0);
        if (n < 0 && errno == ESPIPE) {   // not seekable: rewind and read instead
            if (::lseek(fd, 0, SEEK_SET) < 0) break;
            do {
                n = ::read(fd, cached.buf, sizeof cached.buf - 1);
            } while (n < 0 && errno == EINTR);
            break;
        }
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {   // the thread is gone, or the file cannot be read: drop it so a reused tid starts clean
        tc.reset();
        g_task_fds.erase(it);
        return -1;
    }
    cached.buf[n] = 0;
    cached.n = n;
    cached.at_ns = now;
    const size_t copy = std::min<size_t>(static_cast<size_t>(n), cap - 1);
    std::memcpy(buf, cached.buf, copy);
    buf[copy] = 0;
    return static_cast<ssize_t>(copy);
}

std::mutex g_thread_handles_mu;
std::set<void*> g_thread_handles;
std::mutex g_thread_waitable_mu;

ThreadHandle* handle_of(ThreadRec* r) {
    if (!r) return nullptr;
    r->refs.fetch_add(1, std::memory_order_acq_rel);
    auto* h = new ThreadHandle();
    h->rec = r;
    {
        std::lock_guard<std::mutex> lk(g_thread_handles_mu);
        g_thread_handles.insert(h);
    }
    return h;
}

void handle_free(ThreadHandle* h) {
    {
        std::lock_guard<std::mutex> lk(g_thread_handles_mu);
        g_thread_handles.erase(h);
    }
    thread_rec_unref(h->rec);
    pthread_mutex_destroy(&h->gate_mu);
    pthread_cond_destroy(&h->gate_cv);
    delete h;
}

ThreadRec* thread_rec_ref_by_handle(void* handle) {
    auto* h = static_cast<ThreadHandle*>(handle);
    return h ? h->rec : nullptr;
}

thread_local sigjmp_buf* t_exit_jmp = nullptr;

sigjmp_buf*& current_thread_exit_jmp() { return t_exit_jmp; }

// ---- the trampoline -----------------------------------------------------------------------------------------------

// The thread of Thread::start. The handle block carries the start parameters and the gate.
// The exit of a thread made by Thread::start: whether its function returned or it called exit_thread
// (pthread_exit), this runs (it is a pthread cleanup handler). The mutexes it still owns are abandoned, the
// record says done, and its exit signal is given: a join() or a wait on its handle returns from then on.
void thread_exit_cleanup(void* p) {
    ThreadHandle* h = static_cast<ThreadHandle*>(p);
    ThreadRec* r = h->rec;
    mutex_owned_abandon(r);
    r->done.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        auto it = g_threads.find(r->tid.load());
        if (it != g_threads.end() && it->second == r) g_threads.erase(it);
    }
    Waitable* w = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_thread_waitable_mu);
        w = r->waitable;
        r->waitable = nullptr;                          // the exit signal was given: handles only see "done"
    }
    if (w) {
        pthread_mutex_lock(&w->mu);
        w->thread_done = true;
        efd_hint(w->efd);
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
        waitable_unref(w);                              // the thread's reference
    }
    thread_rec_unref(r);                                // the trampoline's reference
    t_thread_rec = nullptr;
}

void* thread_trampoline(void* p) {
    ThreadHandle* h = static_cast<ThreadHandle*>(p);
    h->refs.fetch_add(1, std::memory_order_acq_rel);   // the gate block stays while the thread is in it
    ThreadRec* r = h->rec;
    Thread::Fn fn = h->fn;
    void* arg = h->arg;
    t_thread_rec = r;
    install_fault_signals();   // handlers are process-wide; unblock SIGUSR1/SIGUSR2 inherited from the creator
    r->pthread = pthread_self();
    r->tid.store(current_tid(), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        g_threads[r->tid.load()] = r;
    }
    thread_install_altstack(r);
    if (!r->name.empty()) set_thread_name(r->name.c_str());
    // Start suspended: report the id, then wait until resume() opens the gate.
    pthread_mutex_lock(&h->gate_mu);
    h->tid_known = true;
    pthread_cond_broadcast(&h->gate_cv);
    while (!h->released) pthread_cond_wait(&h->gate_cv, &h->gate_mu);
    pthread_mutex_unlock(&h->gate_mu);
    if (h->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) handle_free(h);
    // The placement asked for before the resume is applied here, on the thread itself. The affinity wins over the ideal processor: an
    // ideal is only a preference the host puts into effect as an affinity of that one processor here, so letting it win pinned every
    // thread placed before it started - which is every guest thread - to the ideal and dropped the pool (soft was strict on Linux).
    if (r->affinity) set_affinity_of(r, r->affinity);
    else if (r->ideal >= 0) set_affinity_of(r, 1ull << r->ideal);
    if (r->has_priority) set_priority_of(r, r->priority);
    r->started.store(true, std::memory_order_release);
    // The exit bookkeeping runs whether the function returns or the thread calls exit_thread() from inside it.
    // Jumping back here with siglongjmp instead of calling pthread_exit avoids glibc's _Unwind_ForcedUnwind
    // colliding with zig's static libunwind (which jumped to 0x0 on guest svcExitThread).
    pthread_cleanup_push(thread_exit_cleanup, h);
    sigjmp_buf exit_jb;
    t_exit_jmp = &exit_jb;
    if (sigsetjmp(exit_jb, 0) == 0) {
        uint32_t ret = 0;
        if (fn) ret = fn(arg);
        r->ret = ret;
    }
    t_exit_jmp = nullptr;
    pthread_cleanup_pop(1);
    return nullptr;
}

}  // namespace posix_detail

// ---- Thread ---------------------------------------------------------------------------------------------------------

Thread::~Thread() {
    // The destructor does not wait (the runtime joins explicitly); a running thread keeps its record alive.
    if (handle_) thread_handle_close(handle_);
}

bool Thread::start(Fn fn, void* arg, size_t stack_bytes, const char* name) {
    using namespace posix_detail;
    if (handle_) return false;
    install_fault_signals();   // the suspend protocol's signals: a thread must never die of a stray one
    if (stack_bytes < 256 * 1024) stack_bytes = 256 * 1024;   // PTHREAD_STACK_MIN, the alternate stack is separate
    auto* r = new ThreadRec();
    if (name) r->name = name;
    r->from_start = true;
    r->refs.store(1, std::memory_order_release);              // the trampoline's (handle_of adds the handle's)
    Waitable* w = waitable_new(Waitable::Kind::Thread);
    if (!w) {
        delete r;
        set_last_error(kErrorNotEnoughMemory);
        return false;
    }
    r->waitable = w;
    auto* h = handle_of(r);                                    // the creator's handle
    h->fn = fn;
    h->arg = arg;
    h->is_thread_object = true;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_bytes);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t pt;
    const int rc = pthread_create(&pt, &attr, thread_trampoline, h);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        waitable_unref(w);
        r->refs.store(0, std::memory_order_release);   // no trampoline: handle_free's unref frees the record
        handle_free(h);
        set_error_from_errno(rc);
        return false;
    }
    // The id is the kernel thread id, which only the new thread knows: it reports it before it waits on the gate.
    pthread_mutex_lock(&h->gate_mu);
    while (!h->tid_known) pthread_cond_wait(&h->gate_cv, &h->gate_mu);
    pthread_mutex_unlock(&h->gate_mu);
    handle_ = h;
    id_ = r->tid.load();
    return true;
}

void Thread::resume() {
    if (!handle_) return;
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle_);
    pthread_mutex_lock(&h->gate_mu);
    h->released = true;
    pthread_cond_broadcast(&h->gate_cv);
    pthread_mutex_unlock(&h->gate_mu);
}

bool Thread::join(uint32_t timeout_ms) {
    if (!handle_) return true;
    return wait_one(handle_, timeout_ms) == WaitResult::Signaled;
}

bool Thread::running() {
    if (!handle_) return false;
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle_);
    return h->rec && !h->rec->done.load(std::memory_order_acquire);
}

void Thread::detach() {
    if (!handle_) return;
    thread_handle_close(handle_);
    handle_ = nullptr;
    id_ = 0;
}

// ---- thread handles ------------------------------------------------------------------------------------------------

// DuplicateHandle(GetCurrentThread()): works on every thread of the process, also one the platform layer did
// not make (its record is created on demand here).
void* thread_handle_current() { return posix_detail::handle_of(posix_detail::thread_rec()); }

void* thread_handle_dup(void* handle) {
    if (!handle) return nullptr;
    // A second, independently closable reference to the same thread.
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    return posix_detail::handle_of(h->rec);
}

void thread_handle_close(void* handle) {
    if (!handle) return;
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    if (!posix_detail::is_thread_handle(handle)) return;
    if (h->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) posix_detail::handle_free(h);
}

uint32_t thread_handle_id(void* handle) {
    if (!handle) return 0;
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    return h->rec->tid.load();
}

// ---- placement of another thread -----------------------------------------------------------------------------------

bool set_thread_priority_handle(void* handle, int priority) {
    if (!handle) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    h->rec->priority = priority;
    h->rec->has_priority = true;                        // applied at start when the thread is still gated
    if (!h->rec->started.load(std::memory_order_acquire)) return true;
    return posix_detail::set_priority_of(h->rec, priority);
}

int get_thread_priority_handle(void* handle) {
    if (!handle) return kPriorityNormal;
    return posix_detail::get_priority_of(static_cast<posix_detail::ThreadHandle*>(handle)->rec);
}

bool set_thread_priority_boost_handle(void* handle, bool disable) {
    if (!handle) return false;
    (void)disable;   // no per-thread dynamic boost on this host: answered like a success
    return true;
}

uint64_t set_thread_affinity_handle(void* handle, uint64_t mask) {
    if (!handle) return 0;
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    posix_detail::ThreadRec* r = h->rec;
    if (!r->started.load(std::memory_order_acquire)) {
        // The thread has not run yet: the mask is applied when it starts. Answer what was in effect so far
        // (the process mask for a thread that was never placed), and remember the new one as its affinity.
        const uint64_t prev = r->affinity ? r->affinity : process_affinity_mask();
        r->affinity = mask;
        return prev;
    }
    return posix_detail::set_affinity_of(r, mask);
}

bool set_thread_ideal_processor_handle(void* handle, int cpu) {
    if (!handle || cpu < 0 || cpu >= CPU_SETSIZE) {
        set_last_error(kErrorInvalidParameter);
        return false;
    }
    auto* h = static_cast<posix_detail::ThreadHandle*>(handle);
    h->rec->ideal = cpu;
    if (!h->rec->started.load(std::memory_order_acquire)) return true;
    return posix_detail::set_affinity_of(h->rec, 1ull << cpu) != 0;
}

int get_thread_ideal_processor(void* handle) {
    if (!handle) return -1;
    return static_cast<posix_detail::ThreadHandle*>(handle)->rec->ideal;
}

uint64_t thread_affinity_of(void* handle) {
    if (!handle) return 0;
    posix_detail::ThreadRec* r = static_cast<posix_detail::ThreadHandle*>(handle)->rec;
    // A thread that was placed before it runs answers the mask it was given (it is applied at start); a
    // running one answers what the kernel has for it now.
    if (!r->started.load(std::memory_order_acquire)) return r->affinity ? r->affinity : posix_detail::affinity_of(r);
    return posix_detail::affinity_of(r);
}

bool thread_cpu_times_handle_100ns(void* handle, int64_t* user, int64_t* kernel) {
    if (!handle) return false;
    return posix_detail::cpu_times_of(static_cast<posix_detail::ThreadHandle*>(handle)->rec, user, kernel);
}

bool thread_cycle_time_handle(void* handle, uint64_t* cycles) {
    if (cycles) *cycles = 0;
    if (!handle) return false;
    int64_t user = 0, kernel = 0;
    if (!thread_cpu_times_handle_100ns(handle, &user, &kernel)) return false;
    if (cycles) *cycles = uint64_t((user + kernel) * 100 * posix_detail::cycles_per_ns());
    return true;
}

// ---- scheduler state (the starvation guard) --------------------------------------------------------------------

// Linux reports 'R' for a thread that is running AND for one that is merely runnable: the state alone cannot
// tell a starved thread from a busy one. This answers "runnable" (state 'R') and the thread's context switches
// (voluntary + non-voluntary); the caller tells the two apart by comparing over time: a thread that is really
// starved stays 'R' while neither its context-switch count nor its CPU time advances.
bool thread_is_ready(void* handle, uint64_t* context_switches) {
    if (context_switches) *context_switches = 0;
    if (!handle || !posix_detail::is_thread_handle(handle)) return false;
    posix_detail::ThreadRec* r = static_cast<posix_detail::ThreadHandle*>(handle)->rec;
    const uint32_t tid = r->tid.load();
    if (!tid || r->done.load(std::memory_order_acquire)) return false;
    // The scheduler state: field 3 of /proc/<pid>/task/<tid>/stat, after the "(comm)" field.
    bool ready = false;
    bool have_state = false;
    {
        char buf[1024];
        if (posix_detail::read_task_file(tid, "stat", buf, sizeof buf) > 0) {
            if (const char* rp = std::strrchr(buf, ')')) {
                char state = 0;
                if (sscanf(rp + 1, " %c", &state) == 1) {
                    have_state = true;
                    ready = state == 'R';           // runnable (running or ready to run)
                }
            }
        }
    }
    // The context switches: /proc/<pid>/task/<tid>/status.
    unsigned long long voluntary = 0, nonvoluntary = 0;
    {
        char buf[4096];
        if (posix_detail::read_task_file(tid, "status", buf, sizeof buf) > 0) {
            const char* v = std::strstr(buf, "voluntary_ctxt_switches:");
            const char* nv = std::strstr(buf, "nonvoluntary_ctxt_switches:");
            if (v) sscanf(v + 24, "%llu", &voluntary);
            if (nv) sscanf(nv + 27, "%llu", &nonvoluntary);
        }
    }
    if (context_switches) *context_switches = voluntary + nonvoluntary;
    return have_state && ready;
}

}  // namespace nxrt::os
