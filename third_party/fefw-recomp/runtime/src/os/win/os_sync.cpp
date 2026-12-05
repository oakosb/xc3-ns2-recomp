// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: reader-writer locks, condition variables, waitable objects, waiting.
#include "os_win.h"

namespace nxrt::os {

static_assert(sizeof(SRWLOCK) <= sizeof(RWLock), "RWLock must hold an SRWLOCK (zero = initialised)");
static_assert(sizeof(CONDITION_VARIABLE) <= sizeof(CondVar), "CondVar must hold a CONDITION_VARIABLE");

static SRWLOCK* srw(RWLock* l) { return reinterpret_cast<SRWLOCK*>(l->impl); }
static CONDITION_VARIABLE* cv(CondVar* c) { return reinterpret_cast<CONDITION_VARIABLE*>(c->impl); }

void lock_exclusive(RWLock* l) { AcquireSRWLockExclusive(srw(l)); }
bool lock_try_exclusive(RWLock* l) { return TryAcquireSRWLockExclusive(srw(l)) != 0; }
void lock_shared(RWLock* l) { AcquireSRWLockShared(srw(l)); }
bool lock_try_shared(RWLock* l) { return TryAcquireSRWLockShared(srw(l)) != 0; }
void unlock_exclusive(RWLock* l) { ReleaseSRWLockExclusive(srw(l)); }
void unlock_shared(RWLock* l) { ReleaseSRWLockShared(srw(l)); }

bool cond_wait(CondVar* c, RWLock* l, bool shared, int64_t timeout_ns) {
    // Returns false on timeout. `timeout_ns` < 0 waits forever.
    if (timeout_ns < 0) {
        if (shared) SleepConditionVariableSRW(cv(c), srw(l), INFINITE, CONDITION_VARIABLE_LOCKMODE_SHARED);
        else SleepConditionVariableSRW(cv(c), srw(l), INFINITE, 0);
        return true;
    }
    // Round up to milliseconds, with a floor of 1 ms for sub-millisecond waits.
    const DWORD ms = DWORD((timeout_ns + 999999) / 1000000);
    const BOOL ok = shared ? SleepConditionVariableSRW(cv(c), srw(l), ms ? ms : 1, CONDITION_VARIABLE_LOCKMODE_SHARED)
                           : SleepConditionVariableSRW(cv(c), srw(l), ms ? ms : 1, 0);
    return ok != 0;
}

void cond_wake_one(CondVar* c) { WakeConditionVariable(cv(c)); }
void cond_wake_all(CondVar* c) { WakeAllConditionVariable(cv(c)); }

static WaitResult wait_result(DWORD r) {
    switch (r) {
        case WAIT_OBJECT_0: return WaitResult::Signaled;
        case WAIT_ABANDONED: return WaitResult::Abandoned;
        case WAIT_TIMEOUT: return WaitResult::Timeout;
        default: return WaitResult::Failed;
    }
}

void* event_create(bool manual_reset, bool initial) {
    HANDLE h = CreateEventW(nullptr, manual_reset ? TRUE : FALSE, initial ? TRUE : FALSE, nullptr);
    return h ? h : nullptr;
}

void* event_open(const char* name, bool* already_existed) {
    if (already_existed) *already_existed = false;
    if (!name || !*name) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const std::wstring w = widen(name);
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, w.c_str());   // a named flag: manual reset
    if (!h) return nullptr;
    if (already_existed) *already_existed = GetLastError() == ERROR_ALREADY_EXISTS;
    return h;
}

bool event_set(void* ev) { return ev && SetEvent(HANDLE(ev)) != 0; }
bool event_reset(void* ev) { return ev && ResetEvent(HANDLE(ev)) != 0; }

void* semaphore_create(int32_t initial, int32_t max) {
    HANDLE h = CreateSemaphoreW(nullptr, LONG(initial), LONG(max), nullptr);
    return h ? h : nullptr;
}

bool semaphore_release(void* sem, int32_t count, int32_t* previous) {
    LONG prev = 0;
    const BOOL ok = ReleaseSemaphore(HANDLE(sem), LONG(count), &prev);
    if (ok && previous) *previous = int32_t(prev);
    return ok != 0;
}

void* mutex_create(bool initial_owner, const char* name, bool* already_existed) {
    if (already_existed) *already_existed = false;
    if (name && *name) {
        const std::wstring w = widen(name);
        HANDLE h = CreateMutexW(nullptr, initial_owner ? TRUE : FALSE, w.c_str());
        if (!h) return nullptr;
        if (already_existed) *already_existed = GetLastError() == ERROR_ALREADY_EXISTS;
        return h;
    }
    HANDLE h = CreateMutexW(nullptr, initial_owner ? TRUE : FALSE, nullptr);
    return h ? h : nullptr;
}

WaitResult mutex_wait(void* m, uint32_t timeout_ms) { return wait_result(WaitForSingleObject(HANDLE(m), timeout_ms)); }
bool mutex_release(void* m) { return m && ReleaseMutex(HANDLE(m)) != 0; }

WaitResult wait_one(void* handle, uint32_t timeout_ms) { return wait_result(WaitForSingleObject(HANDLE(handle), timeout_ms)); }

WaitResult wait_any(void* const* handles, size_t n, uint32_t timeout_ms, size_t* index) {
    if (index) *index = 0;
    if (!handles || n == 0 || n > MAXIMUM_WAIT_OBJECTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WaitResult::Failed;
    }
    DWORD r = WaitForMultipleObjects(DWORD(n), const_cast<HANDLE*>(reinterpret_cast<const HANDLE*>(handles)), FALSE, timeout_ms);
    if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + n) {
        if (index) *index = size_t(r - WAIT_OBJECT_0);
        return WaitResult::Signaled;
    }
    if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + n) {
        if (index) *index = size_t(r - WAIT_ABANDONED_0);
        return WaitResult::Abandoned;
    }
    return wait_result(r);
}

void wait_close(void* handle) {
    if (handle) CloseHandle(HANDLE(handle));
}

void* timer_create() {
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!h) h = CreateWaitableTimerW(nullptr, TRUE, nullptr);   // manual reset, like the high-resolution one
    return h ? h : nullptr;
}

bool timer_set(void* timer, int64_t due_100ns, int32_t period_ms) {
    LARGE_INTEGER due;
    due.QuadPart = due_100ns;   // negative = relative (100 ns), positive = absolute FILETIME
    return timer && SetWaitableTimer(HANDLE(timer), &due, period_ms, nullptr, nullptr, FALSE) != 0;
}

bool process_alive(uint32_t pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

}  // namespace nxrt::os
