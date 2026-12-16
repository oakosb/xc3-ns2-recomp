// SPDX-License-Identifier: GPL-3.0-or-later
// Shared internals of the Linux backend (src/os/posix/*.cpp). Not installed: everything here is in nxrt::os::posix_detail.
#pragma once

#include "nxrt/os.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace nxrt::os {

namespace posix_detail {

// ---- errors -----------------------------------------------------------------------------------------------------------
uint32_t error_from_errno(int e);
void set_error_from_errno(int e);       // set_last_error(error_from_errno(e))

// ---- time -------------------------------------------------------------------------------------------------------------
inline int64_t ns_of(const timespec& ts) { return int64_t(ts.tv_sec) * 1000000000ll + int64_t(ts.tv_nsec); }
int64_t monotonic_ns();
int64_t realtime_ns();
constexpr uint64_t kUnixEpochFiletime = 116444736000000000ull;   // 1970-01-01 in 100 ns since 1601
// Absolute CLOCK_REALTIME deadline `ns` from now (ns < 0: the "infinite" deadline).
timespec deadline_from_now(int64_t ns);

// ---- locks ----------------------------------------------------------------------------------------------------------
// pthread_rwlock_t and pthread_cond_t do not fit in the two pointers the public structs have, so the first user
// allocates the real object and publishes it in impl[0] with a compare-and-swap (os_lock.cpp).
pthread_rwlock_t* rw(RWLock* l);
// The state of a condition variable. Everything is guarded by `wait_mu`: the wakers take it to change the
// counts and signal, the waiters take it to check them, to claim a wake and to wait, so a wake can never land
// between a waiter's check and its sleep (the lost-wakeup race), and a signal wakes exactly one waiter.
//   gen      bumped by every broadcast: every waiter that registered before it leaves
//   wakes    the wake-one calls that have not been claimed yet (a woken waiter claims one)
//   waiters  the threads waiting now
// wake-one only counts when somebody is waiting (nothing is remembered for a later waiter, as on Windows).
struct CondImpl {
    pthread_cond_t cv;
    pthread_mutex_t wait_mu;
    uint64_t gen = 0;
    uint64_t wakes = 0;
    uint32_t waiters = 0;
};
CondImpl* cond_impl(CondVar* c);

// ---- waitable objects -----------------------------------------------------------------------------------------------
struct ThreadRec;
extern std::mutex g_threads_mu;
extern std::map<uint32_t, ThreadRec*> g_threads;   // live records by kernel thread id
// Every waitable (event, semaphore, mutex, timer, thread) owns an eventfd that is a wake-up hint: it reads
// non-empty whenever the object may be signalled. The truth is the state below under `mu`. A wait looks at the
// state under the lock, drains the hint, looks again and then poll(2)s the eventfd (os_wait.cpp).
struct Waitable {
    enum class Kind : uint8_t { Event, Semaphore, Mutex, Timer, Thread, Named };
    Kind kind;
    int efd = -1;                 // eventfd: non-empty while the object is signalled
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    std::atomic<int> refs{1};     // wait_close drops one; the object dies at zero
    // state, under `mu`
    bool signaled = false;
    bool manual_reset = false;    // events
    int64_t count = 0;            // semaphore count
    int64_t max_count = 0;
    pthread_t owner{};            // mutex owner (0 = unowned)
    bool owner_valid = false;
    uint64_t owner_id = 0;        // thread id of the owner (diagnostics)
    bool abandoned = false;
    uint32_t recursion = 0;       // mutexes: how many times the owner re-took it
    int64_t due_ns = 0;           // timers: absolute CLOCK_MONOTONIC deadline
    int64_t period_ns = 0;        // timers: 0 = one shot
    bool thread_done = false;     // threads: the trampoline returned
    // named objects (shared between processes through a lock file)
    int lock_fd = -1;
    std::string name;
    std::string path;                   // named objects: the lock file
    uint32_t stack_guarantee = 0;       // the last set_thread_stack_guarantee request (informational)
    explicit Waitable(Kind k) : kind(k) {}
};

Waitable* waitable_new(Waitable::Kind kind);
void waitable_unref(Waitable* w);
bool waitable_is_valid(void* handle);
// Writes 1 to an eventfd / empties it.
void efd_hint(int fd);
void efd_drain(int fd);
// Whether the object is signalled for the caller right now. `mu` held.
bool waitable_signaled_locked(Waitable* w);
// Takes the signal (auto-reset event clears, semaphore decrements, mutex is owned by the caller). `mu` held.
void waitable_take_locked(Waitable* w);
// Whether an expired timer has to be re-armed and is signalled; `now` is monotonic ns. `mu` held.
bool timer_expired_locked(Waitable* w, int64_t now);
// The deadline of a wait on these objects: the earliest armed timer's, or the caller's timeout.
int64_t wait_deadline_ns(Waitable* const* ws, size_t n, int64_t start_ns, int64_t timeout_ns);

// The process priority class (a nice value new threads start with) and the multimedia boost token.
void set_class_nice(int nice);
uint32_t class_nice_to_class();
int class_nice();
struct ThreadBoost {
    bool had = false;            // a scheduling policy was read
    bool active = false;         // the boost was applied
    bool was_fifo = false;       // the boost was the real-time policy (else a better nice value)
    int old_policy = 0;
    sched_param old_param{};
    int old_nice = 0;
    bool old_nice_valid = false;
};

// Named objects, shared between processes through a lock file (os_named.cpp).
extern std::mutex g_named_mu;
extern std::map<std::string, Waitable*> g_named;   // this process's open named objects, by leaf name
Waitable* named_open(Waitable::Kind kind, const char* name, bool* already_existed);
bool named_lock(Waitable* w, uint32_t timeout_ms);
void named_unlock(Waitable* w);
uint32_t named_owner_pid(int fd);
bool named_flag_set(Waitable* w, char value);
bool named_flag_is_set(Waitable* w);
WaitResult named_mutex_wait(Waitable* w, uint32_t timeout_ms);
bool named_mutex_release(Waitable* w);
// Unnamed mutexes: the ones the calling thread owns, released as abandoned when it exits.
void mutex_owned_add(Waitable* w);
void mutex_owned_remove(Waitable* w);
void mutex_owned_abandon(ThreadRec* r);

// ---- threads -------------------------------------------------------------------------------------------------------
constexpr int kSigSuspend = SIGUSR1;     // sent to a thread to make it suspend itself
constexpr int kSigResume = SIGUSR2;      // sent to a suspended thread to let it continue

struct ThreadRec {
    pthread_t pthread{};                // valid once the thread exists (set before the registry entry is published)
    std::atomic<uint32_t> tid{0};        // kernel thread id
    std::atomic<bool> done{false};
    std::atomic<bool> started{false};
    std::atomic<int> suspend_depth{0};   // > 0: suspended (or asked to be)
    // set by the SIGUSR1 handler: the thread is parked in sigwait on kSigResume
    std::atomic<bool> parked{false};
    std::atomic<bool> resume_ack{false};    // set when the thread has left the suspend handler
    std::atomic<bool> in_suspend_handler{false};   // the thread is inside the suspend handler (nested entries only count)
    std::atomic<bool> suspend_failed{false};
    ucontext_t context{};                // the registers at the suspension point
    // the thread is inside the fault dispatcher: never suspend it (it may hold the allocator or a handler lock)
    std::atomic<bool> in_fault{false};
    // guarded_run: the sigsetjmp buffers of the nested guarded regions of this thread
    void* guards[16] = {};               // sigjmp_buf*, outermost first
    int guard_top = 0;
    void* altstack = nullptr;            // the alternate signal stack of this thread
    size_t altstack_size = 0;
    std::string name;
    Waitable* waitable = nullptr;        // signalled when the thread exits (may be null for foreign threads)
    std::atomic<int> refs{1};
    // placement
    int ideal = -1;                      // the preferred processor (set_thread_ideal_processor)
    uint64_t affinity = 0;               // the mask last applied (0 = the default)
    uint32_t stack_guarantee = 0;        // the last set_thread_stack_guarantee request (informational)
    int priority = 0;                    // the Win32 scale value asked for (applied when the thread starts)
    bool has_priority = false;
    int base_nice = INT32_MIN;           // the thread's starting nice value (its ceiling), read on first use
    bool from_start = false;             // made by Thread::start (the trampoline owns its lifetime)
    uint32_t ret = 0;                    // the thread function's return value, or the exit_thread code
};
// What the outside holds (thread_handle_current / thread_handle_dup / Thread::native_handle): a reference to the
// thread's record. Closing one handle leaves the others valid.
struct ThreadHandle {
    ThreadRec* rec = nullptr;            // the thread's record (one reference per handle)
    std::atomic<int> refs{1};            // the outside references (thread_handle_close drops one)
    // The start gate of Thread::start (the creator fills fn / arg / name before the thread is made): the new
    // thread reports its kernel id and then waits here until resume() opens the gate. The handle the trampoline
    // holds keeps the block alive until the thread has left it.
    pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
    bool tid_known = false;
    bool released = false;
    Thread::Fn fn = nullptr;
    void* arg = nullptr;
    bool is_thread_object = false;       // made by Thread::start (wait_one works on it)
};
void* thread_trampoline(void* p);
void thread_exit_cleanup(void* p);
extern thread_local ThreadRec* t_thread_rec;   // the trampoline's record (null on a thread not made by Thread::start)
ThreadRec* thread_rec();                       // the calling thread's record (created on demand)
ThreadRec* current_thread_rec();               // the record set by the trampoline, or null on a foreign thread
sigjmp_buf*& current_thread_exit_jmp();        // thread_trampoline's exit jump buffer (avoids pthread_exit forced unwind)
ThreadRec* thread_rec_ref(uint32_t tid);       // a reference to the record of a live thread, or null
ThreadRec* thread_rec_ref_by_handle(void* handle);
// The live thread handles (for wait_any: a thread handle waits on the thread's exit signal).
extern std::mutex g_thread_handles_mu;
extern std::set<void*> g_thread_handles;
extern std::mutex g_thread_waitable_mu;
bool is_thread_handle(void* h);
Waitable* resolve_waitable(void* handle);
ThreadHandle* handle_of(ThreadRec* r);       // a new handle to the record (one reference)
void handle_free(ThreadHandle* h);           // drops the handle's record reference and deletes it
void thread_rec_unref(ThreadRec* r);
void thread_install_altstack(ThreadRec* r);    // gives the thread an alternate signal stack
uint32_t current_tid();                        // gettid()
bool thread_suspend_rec(ThreadRec* r);
bool thread_resume_rec(ThreadRec* r);
// The priority of a thread by its record: the Win32 scale, applied with the thread's pthread / tid.
bool set_priority_of(ThreadRec* r, int priority);
int get_priority_of(ThreadRec* r);
uint64_t set_affinity_of(ThreadRec* r, uint64_t mask);
uint64_t affinity_of(ThreadRec* r);
bool cpu_times_of(ThreadRec* r, int64_t* user, int64_t* kernel);
// CPU time of the calling thread from clock_gettime(CLOCK_THREAD_CPUTIME_ID), in ns, and a measured CPU
// clock rate (cycles per ns) for thread_cycle_time.
int64_t thread_cpu_ns();
double cycles_per_ns();

// ---- memory --------------------------------------------------------------------------------------------------------
size_t page_size_cached();
int prot_from_win32(uint32_t protect);         // kPage* -> PROT_*
uint32_t protect_from_prot(int prot);          // PROT_* -> kPage*
// Segment table of the host mappings the backend made (reservations, commits, views). `g_mem_mu` guards it.
extern std::mutex g_mem_mu;
struct Seg {
    uint64_t size;
    uint32_t state;
    uint32_t protect;
    uint32_t type;
    uint64_t alloc_base;   // the reservation (or view) the segment belongs to
};
void mem_record(uint64_t base, uint64_t size, uint32_t state, uint32_t protect, uint32_t type, uint64_t alloc_base);
void mem_drop(uint64_t base, uint64_t size);
// Table operations for the section and write-watch code (they take g_mem_mu themselves).
void mem_commit_range(uint64_t base, uint64_t size, uint32_t protect, uint32_t type);
void mem_reserve_range(uint64_t base, uint64_t size, uint32_t type);
void mem_drop_unlocked(uint64_t base, uint64_t size);
// A copy of the segment containing `addr` (its base in *base_out); false when the table has none.
bool mem_seg_at(uint64_t addr, uint64_t* base_out, Seg* out);
// The end of the allocation that `addr` belongs to: the highest segment end of that allocation from `addr` on.
uint64_t mem_alloc_end(uint64_t addr, uint64_t alloc_base);
void mem_bump_generation();                    // the /proc snapshot cache key

// The context of the fault the calling thread is handling (fault_context): set by the dispatcher.
extern thread_local ThreadContext t_fault_context;
extern thread_local bool t_fault_context_valid;

// ---- section views (os_section.cpp) ---------------------------------------------------------------------------------
// Every view of a section: where it is mapped, which backing store (the memfd) and which part of it. A commit or
// a protection change in one view is applied to the same section offsets of every other view, as it is on
// Windows where a pagefile section is one object.
struct ViewRec {
    uint64_t base;          // where the view is mapped
    uint64_t size;
    uint64_t offset;        // the view's first offset in the section
    int section;            // the memfd descriptor
};
// The state of a section's pages, whatever view committed them: the protection of each committed range of
// offsets. A view mapped later starts with the state its offsets already have.
struct SectionRange {
    uint64_t offset;
    uint64_t size;
    int prot;               // PROT_*
};
extern std::mutex g_views_mu;
extern std::vector<ViewRec> g_views;
extern std::map<int, std::vector<SectionRange>> g_section_state;   // by section (memfd descriptor)
// Records the protection of the section offsets backing [addr, addr + size) (the view the address lies in).
void section_state_set(uint64_t addr, uint64_t size, int prot);

// ---- write watch (os_write_watch.cpp) -------------------------------------------------------------------------------
// Forgets the armed / written marks of [addr, addr + size) (the range went away or is writable again).
void drop_write_watch(uint64_t addr, uint64_t size);
// Applies `prot` to the part of every OTHER view of the same section that backs [addr, addr + size).
void section_protect_siblings(uint64_t addr, uint64_t size, int prot);

// ---- faults --------------------------------------------------------------------------------------------------------
// The per-thread fault state. The dispatcher sets `in_fault` for the duration of the handler calls.
// A registered fault handler: its list node is the token fault_handler_add returns.
struct HandlerNode {
    FaultHandler handler;
    bool linked = true;
    bool operator<(const HandlerNode& o) const { return this < &o; }
};
// The handlers in call order (an intrusive list: the token stays valid to look up until it is removed).
struct HandlerList {
    std::vector<HandlerNode*> order;
    void push_front(HandlerNode* n) { order.insert(order.begin(), n); }
    void push_back(HandlerNode* n) { order.push_back(n); }
    void erase(HandlerNode* n) {
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i] == n) {
                order.erase(order.begin() + i);
                return;
            }
    }
};
extern std::mutex g_fault_mu;
extern HandlerList g_handlers;
extern std::set<HandlerNode*> g_live_tokens;   // the tokens fault_handler_add handed out and not removed

struct FaultState {
    std::atomic<bool> in_handler{false};
};
FaultState& fault_state();
// Internal entry of the SIGSEGV & co. dispatcher for a fault at `addr` with `write` / `execute` flags: the
// write-watch lookup. Returns true when the fault was a write to an armed page (the page is writable again).
// Builds the FaultInfo of a synchronous signal from its ucontext.
void fault_info_from_ucontext(int sig, siginfo_t* info, void* uctx, FaultInfo* out);
void context_from_ucontext(const ucontext_t* uc, ThreadContext* out);
void install_fault_signals();
void ensure_suspend_signals_unblocked();   // SIGUSR1/SIGUSR2 are blocked by Android's app threads: unblock per thread
void suspend_handler(int sig, siginfo_t* info, void* uctx);
void run_crash_path(const FaultInfo& fi, bool reraise);
// Guards: whether the calling thread has an armed guarded_run region, and the longjmp back to it.
bool guarded_take_jump(void** jmp_out);
void guarded_return_ok();

// A stderr line for "the host cannot do that", printed once per message.
void warn_once(const char* what);

// ---- per-thread /proc files --------------------------------------------------------------------------------------------
// Reads /proc/self/task/<tid>/<leaf> from a descriptor opened once per thread and re-read at offset 0. The starvation guard
// polls every thread four times a second instead of once, so opening, reading and closing these files per call cost ~2,700
// opens/s (measured with strace: 16,045 openat in 6 s over 55 threads) - mostly path lookup in the kernel, for a few hundred
// bytes of text. `leaf` is "stat" or "status". Returns the bytes read, or -1 when the thread is gone: the cached descriptors
// are dropped then, so a reused tid is opened again. The buffer is NUL-terminated when > 0 is returned.
ssize_t read_task_file(uint32_t tid, const char* leaf, char* buf, size_t cap);

}  // namespace posix_detail
}  // namespace nxrt::os
