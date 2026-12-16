// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: named sync objects shared between processes (the save journal's lock, the scheduler's core-slot
// mutexes), and the abandonment of unnamed mutexes whose owner thread exited.
//
// A named object is a file under /tmp/nxrt-<uid>/: "<leaf>.lock". flock(LOCK_EX) on the open file description is
// the mutex; bytes 0..7 hold the owning pid (big endian) so process_alive can tell a live owner from a dead one;
// byte 8 is the flag of a named event. `already_existed` is true when the file was there before the open.
#include "os_posix.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

namespace nxrt::os {
namespace posix_detail {

// ---- unnamed mutexes: abandonment ---------------------------------------------------------------------------------
// The mutexes the calling thread owns, so that its exit can release them as abandoned (CreateMutex semantics).
std::mutex g_owned_mu;
std::map<ThreadRec*, std::vector<Waitable*>> g_owned;

void mutex_owned_add(Waitable* w) {
    std::lock_guard<std::mutex> lk(g_owned_mu);
    g_owned[thread_rec()].push_back(w);
}
void mutex_owned_remove(Waitable* w) {
    std::lock_guard<std::mutex> lk(g_owned_mu);
    auto it = g_owned.find(thread_rec());
    if (it == g_owned.end()) return;
    auto& v = it->second;
    for (size_t i = v.size(); i > 0; --i)
        if (v[i - 1] == w) {
            v.erase(v.begin() + (i - 1));
            break;
        }
}
void mutex_owned_abandon(ThreadRec* r) {
    std::vector<Waitable*> owned;
    {
        std::lock_guard<std::mutex> lk(g_owned_mu);
        auto it = g_owned.find(r);
        if (it == g_owned.end()) return;
        owned.swap(it->second);
        g_owned.erase(it);
    }
    for (Waitable* w : owned) {
        pthread_mutex_lock(&w->mu);
        w->owner_valid = false;
        w->owner = pthread_t{};
        w->abandoned = true;
        efd_hint(w->efd);
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
}

// ---- named objects -------------------------------------------------------------------------------------------------

std::mutex g_named_mu;
std::map<std::string, Waitable*> g_named;     // the open objects of this process, by leaf name

Waitable* named_open(Waitable::Kind kind, const char* name, bool* already_existed) {
    // The name is a Win32 object name ("Local\\nxrt_save_..."): only a file-safe form of its last part is used.
    std::string leaf = name;
    const size_t slash = leaf.find_last_of("\\/");
    if (slash != std::string::npos) leaf = leaf.substr(slash + 1);
    std::string safe;
    for (unsigned char c : leaf) safe.push_back((c > 0x20 && c < 0x7f && std::strchr("/\\:*?\"<>|", c) == nullptr) ? char(c) : '_');
    if (safe.empty()) safe = "object";
    // Android app processes cannot create directories under /tmp (untrusted_app); its TMPDIR points at the app cache.
    // On Linux TMPDIR is normally unset and temp_dir() keeps the old /tmp behaviour.
    const std::string dir = temp_dir() + "/nxrt-" + std::to_string(static_cast<unsigned>(getuid()));
    mkdir(dir.c_str(), 0700);
    const std::string path = dir + "/" + safe + ".lock";
    std::lock_guard<std::mutex> lk(g_named_mu);
    auto it = g_named.find(safe);
    if (it != g_named.end()) {                   // opened again in this process: one lock for all of them
        if (already_existed) *already_existed = true;
        it->second->refs.fetch_add(1, std::memory_order_acq_rel);
        return it->second;
    }
    // "Already existed" means what the scheduler needs: another LIVE process holds the slot. The file itself
    // may be a leftover of a process that died (the kernel released its flock with it), so the answer comes
    // from the lock, not from the file: try to take it without blocking.
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        set_error_from_errno(errno);
        return nullptr;
    }
    const bool held_elsewhere = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    if (!held_elsewhere) {
        flock(fd, LOCK_UN);                      // ours to take: leave it free for mutex_wait
        if (ftruncate(fd, 16) != 0 && errno != EINVAL) {
            close(fd);
            set_error_from_errno(errno);
            return nullptr;
        }
    }
    Waitable* w = waitable_new(kind);
    if (!w) {
        close(fd);
        set_last_error(kErrorNotEnoughMemory);
        return nullptr;
    }
    w->lock_fd = fd;
    w->name = safe;
    w->path = path;
    g_named[safe] = w;                           // the index entry: not a reference (refs counts handles only)
    if (already_existed) *already_existed = held_elsewhere;
    return w;                                    // one reference: the caller's handle
}

bool named_lock(Waitable* w, uint32_t timeout_ms) {
    // flock(LOCK_EX | LOCK_NB) in a loop with 1 ms sleeps: these waits are rare (process start, save writes).
    // Within one process the waiters serialise on `mu` first (a second flock by the same process would succeed:
    // the lock belongs to the open file description, which is shared).
    const int64_t start = monotonic_ns();
    for (;;) {
        if (flock(w->lock_fd, LOCK_EX | LOCK_NB) == 0) return true;
        if (errno != EWOULDBLOCK && errno != EINTR) return false;
        if (timeout_ms != kInfinite && (monotonic_ns() - start) / 1000000 >= int64_t(timeout_ms)) return false;
        usleep(1000);
    }
}
void named_unlock(Waitable* w) { flock(w->lock_fd, LOCK_UN); }

uint32_t named_owner_pid(int fd) {
    unsigned char b[8] = {};
    if (pread(fd, b, 8, 0) != 8) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | b[i];
    return uint32_t(v);
}

static void write_pid_record(int fd, uint32_t pid) {
    unsigned char b[8] = {};
    for (int i = 0; i < 8; ++i) b[i] = static_cast<unsigned char>(uint64_t(pid) >> (56 - 8 * i));
    if (pwrite(fd, b, 8, 0) != 8) { /* the lock still works; only the liveness record is missing */ }
}

bool named_flag_set(Waitable* w, char value) {
    if (!named_lock(w, 5000)) {
        set_error_from_errno(errno);
        return false;
    }
    const ssize_t r = pwrite(w->lock_fd, &value, 1, 8);
    named_unlock(w);
    if (r != 1) {
        set_error_from_errno(errno);
        return false;
    }
    return true;
}

bool named_flag_is_set(Waitable* w) {
    char v = 0;
    if (!named_lock(w, kInfinite)) return false;
    const ssize_t r = pread(w->lock_fd, &v, 1, 8);
    named_unlock(w);
    return r == 1 && v != 0;
}

// The named mutex is owned by a thread of this process: the first taker holds the file lock, the others wait for
// its release on `cv` (so they do not each spin on flock, which they would win: the description is shared).
WaitResult named_mutex_wait(Waitable* w, uint32_t timeout_ms) {
    const int64_t start = monotonic_ns();
    const timespec deadline = deadline_from_now(int64_t(timeout_ms) * 1000000);
    pthread_mutex_lock(&w->mu);
    if (w->owner_valid && w->owner == pthread_self()) {   // recursive take by the owner
        ++w->recursion;
        pthread_mutex_unlock(&w->mu);
        return WaitResult::Signaled;
    }
    while (w->owner_valid && w->owner != pthread_self()) {
        if (timeout_ms == kInfinite) {
            pthread_cond_wait(&w->cv, &w->mu);
        } else {
            const int rc = pthread_cond_timedwait(&w->cv, &w->mu, &deadline);
            if (rc == ETIMEDOUT && w->owner_valid) {
                pthread_mutex_unlock(&w->mu);
                return WaitResult::Timeout;
            }
        }
    }
    pthread_mutex_unlock(&w->mu);
    // No thread of this process holds it: take the file lock (bounded by what is left of the timeout).
    uint32_t left = timeout_ms;
    if (timeout_ms != kInfinite) {
        const int64_t waited = (monotonic_ns() - start) / 1000000;
        left = waited >= int64_t(timeout_ms) ? 0 : uint32_t(int64_t(timeout_ms) - waited);
    }
    // A free file lock was held by a process that died: the kernel released it, so there is no abandonment to
    // report. Only the liveness record tells; it is not needed for correctness and is left to process_alive.
    if (!named_lock(w, left)) {
        set_error_from_errno(errno);
        return errno == EWOULDBLOCK ? WaitResult::Timeout : WaitResult::Failed;
    }
    pthread_mutex_lock(&w->mu);
    w->owner = pthread_self();
    w->owner_valid = true;
    w->owner_id = current_tid();
    pthread_mutex_unlock(&w->mu);
    write_pid_record(w->lock_fd, uint32_t(getpid()));
    return WaitResult::Signaled;
}

bool named_mutex_release(Waitable* w) {
    pthread_mutex_lock(&w->mu);
    if (!w->owner_valid || w->owner != pthread_self()) {
        pthread_mutex_unlock(&w->mu);
        set_last_error(kErrorNotSupported);      // not the owner
        return false;
    }
    if (w->recursion > 0) {
        --w->recursion;                          // still owned: one release per take
        pthread_mutex_unlock(&w->mu);
        return true;
    }
    w->owner_valid = false;
    w->owner = pthread_t{};
    write_pid_record(w->lock_fd, 0);
    named_unlock(w);
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return true;
}

}  // namespace posix_detail

// ---- named events / mutexes: the public side -----------------------------------------------------------------------

void* event_open(const char* name, bool* already_existed) {
    using posix_detail::Waitable;
    if (already_existed) *already_existed = false;
    if (!name || !*name) {
        set_last_error(kErrorInvalidParameter);
        return nullptr;
    }
    return posix_detail::named_open(Waitable::Kind::Named, name, already_existed);
}

bool process_alive(uint32_t pid) {
    // kill(pid, 0): EPERM means the process exists but belongs to another user.
    if (pid == 0) return false;
    if (kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

}  // namespace nxrt::os
