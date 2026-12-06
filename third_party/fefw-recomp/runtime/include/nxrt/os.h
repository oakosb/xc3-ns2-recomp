// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os — the platform layer. Everything the runtime needs from the host operating system, in one header.
//
// The runtime is written against this API and nothing else: no <windows.h> outside src/os/win, no POSIX headers
// outside src/os/posix. The names and semantics follow Win32 where the runtime was designed around them
// (reserve/commit/decommit/release, vectored fault handlers, SRW-style locks, QPC-style counters) so that the
// Windows backend is a thin wrapper, and the POSIX backend implements the same contract on pthreads + mmap.
//
//   include/nxrt/os.h       this file
//   src/os/win/*.cpp        Windows backend (MSVC, clang-cl, llvm-mingw)
//   src/os/posix/*.cpp      Linux backend
//
// See docs/PLATFORM_LAYER.md.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::os {

// ---- error codes (Win32 values: the runtime logs them and tests compare them) -------------------------------------------
constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorFileNotFound = 2;
constexpr uint32_t kErrorPathNotFound = 3;
constexpr uint32_t kErrorAccessDenied = 5;
constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint32_t kErrorNotEnoughMemory = 8;
constexpr uint32_t kErrorNoMoreFiles = 18;
constexpr uint32_t kErrorHandleEof = 38;
constexpr uint32_t kErrorNotSupported = 50;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorAlreadyExists = 183;
constexpr uint32_t kErrorInvalidAddress = 487;
constexpr uint32_t kErrorIoPending = 997;

uint32_t last_error();               // the calling thread's last error (Win32 GetLastError)
void set_last_error(uint32_t e);     // Win32 SetLastError

// ---- time ------------------------------------------------------------------------------------------------------------
// Monotonic counter (QueryPerformanceCounter on Windows, CLOCK_MONOTONIC on Linux). `qpc_ns()` is the one to use for
// durations: it is monotonic nanoseconds without a 32-bit or 100 ns unit trap.
int64_t qpc_ticks();
int64_t qpc_hz();
int64_t qpc_ns();
// Milliseconds since boot (GetTickCount64); wraps never in practice.
uint64_t tick_ms64();
// 100 ns units since 1601-01-01 UTC (GetSystemTimePreciseAsFileTime): wall clock for the guest's time services.
uint64_t wall_filetime_100ns();
// Sleep for at least the span. `sleep_ns` uses a high-resolution timer (a few tens of microseconds on Linux
// with clock_nanosleep, ~0.5 ms on Windows with the high-resolution waitable timer); `sleep_ms` is the coarse one.
void sleep_ms(uint32_t ms);
void sleep_ns(int64_t ns);
// Make the CPU available to other threads of the same priority (SwitchToThread); a pause on the failure path.
void yield();
// Spin-wait hint (YieldProcessor / _mm_pause).
inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}
// Thread timing (GetThreadTimes): user and kernel CPU time of the calling thread in 100 ns units.
void thread_cpu_times_100ns(int64_t* user, int64_t* kernel);

// ---- locks (SRWLOCK / CONDITION_VARIABLE semantics) ------------------------------------------------------------------
// Zero-initialised storage is a valid, unlocked lock and a valid condition variable (the runtime relies on this for
// statically allocated locks: `RWLock lock = {};`). A reader-writer lock: shared (read) and exclusive (write) access,
// no recursion (a thread that already holds it must not acquire it again). A condition variable pairs with a lock:
// `cond_wait` releases the lock (whatever mode it was held in) and re-acquires it in the same mode before returning.
struct RWLock {
    void* impl[2] = {};     // opaque: pthread_rwlock_t on Linux (zero = initialised), SRWLOCK on Windows
};
struct CondVar {
    void* impl[2] = {};
};
inline void lock_init(RWLock* l) { for (void*& p : l->impl) p = nullptr; }
inline void cond_init(CondVar* c) { for (void*& p : c->impl) p = nullptr; }
void lock_exclusive(RWLock* l);
bool lock_try_exclusive(RWLock* l);
void lock_shared(RWLock* l);
bool lock_try_shared(RWLock* l);
void unlock_exclusive(RWLock* l);
void unlock_shared(RWLock* l);
// Waits on `c` with `l` held in the given mode; returns false on timeout (ns < 0 = forever). The lock is held again
// on return, in the same mode. Spurious wakeups are allowed.
bool cond_wait(CondVar* c, RWLock* l, bool shared, int64_t timeout_ns);
void cond_wake_one(CondVar* c);
void cond_wake_all(CondVar* c);

// Waitable objects (events, semaphores, named mutexes, timers): what the kernel waits on with a timeout, and what
// the scheduler uses to agree on core slots between processes.
enum class WaitResult { Signaled, Timeout, Abandoned, Failed };
// Event (CreateEvent): auto-reset (`manual` false) wakes one waiter and clears; manual stays set until reset.
void* event_create(bool manual_reset, bool initial);
void* event_open(const char* name, bool* already_existed);   // a named event shared between processes (nullptr when unsupported)
bool event_set(void* ev);
bool event_reset(void* ev);
// Semaphore (CreateSemaphore).
void* semaphore_create(int32_t initial, int32_t max);
bool semaphore_release(void* sem, int32_t count, int32_t* previous);
// A mutex that is owned by a thread and abandoned when that thread exits (CreateMutex); named mutexes are shared
// between processes (the save journal's lock). `already_existed` tells a second process that the slot was taken.
void* mutex_create(bool initial_owner, const char* name = nullptr, bool* already_existed = nullptr);
WaitResult mutex_wait(void* m, uint32_t timeout_ms);
bool mutex_release(void* m);
// Waits for one object, or for any of up to `n` objects (returns the index). `kInfinite` = forever.
WaitResult wait_one(void* handle, uint32_t timeout_ms);
WaitResult wait_any(void* const* handles, size_t n, uint32_t timeout_ms, size_t* index);
void wait_close(void* handle);
// A waitable timer with a relative due time in 100 ns units and an optional period (SetWaitableTimer).
void* timer_create();
bool timer_set(void* timer, int64_t due_100ns, int32_t period_ms = 0);
// Whether a process with that id is still running (OpenProcess + WaitForSingleObject(0)): the save journal's
// check that another instance's owner is gone.
bool process_alive(uint32_t pid);

// ---- threads ---------------------------------------------------------------------------------------------------------
constexpr uint32_t kInvalidThreadId = 0;
uint32_t current_thread_id();          // Win32 thread id (globally unique in the process while the thread lives)
uint32_t process_id();

// Thread priority, the Win32 scale: -15 idle, -2 lowest, -1 below normal, 0 normal, 1 above normal, 2 highest, 15 time critical.
// `set_thread_priority` applies to the calling thread. Linux maps this to nice values / SCHED_FIFO for time critical
// (best effort: without privileges the time-critical and highest levels clamp).
constexpr int kPriorityIdle = -15, kPriorityLowest = -2, kPriorityBelowNormal = -1, kPriorityNormal = 0,
              kPriorityAboveNormal = 1, kPriorityHighest = 2, kPriorityTimeCritical = 15;
bool set_thread_priority(int priority);
int get_thread_priority();
// Disables (true) / restores (false) the dynamic priority boost of the calling thread.
bool set_thread_priority_boost(bool disable);
// Process priority class (Win32 values): idle 0x40, normal 0x20, below normal 0x4000, above normal 0x8000, high 0x80, realtime 0x100.
constexpr uint32_t kPriorityClassIdle = 0x40, kPriorityClassNormal = 0x20, kPriorityClassBelowNormal = 0x4000,
                  kPriorityClassAboveNormal = 0x8000, kPriorityClassHigh = 0x80, kPriorityClassRealtime = 0x100;
bool set_priority_class(uint32_t cls);
uint32_t get_priority_class();
// CPU affinity of the calling thread (mask of logical processors, bit n = processor n). Returns the previous mask.
uint64_t set_thread_affinity(uint64_t mask);
uint64_t process_affinity_mask();      // processors the process may run on
// Preferred processor for the calling thread (-1 = no preference); returns false when the host cannot honour it.
bool set_thread_ideal_processor(int cpu);
// Multimedia class scheduling for the calling thread ("Pro Audio"): raises scheduling priority and, on Windows,
// the timer resolution. Returns a token to hand to `mm_thread_revert`, or nullptr.
void* mm_thread_boost(const char* task_name);
bool mm_thread_revert(void* token);
// EcoQoS (power throttling: efficient cores) for the calling thread. A no-op where the host has no such policy.
bool set_thread_power_throttling(bool on);
// The same for ANOTHER thread (SetThreadInformation(ThreadPowerThrottling) on a thread handle).
bool set_thread_power_throttling_handle(void* handle, bool on);
// Names the calling thread (debuggers, /proc, top).
void set_thread_name(const char* name);

// A host thread. Start it suspended, place it (priority, affinity, name), then resume — the console's thread
// start order, which the runtime's scheduler depends on. `start` returns false when the thread could not be made.
class Thread {
public:
    using Fn = uint32_t (*)(void*);
    Thread() = default;
    ~Thread();
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    // `stack_bytes` is a reservation; pages are committed on demand (STACK_SIZE_PARAM_IS_A_RESERVATION).
    bool start(Fn fn, void* arg, size_t stack_bytes, const char* name);
    void resume();
    // Wait for the thread to exit. Returns false on timeout (kInfinite = no timeout). True at once when it exited.
    bool join(uint32_t timeout_ms);
    bool running();
    uint32_t id() const { return id_; }
    void* native_handle() const { return handle_; }   // opaque, for code that needs the platform handle
    // Gives up ownership: the thread keeps running, its resources are reclaimed when it exits.
    void detach();
private:
    void* handle_ = nullptr;
    uint32_t id_ = 0;
};
constexpr uint32_t kInfinite = 0xFFFFFFFFu;

// A handle to the calling thread that stays valid on other threads (DuplicateHandle on Windows): what the
// diagnostics registry keeps to suspend a thread later. Close with `thread_handle_close`.
void* thread_handle_current();
void* thread_handle_dup(void* handle);                     // a second handle to the same thread (DuplicateHandle)
void thread_handle_close(void* handle);
uint32_t thread_handle_id(void* handle);
// The same placement for ANOTHER thread (the scheduler moves guest threads between cores and priorities while they
// run): every function above has a `_handle` form taking a handle from thread_handle_current / thread_handle_dup /
// Thread::native_handle. Returns false when the thread has exited or the host cannot apply it.
bool set_thread_priority_handle(void* handle, int priority);
int get_thread_priority_handle(void* handle);
bool set_thread_priority_boost_handle(void* handle, bool disable);
uint64_t set_thread_affinity_handle(void* handle, uint64_t mask);
bool set_thread_ideal_processor_handle(void* handle, int cpu);
int get_thread_ideal_processor(void* handle);             // -1 when unknown
uint64_t thread_affinity_of(void* handle);                // the affinity mask of another thread (0 when unknown)
bool thread_cpu_times_handle_100ns(void* handle, int64_t* user, int64_t* kernel);
bool thread_cycle_time_handle(void* handle, uint64_t* cycles);
// Scheduler state of another thread, for the starvation guard: `thread_is_ready` is true when the thread is runnable
// but not running (Windows: the thread's state in the system process/thread information; Linux: 'R' in
// /proc/<pid>/task/<tid>/stat), `thread_context_switches` reports its voluntary + non-voluntary context switches.
// Either returns false when the host cannot say.
bool thread_is_ready(void* handle, uint64_t* context_switches);
// The logical processor the calling thread is on right now (GetCurrentProcessorNumber), 0 when unknown.
uint32_t current_processor_number();
// Suspends a thread by handle (SuspendThread). Returns false when the host cannot suspend it (Linux: the thread
// exited meanwhile). While suspended, `thread_get_context` and `thread_set_context` apply to it.
bool thread_suspend(void* handle);
bool thread_resume(void* handle);
// The host registers of a thread: what a crash report, a watchdog dump or the sampler reads.
struct ThreadContext {
    uint64_t rip = 0, rsp = 0, rbp = 0;
    uint64_t rax = 0, rbx = 0, rcx = 0, rdx = 0, rsi = 0, rdi = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0;
    // ARM64 hosts (a Linux ARM64 machine running an x86-64 lifted build through emulation is not supported; this is
    // for a native ARM64 host build): the general registers in AArch64 order.
    uint64_t x[31] = {};
    uint64_t sp = 0, pc = 0;
    bool arm64 = false;
};
bool thread_get_context(void* handle, ThreadContext* out);   // the thread must be suspended (or be the caller)
bool thread_set_context(void* handle, const ThreadContext* in);
// Stack guarantee (SetThreadStackGuarantee): bytes of stack the crash handler may use after an overflow.
bool set_thread_stack_guarantee(uint32_t bytes);

// ---- fibers ----------------------------------------------------------------------------------------------------------
// Cooperatively scheduled contexts on one thread (the SDK's fibers). Each fiber has its own stack.
void* fiber_from_thread(void* param);                     // ConvertThreadToFiber: makes the calling thread a fiber
void* fiber_create(size_t stack_bytes, void (*fn)(void*), void* param);
void fiber_switch(void* fiber);                           // SwitchToFiber
void fiber_delete(void* fiber);
void* fiber_current();
bool is_fiber();

// ---- memory ----------------------------------------------------------------------------------------------------------
// Win32 memory semantics: reserve address space, commit pages in it, change protection, decommit, release.
constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemDecommit = 0x4000, kMemRelease = 0x8000, kMemFree = 0x10000;
constexpr uint32_t kMemPrivate = 0x20000, kMemMapped = 0x40000, kMemImage = 0x1000000, kMemTopDown = 0x100000;
constexpr uint32_t kPageNoAccess = 0x01, kPageReadonly = 0x02, kPageReadWrite = 0x04, kPageExecute = 0x10, kPageExecuteRead = 0x20,
                   kPageExecuteReadWrite = 0x40, kPageGuard = 0x100, kPageWriteCombine = 0x400;
constexpr uint32_t kSecReserve = 0x4000000, kSecCommit = 0x8000000;
constexpr uint32_t kFileMapRead = 0x0004, kFileMapWrite = 0x0002, kFileMapAllAccess = 0xF001F;

struct MemoryInfo {          // MEMORY_BASIC_INFORMATION
    uint64_t base_address = 0;
    uint64_t allocation_base = 0;
    uint32_t allocation_protect = 0;
    uint64_t region_size = 0;
    uint32_t state = 0;      // kMemCommit / kMemReserve / kMemFree
    uint32_t protect = 0;    // kPage*
    uint32_t type = 0;       // kMemPrivate / kMemMapped / kMemImage
};
// `addr` 0 picks the address. Reserve: address space only, no pages. Commit: pages, readable per `protect`.
// Returns the base address or 0 (last_error says why). A commit at an address inside a reservation commits there.
// `write_watch`: the pages will be armed with write_watch_arm (Windows needs the flag on the reservation:
// MEM_WRITE_WATCH; Linux records it and needs nothing from the mapping).
uint64_t vm_reserve(uint64_t addr, uint64_t size, uint32_t protect = kPageNoAccess, bool top_down = false, bool write_watch = false);
bool vm_commit(uint64_t addr, uint64_t size, uint32_t protect);
bool vm_decommit(uint64_t addr, uint64_t size);
// Releases the whole reservation that contains `addr` (MEM_RELEASE semantics: size is ignored).
bool vm_release(uint64_t addr);
bool vm_protect(uint64_t addr, uint64_t size, uint32_t protect, uint32_t* old_protect);
// Fills `info` for the region containing `addr` (pages of one state and protection). Returns false when unknown.
bool vm_query(uint64_t addr, MemoryInfo* info);
// Reads memory that may be unmapped or guarded without faulting (ReadProcessMemory / WriteProcessMemory on self):
// returns false instead of crashing. Uses process_vm_readv on Linux.
bool read_memory(uint64_t addr, void* out, size_t size);
bool write_memory(uint64_t addr, const void* in, size_t size);

// A pagefile-backed section (CreateFileMapping with INVALID_HANDLE_VALUE): one backing store, many views.
// Windows: SEC_RESERVE — nothing is charged until a view commits. Linux: memfd_create; the same aliasing.
struct Section {
    void* handle = nullptr;   // platform handle
    uint64_t size = 0;
};
bool section_create(Section* out, uint64_t size, bool write_watch = false);
void section_close(Section* s);
// Maps a view of the section at `addr` (0 = the host picks). The view must be committed before use unless
// `commit` is set. `at` must be allocation-granularity aligned.
// `protect` is a section access constant (kFileMapAllAccess, kFileMapRead) on a view that is mapped reserved
// (commit = false) and committed later through section_commit, and a kPage* protection on a view that is mapped
// committed (commit = true). The two constant families overlap numerically on Windows (kFileMapRead == kPageReadWrite,
// kFileMapWrite == kPageReadonly), so a backend must not interpret one as the other: the access constants say what
// section_commit will grant, the page protection says what the mapping gets now.
uint64_t section_view(Section* s, uint64_t offset, uint64_t size, uint64_t at, uint32_t protect, bool commit);
bool section_unmap(uint64_t addr);
// Commit / decommit pages of a view that was mapped reserved (Windows: the section pages are shared by every view
// of the same offset; Linux: the memfd pages likewise).
bool section_commit(uint64_t addr, uint64_t size, uint32_t protect);
bool section_decommit(uint64_t addr, uint64_t size);

// ---- write watch -----------------------------------------------------------------------------------------------------
// Windows: MEM_WRITE_WATCH on the allocation, GetWriteWatch(reset) lists the pages written since.
// Linux: the POSIX backend protects armed pages read-only and records the writes in its fault handler, so the
// same query answers. Granularity is the host page (kPageBytes).
constexpr uint64_t kPageBytes = 0x1000;
// Arms [addr, addr+size) for write tracking. `reset_first` forgets earlier writes. Returns false when the range
// cannot be tracked (not committed, not private, or tracking is unavailable).
bool write_watch_arm(uint64_t addr, uint64_t size, bool reset_first);
// Appends the addresses of the pages written since the last reset (page aligned) and resets the record.
// Returns false when the host cannot answer (then the caller must assume everything was written).
bool write_watch_poll(uint64_t addr, uint64_t size, uint64_t* pages_out, size_t cap, size_t* count_out);
bool write_watch_reset(uint64_t addr, uint64_t size);
// Maps a separate private VMA sharing the same physical pages as a write_watch reservation [addr, addr+size),
// so GPU host-pointer imports (VK_EXT_external_memory_host) do not share PTEs with UFFD_WP write tracking.
// Returns nullptr when unsupported (Windows, or non-memfd ranges).
void* write_watch_private_view(uint64_t addr, uint64_t size);
void write_watch_private_view_unmap(void* view, uint64_t size);

// ---- fault handlers (AddVectoredExceptionHandler) -------------------------------------------------------------------
// A fault on any thread: an access violation (read/write/execute of an inaccessible page), an illegal instruction,
// a division by zero, a stack overflow, a breakpoint. Handlers run in registration order (`first` = before the
// ones registered earlier) on the faulting thread, with the fault state, before any other handler.
struct FaultInfo {
    uint64_t address = 0;       // the faulting access address (page or exact byte)
    uint64_t pc = 0;            // the instruction
    uint32_t code = 0;          // 0xC0000005 access violation, 0xC000001D illegal instruction, 0xC0000094 divide by zero,
                                // 0xC00000FD stack overflow, 0x80000003 breakpoint, 0xC0000096 privileged instruction
    bool write = false;         // access violation: a store (false: a load, or an execute when `execute`)
    bool execute = false;
};
constexpr uint32_t kFaultAccessViolation = 0xC0000005;
constexpr uint32_t kFaultIllegalInstruction = 0xC000001D;
constexpr uint32_t kFaultDivideByZero = 0xC0000094;
constexpr uint32_t kFaultStackOverflow = 0xC00000FD;
constexpr uint32_t kFaultBreakpoint = 0x80000003;
enum class FaultResult { Continue, ContinueSearch };
using FaultHandler = FaultResult (*)(const FaultInfo&);
// Installs a handler; returns a token for `fault_handler_remove`, or nullptr when the host has no fault hooks.
void* fault_handler_add(FaultHandler handler, bool first);
bool fault_handler_remove(void* token);
// A last-chance handler (SetUnhandledExceptionFilter): runs when no vectored handler handled the fault and the
// process would die. Return true to terminate quietly (the handler already reported), false to let the process die.
// Returns the previously installed handler (nullptr when there was none).
using CrashHandler = bool (*)(const FaultInfo&);
CrashHandler set_crash_handler(CrashHandler handler);
CrashHandler crash_handler_current();
// Raises a non-continuable exception (RaiseException) that unwinds to the crash handler: for host-side traps
// (an unknown HLE call, a bad guest state) that must produce a crash report.
[[noreturn]] void raise_fault(uint32_t code);
// A continuable raise that `guarded_run` contains: the registered fault handlers see FaultInfo.code == `code`
// (address 0, pc 0); inside a guarded_run the body is left and guarded_run returns false; outside one the fault
// goes on to the crash handler. This is how the runtime's host-side traps (an unknown HLE call) behave when a
// caller guards against them.
void raise_fault_contained(uint32_t code);

// ---- guarded execution (SEH __try/__except) --------------------------------------------------------------------------
// Runs `fn(arg)` and returns true with *out. If it faults (access violation or illegal instruction) the fault is
// contained: returns false and *out is untouched. Use only around a short, bounded operation that touches memory
// the guest may have unmapped (a texture read, a test store). Linux implements this with sigsetjmp from the
// fault handler: the body must not hold locks or own resources it would leak by not finishing.
bool guarded_run(bool (*fn)(void*), void* arg);

// ---- process / system -----------------------------------------------------------------------------------------------
[[noreturn]] void terminate_process(uint32_t code);
[[noreturn]] void exit_thread(uint32_t code);
struct MemoryStatus {       // GlobalMemoryStatusEx
    uint64_t total_phys = 0, avail_phys = 0, total_page_file = 0, avail_page_file = 0, total_virtual = 0, avail_virtual = 0;
    uint32_t memory_load = 0;   // percent
};
bool system_memory_status(MemoryStatus* out);
struct ProcessMemory {      // GetProcessMemoryInfo
    uint64_t peak_working_set = 0, working_set = 0, pagefile_usage = 0, peak_pagefile_usage = 0, private_bytes = 0;
    uint32_t page_faults = 0;
};
bool process_memory_info(ProcessMemory* out);
uint32_t process_handle_count();
uint32_t cpu_count();
uint32_t page_size();
uint64_t allocation_granularity();
// A CPU with its group and logical processor mask (GetLogicalProcessorInformationEx, RelationGroup): the host's
// processors and the set of them the process may use. Returns the count filled.
struct ProcessorGroup { uint32_t first_cpu = 0; uint32_t count = 0; uint64_t mask = 0; };
size_t processor_groups(ProcessorGroup* out, size_t cap);
// Registers of the current CPU for the brand string (overlay's system page): fills `out` with the vendor and
// brand text. `cpu_brand` writes at most 48 bytes.
void cpu_info(char vendor[13], char* brand, size_t brand_cap);
// Physical cores (GetLogicalProcessorInformationEx, RelationProcessorCore): the logical processors of each core
// and the core's efficiency class (0 = slower, higher = faster on hybrid CPUs; all 0 when the host does not say).
// Returns the number filled.
struct CoreInfo { uint64_t mask = 0; uint32_t efficiency_class = 0; };
size_t processor_cores(CoreInfo* out, size_t cap);
// Process-wide CPU time (GetProcessTimes) and the number of threads in the process (toolhelp snapshot).
bool process_cpu_times_100ns(int64_t* user, int64_t* kernel);
// CPU time of the whole machine since boot (GetSystemTimes): idle, kernel (includes idle), user. Linux: /proc/stat.
bool system_cpu_times_100ns(int64_t* idle, int64_t* kernel, int64_t* user);
uint32_t process_thread_count();
// Inside a fault handler: the registers of the faulting thread (the POSIX handler has the ucontext, the Windows
// handler the CONTEXT). Null outside a handler.
const ThreadContext* fault_context();
// Full path of the running executable and of the directory holding it (no trailing separator).
std::string executable_path();
std::string executable_dir();
// The load address of the main executable (GetModuleHandle(nullptr) / dladdr on an executable symbol): the base the
// dispatcher's flat function tables are relative to. 0 when unknown.
uint64_t image_base();
// Returns a CPU cycle counter (QueryThreadCycleTime): cycles consumed by the calling thread, or 0.
uint64_t thread_cycle_time();
// A monotonically increasing boot-time tick in 100 ns units for file timestamps (the guest's save data time).
void local_time(int* year, int* month, int* day, int* hour, int* minute, int* second, int* millisecond);

// ---- files -----------------------------------------------------------------------------------------------------------
// Paths are UTF-8 on every platform (Windows converts to UTF-16 at the API edge). `\\?\` long-path handling is
// the backend's business. A `File` is a synchronous, positional-access handle: read_at/write_at are safe from
// several threads.
class File {
public:
    static constexpr uint64_t kInvalid = ~0ull;
    File() = default;
    ~File();
    File(File&& o) noexcept;
    File& operator=(File&& o) noexcept;
    // `access`: 'r' read, 'w' write (create or truncate), 'a' read+write (create or open, no truncate),
    // 'o' read+write without creating. Returns false (last_error set) when the file could not be opened.
    bool open(const std::string& path, char access, bool write_through = false);
    void close();
    bool valid() const { return handle_ != kInvalid; }
    uint64_t size() const;                      // kInvalid on error
    bool resize(uint64_t size);                 // SetEndOfFile
    // Positional I/O: returns the number of bytes transferred (short only at end of file).
    size_t read_at(uint64_t offset, void* dst, size_t n);
    size_t write_at(uint64_t offset, const void* src, size_t n);
    bool flush();                               // FlushFileBuffers
    uint64_t handle() const { return handle_; } // for code that needs the raw handle
private:
    uint64_t handle_ = kInvalid;
};
// Disposition helpers. `move_replace` renames `from` over `to` (MOVEFILE_REPLACE_EXISTING | WRITE_THROUGH).
bool file_exists(const std::string& path);
bool dir_exists(const std::string& path);
bool file_delete(const std::string& path);
bool dir_create(const std::string& path);
bool file_move_replace(const std::string& from, const std::string& to);
bool file_copy(const std::string& from, const std::string& to, bool fail_if_exists);
// A last-write-time stamp (FILETIME's 100 ns since 1601), or 0 when the file is not there.
uint64_t file_mtime_100ns(const std::string& path);
// Creation, last access and last write times (GetFileAttributesEx), each 100 ns since 1601; a host that has no
// creation time reports the modification time there. False when the file is not there.
bool file_times_100ns(const std::string& path, uint64_t* created, uint64_t* accessed, uint64_t* modified);
// The directory for temporary files (GetTempPath), no trailing separator.
std::string temp_dir();
// The absolute form of `path` (GetFullPathName), or "" on error.
std::string full_path(const std::string& path);
// An environment variable ("" when not set).
std::string env_var(const std::string& name);
// Recursively removes a directory tree (for test scratch folders). Returns false when something could not be removed.
bool remove_tree(const std::string& path);

// ---- strings --------------------------------------------------------------------------------------------------------
// Strict UTF-8 <-> UTF-16/UTF-32. `wide` is wchar_t on every platform (UTF-16 on Windows, UTF-32 on Linux);
// every conversion goes through UTF-8 at the API edge so host paths and log lines agree. Returns false on
// invalid input (MB_ERR_INVALID_CHARS semantics) and leaves `out` empty.
bool utf8_to_wide(const std::string& in, std::wstring& out);
bool wide_to_utf8(const std::wstring& in, std::string& out);
inline std::wstring widen(const std::string& s) { std::wstring w; utf8_to_wide(s, w); return w; }
inline std::string narrow(const std::wstring& w) { std::string s; wide_to_utf8(w, s); return s; }
// Compares two UTF-8 strings case-insensitively for ASCII letters (CompareString's practical use here).
bool equals_ci(const std::string& a, const std::string& b);

// ---- dynamic libraries ----------------------------------------------------------------------------------------------
void* library_load(const char* name);           // LoadLibraryA / dlopen; nullptr when not available
void* library_symbol(void* lib, const char* name);
void library_free(void* lib);

// ---- random ---------------------------------------------------------------------------------------------------------
// Cryptographic random bytes (BCryptGenRandom). Returns false when the host has no source.
bool random_bytes(void* out, size_t n);

// ---- console / debug ------------------------------------------------------------------------------------------------
void debug_write(const char* utf8);             // OutputDebugString / stderr on Linux
// A modal message (MessageBox): on Linux written to stderr and, when a window exists, logged. Returns 1 (OK).
int message_box(const char* utf8_text, const char* utf8_caption);
// A console control handler (Ctrl+C etc.): `fn` returns true when it handled the event.
bool set_console_ctrl_handler(bool (*fn)(uint32_t event), bool add);

// ---- registry (read-only; the one use is the SMBIOS vendor on Windows) ----------------------------------------------
// Reads a string value under HKLM\HARDWARE\DESCRIPTION\System\BIOS (`value`), or on Linux the matching DMI field
// under /sys/class/dmi/id/. Returns "" when not there.
std::string bios_string(const char* value);

// ---- region / locale ------------------------------------------------------------------------------------------------
// The user interface language as a Win32 LANGID (MAKELANGID(LANG_*, SUBLANG_*)), 0x0409 en-US when unknown.
uint16_t user_ui_language();
// A time zone rule for a year: the Windows Dynamic_Time_Zone / the IANA zone on Linux. `rule` receives a
// struct with the standard and daylight offsets and the transition times in the Windows layout, filled by the backend.
struct TzRule {
    std::string name;        // the zone's name ("Pacific Standard Time" / "Europe/Budapest")
    int bias_minutes = 0;    // UTC = local + bias
    int daylight_bias_minutes = 0;   // additional bias while daylight time is on (negative on Windows)
    bool has_daylight = false;
    // Daylight transitions, Windows SYSTEMTIME layout (month, week from 1 or 5 = last, day of week 0 = Sunday, hour)
    int dl_month = 0, dl_week = 0, dl_dow = 0, dl_hour = 0;
    int st_month = 0, st_week = 0, st_dow = 0, st_hour = 0;
};
bool time_zone_rule(int year, TzRule* out);
// Converts a UTC wall-clock (100 ns since 1601) to local time with the host's rule for that instant.
bool filetime_utc_to_local(uint64_t utc_100ns, uint64_t* local_100ns);

}  // namespace nxrt::os

// ---- macros that replace MSVC extensions -----------------------------------------------------------------------------
// `nxrt_no_inline` keeps a function frame for stack tests.
#if defined(_MSC_VER) || defined(__clang__) && defined(_WIN32)
#define NXRT_NOINLINE __declspec(noinline)
#else
#define NXRT_NOINLINE __attribute__((noinline))
#endif
