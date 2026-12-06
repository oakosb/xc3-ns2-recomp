// SPDX-License-Identifier: GPL-3.0-or-later
// Host helpers the tests share on top of nxrt::os (include/nxrt/os.h). Tests use no other host API: no <windows.h>, no POSIX
// headers outside this file. Everything here is inline.
//   nxtest::set_env(name, value)          an environment variable ("" removes it)
//   nxtest::temp_path(name)               a fresh file path under the host's temp folder (the file is not created)
//   nxtest::TempDir                       a scratch folder under the temp folder, removed with its contents
//   nxtest::PageAlloc                     private, zero-filled, page-aligned memory
//   nxtest::touch(addr, write)            1 when one byte at a guest address can be read / written, 0 when it faults
//   nxtest::run_child(mode, args, env)    starts this test executable again with `--child <mode> <args>` and waits for it
//   nxtest::spawn(exe, args, env, ms)     starts a program and waits for it (returns its exit code)
//   nxtest::join_with_deadline(t, ms)     joins a std::thread, or gives up after ms (true when it was joined)
//   nxtest::exe_path() / exe_name() / exe_dir()   where the test executable is
#pragma once

#include "test_framework.h"

#include "nxrt/os.h"
#include "nxrt/services.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nxtest {

// ---- environment ------------------------------------------------------------------------------------------------------

// Sets the environment variable `name` to `value`; an empty value removes the variable.
inline void set_env(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (value && *value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}
inline void set_env(const std::string& name, const std::string& value) { set_env(name.c_str(), value.c_str()); }

// ---- paths ------------------------------------------------------------------------------------------------------------

inline std::string exe_path() {
    std::string p = nxrt::os::executable_path();
    if (!p.empty()) return p;
#if !defined(_WIN32)
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        return buf;
    }
#endif
    return "nxrt_tests";
}

// The file name of the running executable ("nxrt_tests" / "nxrt_tests.exe").
inline std::string exe_name() {
    const std::string p = exe_path();
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

// The directory of the running executable, no trailing separator.
inline std::string exe_dir() {
    const std::string p = exe_path();
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? std::string(".") : p.substr(0, s);
}

// The host's folder for temporary files, no trailing separator ("." when the host names none).
inline std::string temp_base() {
    std::string d = nxrt::os::temp_dir();
    while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
    return d.empty() ? std::string(".") : d;
}

// A file path under the temp folder that is unique in this process: <temp>/nxrt_<name>_<pid>[_<n>]. The file is not created.
inline std::string temp_path(const char* name, int n = -1) {
    static std::atomic<unsigned> seq{0};
    std::string p = temp_base() + "/nxrt_" + name + "_" + std::to_string(nxrt::os::process_id());
    const unsigned s = seq.fetch_add(1);
    if (n >= 0) p += "_" + std::to_string(n);
    else if (s) p += "_" + std::to_string(s);
    return p;
}

inline bool file_exists(const std::string& p) { return nxrt::os::file_exists(p); }

inline std::string read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

inline bool write_file(const std::string& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
    return bool(f);
}

inline void remove_file(const std::string& p) { nxrt::os::file_delete(p); }

// A scratch folder under the temp folder; removed with everything in it when the object dies.
class TempDir {
public:
    explicit TempDir(const char* tag) {
        p_ = temp_path(tag);
        std::error_code ec;
        std::filesystem::remove_all(p_, ec);
        std::filesystem::create_directories(p_, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(p_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::string& str() const { return p_; }
    std::string operator/(const char* leaf) const { return p_ + "/" + leaf; }
private:
    std::string p_;
};

// ---- memory -----------------------------------------------------------------------------------------------------------

// Private, zero-filled, page-aligned host memory (VirtualAlloc MEM_COMMIT | MEM_RESERVE; os::vm_reserve + vm_commit).
class PageAlloc {
public:
    PageAlloc() = default;
    explicit PageAlloc(size_t bytes) { alloc(bytes); }
    ~PageAlloc() { release(); }
    PageAlloc(const PageAlloc&) = delete;
    PageAlloc& operator=(const PageAlloc&) = delete;
    bool alloc(size_t bytes) {
        release();
        const size_t n = (bytes + 0xfff) & ~size_t(0xfff);
        const uint64_t b = nxrt::os::vm_reserve(0, n, nxrt::os::kPageReadWrite);
        if (!b) return false;
        if (!nxrt::os::vm_commit(b, n, nxrt::os::kPageReadWrite)) {
            nxrt::os::vm_release(b);
            return false;
        }
        std::memset(reinterpret_cast<void*>(b), 0, n);
        base_ = b;
        size_ = n;
        return true;
    }
    void release() {
        if (base_) nxrt::os::vm_release(base_);
        base_ = 0;
        size_ = 0;
    }
    bool valid() const { return base_ != 0; }
    uint8_t* ptr() const { return reinterpret_cast<uint8_t*>(base_); }
    uint64_t addr() const { return base_; }
    size_t size() const { return size_; }
private:
    uint64_t base_ = 0;
    size_t size_ = 0;
};

// Memory below 2^39 for buffers a guest pointer must name: the guest ABI's address fields hold 39 bits, so the HIPC
// builder (and anything else that stores a host pointer for the guest) refuses an address above that. A host allocator
// hands out high addresses on some systems (glibc's mmap region on Linux), so these are reserved at a low address instead:
// the first free slot found by probing upward from 4 GiB with os::vm_reserve, never over an existing mapping.
class LowMem {
public:
    LowMem() = default;
    explicit LowMem(size_t bytes, size_t align = 16) {
        if (!alloc(bytes, align)) return;
    }
    ~LowMem() { release(); }
    LowMem(const LowMem&) = delete;
    LowMem& operator=(const LowMem&) = delete;
    bool alloc(size_t bytes, size_t align = 16) {
        release();
        constexpr uint64_t kGranule = 0x10000;    // the allocation granularity of every host os.h supports
        const uint64_t want = ((static_cast<uint64_t>(bytes) + kGranule - 1) & ~(kGranule - 1)) + (align > kGranule ? align : 0);
        for (uint64_t hint = 0x100000000ull; hint < (1ull << 39) - want; hint += kGranule) {
            const uint64_t b = nxrt::os::vm_reserve(hint, want, nxrt::os::kPageReadWrite);
            if (!b || b != hint) {
                if (b) nxrt::os::vm_release(b);
                continue;
            }
            if (!nxrt::os::vm_commit(b, want, nxrt::os::kPageReadWrite)) {
                nxrt::os::vm_release(b);
                continue;
            }
            base_ = b;
            size_ = want;
            break;
        }
        if (!base_) return false;
        const uint64_t a = (base_ + align - 1) & ~(static_cast<uint64_t>(align) - 1);
        std::memset(reinterpret_cast<void*>(a), 0, bytes);
        ptr_ = a;
        return true;
    }
    void release() {
        if (base_) nxrt::os::vm_release(base_);
        base_ = 0;
        size_ = 0;
        ptr_ = 0;
    }
    bool valid() const { return ptr_ != 0; }
    template <class T = uint8_t>
    T* ptr() const { return reinterpret_cast<T*>(ptr_); }
    uint64_t addr() const { return ptr_; }
private:
    uint64_t base_ = 0;
    uint64_t ptr_ = 0;
    size_t size_ = 0;
};

// The access lives in its own non-inlined function: the fault has to happen inside the guarded body, and a compiler must not
// fold the access into the caller.
NXRT_NOINLINE inline void access_byte(uint64_t addr, bool write) {
    volatile uint8_t* p = reinterpret_cast<volatile uint8_t*>(addr);
    if (write) {
        const uint8_t old = *p;   // read first: a read-only page faults on this load
        *p = old;                 // stores back what was read: the contents are unchanged
    } else {
        const volatile uint8_t v = *p;
        (void)v;
    }
}

namespace detail {
struct AccessProbe {
    uint64_t addr;
    bool write;
};
inline bool access_probe_fn(void* arg) {
    const auto* p = static_cast<AccessProbe*>(arg);
    access_byte(p->addr, p->write);
    return true;
}
}  // namespace detail

// 1 when one byte at `addr` can be read (write = false) or written (write = true), 0 when the access faults.
inline int touch(uint64_t addr, bool write) {
    detail::AccessProbe p{addr, write};
    return nxrt::os::guarded_run(&detail::access_probe_fn, &p) ? 1 : 0;
}

// ---- the host's language, as the services pick it -----------------------------------------------------------------------------------
// The language a title answers without a configured choice (common.cpp, profile_reload): the host's UI language when the
// title lists it or a sibling of it, else American English. os::user_ui_language answers a Win32 LANGID on every host; the
// identifiers are Win32's (a primary language, and a sublanguage in the high ten bits). Mirrored here so that a test does not
// depend on the machine it runs on.
inline uint32_t profile_language(uint32_t supported_languages) {
    using L = nxrt::services::Language;
    auto has = [supported_languages](L l) { return (supported_languages >> static_cast<uint32_t>(l)) & 1u; };
    auto sibling = [](L l) -> L {
        switch (l) {
            case L::AmericanEnglish: return L::BritishEnglish;
            case L::BritishEnglish: return L::AmericanEnglish;
            case L::French: return L::CanadianFrench;
            case L::CanadianFrench: return L::French;
            case L::Spanish: return L::LatinAmericanSpanish;
            case L::LatinAmericanSpanish: return L::Spanish;
            case L::Portuguese: return L::BrazilianPortuguese;
            case L::BrazilianPortuguese: return L::Portuguese;
            case L::SimplifiedChinese: return L::Chinese;
            case L::Chinese: return L::SimplifiedChinese;
            case L::TraditionalChinese: return L::Taiwanese;
            case L::Taiwanese: return L::TraditionalChinese;
            default: return L::Count;
        }
    };
    const uint16_t id = nxrt::os::user_ui_language();
    const uint16_t sub = static_cast<uint16_t>(id >> 10);
    L want = L::AmericanEnglish;
    switch (id & 0x3ff) {
        case 0x11: want = L::Japanese; break;
        case 0x09: want = (sub == 1 || sub == 6) ? L::AmericanEnglish : L::BritishEnglish; break;
        case 0x0c: want = sub == 3 ? L::CanadianFrench : L::French; break;
        case 0x07: want = L::German; break;
        case 0x10: want = L::Italian; break;
        case 0x0a: want = (sub == 1 || sub == 2) ? L::Spanish : L::LatinAmericanSpanish; break;
        case 0x12: want = L::Korean; break;
        case 0x13: want = L::Dutch; break;
        case 0x16: want = sub == 1 ? L::BrazilianPortuguese : L::Portuguese; break;
        case 0x19: want = L::Russian; break;
        case 0x04: want = (sub == 1 || sub == 3 || sub == 2) ? L::TraditionalChinese : L::SimplifiedChinese; break;
        default: return static_cast<uint32_t>(L::AmericanEnglish);
    }
    if (has(want)) return static_cast<uint32_t>(want);
    const L alt = sibling(want);
    if (alt != L::Count && has(alt)) return static_cast<uint32_t>(alt);
    return static_cast<uint32_t>(L::AmericanEnglish);
}

// ---- processes --------------------------------------------------------------------------------------------------------

// Starts `exe` with `args` (without argv[0]) and waits up to `timeout_ms` (kInfinite = forever). Returns the child's exit
// code; -1 when it could not be started, -2 when it did not end in time (it is killed then), and 128 + signal when the host
// ended it with a signal. The child inherits the parent's environment, so the caller sets what it needs with set_env.
inline int spawn(const std::string& exe, const std::vector<std::string>& args, uint32_t timeout_ms = nxrt::os::kInfinite) {
#if defined(_WIN32)
    std::string cmd = "\"" + exe + "\"";
    for (const std::string& a : args) cmd += " \"" + a + "\"";
    std::vector<char> cmdline(cmd.begin(), cmd.end());
    cmdline.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    int code = -2;
    if (nxrt::os::wait_one(pi.hProcess, timeout_ms) == nxrt::os::WaitResult::Signaled) {
        DWORD c = 0;
        if (GetExitCodeProcess(pi.hProcess, &c)) code = static_cast<int>(c);
    } else {
        TerminateProcess(pi.hProcess, 1);
        nxrt::os::wait_one(pi.hProcess, nxrt::os::kInfinite);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
#else
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(exe.c_str()));
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.data()));
    argv.push_back(nullptr);
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms == nxrt::os::kInfinite ? 0xFFFFFFFFu : timeout_ms);
    int status = 0;
    for (;;) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) return -1;
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return -2;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
#endif
}

// A child process that keeps running: started with start(), ended by wait() or kill(). The destructor kills it.
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() { kill(); }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
    // Starts `exe` with `args` (without argv[0]). Returns false when it could not be started.
    bool start(const std::string& exe, const std::vector<std::string>& args) {
        kill();
#if defined(_WIN32)
        std::string cmd = "\"" + exe + "\"";
        for (const std::string& a : args) cmd += " \"" + a + "\"";
        cmd_.assign(cmd.begin(), cmd.end());
        cmd_.push_back('\0');
        STARTUPINFOA si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessA(exe.c_str(), cmd_.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
        proc_ = pi.hProcess;
        thread_ = pi.hThread;
        return true;
#else
        argv_.clear();
        argv_.push_back(const_cast<char*>(exe.c_str()));
        for (const std::string& a : args) argv_.push_back(const_cast<char*>(a.data()));
        argv_.push_back(nullptr);
        fflush(stdout);
        fflush(stderr);
        pid_ = fork();
        if (pid_ < 0) return false;
        if (pid_ == 0) {
            // A new process group, so a signal to the test run does not take the child along unnoticed.
            setpgid(0, 0);
            execv(exe.c_str(), argv_.data());
            _exit(127);
        }
        return true;
#endif
    }
    // Waits up to `ms` for the child (kInfinite = forever): true when it ended (its code is in exit_code()).
    bool wait(uint32_t ms = nxrt::os::kInfinite) {
#if defined(_WIN32)
        if (!proc_) return true;
        if (nxrt::os::wait_one(proc_, ms) != nxrt::os::WaitResult::Signaled) return false;
        DWORD c = 0;
        if (GetExitCodeProcess(proc_, &c)) code_ = static_cast<int>(c);
        CloseHandle(proc_);
        proc_ = nullptr;
        if (thread_) {
            CloseHandle(thread_);
            thread_ = nullptr;
        }
        return true;
#else
        if (pid_ <= 0) return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms == nxrt::os::kInfinite ? 0xFFFFFFFFu : ms);
        int status = 0;
        for (;;) {
            const pid_t r = waitpid(pid_, &status, WNOHANG);
            if (r == pid_) {
                pid_ = 0;
                code_ = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
                return true;
            }
            if (r < 0) {
                pid_ = 0;
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
#endif
    }
    // Ends the child when it is still running.
    void kill() {
#if defined(_WIN32)
        if (proc_) {
            TerminateProcess(proc_, 1);
            nxrt::os::wait_one(proc_, nxrt::os::kInfinite);
            CloseHandle(proc_);
            proc_ = nullptr;
        }
        if (thread_) {
            CloseHandle(thread_);
            thread_ = nullptr;
        }
#else
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            waitpid(pid_, &status, 0);
            pid_ = 0;
        }
#endif
    }
    bool running() const {
#if defined(_WIN32)
        return proc_ != nullptr;
#else
        return pid_ > 0;
#endif
    }
    int exit_code() const { return code_; }
private:
#if defined(_WIN32)
    HANDLE proc_ = nullptr;
    HANDLE thread_ = nullptr;
    std::vector<char> cmd_;
#else
    pid_t pid_ = 0;
    std::vector<char*> argv_;
#endif
    int code_ = -1;
};

// Starts this test executable again with `--child <mode> <args...>` (the framework's child modes, NXTEST_CHILD) and waits for it
// up to `timeout_ms`. Returns the child's exit code (see spawn).
inline int run_child(const std::string& mode, const std::vector<std::string>& args = {}, uint32_t timeout_ms = nxrt::os::kInfinite) {
    std::vector<std::string> a;
    a.push_back("--child");
    a.push_back(mode);
    a.insert(a.end(), args.begin(), args.end());
    return spawn(exe_path(), a, timeout_ms);
}

// ---- running a tool ---------------------------------------------------------------------------------------------------

// Quotes one argument for the host's command shell (std::system): cmd.exe strips one pair of outer quotes from a line that
// starts with a quote, so the whole Windows command line is wrapped in a second pair by command_line().
inline std::string shell_quote(const std::string& arg) {
    std::string q = "\"";
    for (char c : arg) {
#if defined(_WIN32)
        if (c == '"') q += "\\\"";
#else
        if (c == '"' || c == '\\' || c == '$' || c == '`') q += '\\';
#endif
        q += c;
    }
    return q + "\"";
}

// The command line that runs `exe` with `args`, for std::system.
inline std::string command_line(const std::string& exe, const std::vector<std::string>& args) {
    std::string cmd = shell_quote(exe);
    for (const std::string& a : args) cmd += " " + shell_quote(a);
#if defined(_WIN32)
    return "\"" + cmd + "\"";
#else
    return cmd;
#endif
}

// ---- threads ----------------------------------------------------------------------------------------------------------

// Joins `t` unless it is still running after `ms`: then false is returned and the thread is left running (the caller must end
// the run: the thread's objects are about to go out of scope). A thread is never joined twice.
inline bool join_with_deadline(std::thread& t, uint32_t ms) {
    if (!t.joinable()) return true;
#if defined(_WIN32)
    if (nxrt::os::wait_one(t.native_handle(), ms) != nxrt::os::WaitResult::Signaled) return false;
    t.join();
    return true;
#else
    // A pthread cannot be waited on without joining it, so a helper does the join. The helper owns the thread object from
    // here on (t is moved into it and is no longer joinable): when the thread ends in time the helper has joined it; when
    // it does not, the helper is detached and joins it whenever it ends, which is why the caller must then end the run
    // (the thread's objects are about to go out of scope).
    auto joined = std::make_shared<std::atomic<bool>>(false);
    std::thread owned = std::move(t);
    std::thread helper([owned = std::move(owned), joined]() mutable {
        if (owned.joinable()) owned.join();
        *joined = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!*joined) {
        if (std::chrono::steady_clock::now() >= deadline) {
            helper.detach();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    helper.join();
    return true;
#endif
}

// Joins every thread in `ts`, but no longer than `ms` in total (the WaitForMultipleObjects(..., TRUE, ms) followed by join
// of the Windows build): true when every thread ended in time (they are joined then); false leaves the rest running.
inline bool join_all_with_deadline(std::vector<std::thread>& ts, uint32_t ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (std::thread& t : ts) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0 || !join_with_deadline(t, static_cast<uint32_t>(left))) return false;
    }
    return true;
}

}  // namespace nxtest
