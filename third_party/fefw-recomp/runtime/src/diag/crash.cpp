// SPDX-License-Identifier: GPL-3.0-or-later
// Crash handler (declared in nxrt/diag.h): the last-chance fault handler that writes the "HOST EXCEPTION" report, plus a
// vectored handler that catches stack overflow on a fresh helper thread. Guest traps (0xE0000001 / 0xE0000002) arrive at the
// last-chance handler like any other fault. The layout of the report follows crash_build_report() in diag.h.
// Idea from smo-recomp runtime/core/hostrt.c crash_filter; written here from scratch.
#include "nxrt/diag.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <dbghelp.h>
#endif

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/os.h"
#include "nxrt/symbols.h"
#include "stackwalk.h"

namespace nxrt {
namespace {

constexpr uint32_t kTrapCode = 0xE0000001u;
constexpr uint32_t kUntranslatedCode = 0xE0000002u;
constexpr uint32_t kGuestBreakCode = 0xE0000003u;   // svcBreak / svcReturnFromException (svc_thread.cpp)
constexpr size_t kMaxHostFrames = 32;
constexpr int kMaxGuestFrames = 24;
constexpr uint32_t kOverflowWaitMs = 30000;
constexpr size_t kOverflowThreadStack = 1024 * 1024;   // the helper thread's own stack: the faulting thread has none left

std::mutex g_install_mu;
bool g_installed = false;
os::CrashHandler g_prev_handler = nullptr;
// Called once, from the fault handler, before the report is written. Used by the NVN pipeline layer to record which
// builds were in flight when the driver faulted - the only reliable way to tell a crash from a normal exit.
std::atomic<void (*)()> g_fault_hook{nullptr};
void* g_veh = nullptr;

// Options copied at install time and read by the handler.
bool g_path_given = false;  // false: default "<exe>_crash.txt" next to the exe; true with "" : no file
std::string g_path;
bool g_terminate = true;
uint32_t g_exit_code = 4;
void (*g_on_report)(const char*, void*) = nullptr;
void* g_user = nullptr;

std::atomic<bool> g_in_handler{false};          // set while the handler runs: a second exception terminates
std::atomic<bool> g_overflow_reported{false};   // the vectored handler already reported this stack overflow
std::atomic<uint32_t> g_reports{0};

// Stack overflow: the faulting thread has no stack left, so its fault and registers are copied into these statics and a
// helper thread builds the report from them.
os::FaultInfo g_ov_fault{};
os::ThreadContext g_ov_ctx{};
uint32_t g_ov_tid = 0;

#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void appendf(std::string& out, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= 0 && static_cast<size_t>(n) < sizeof buf) {
        out.append(buf, static_cast<size_t>(n));
    } else if (n > 0) {
        std::string big(static_cast<size_t>(n) + 1, '\0');
        std::vsnprintf(big.data(), big.size(), fmt, ap2);
        out.append(big.data(), static_cast<size_t>(n));
    }
    va_end(ap);
    va_end(ap2);
}

// True when every byte of [addr, addr+n) is committed, readable and not a guard page. Never faults.
bool readable(uint64_t addr, uint64_t n) {
    if (n == 0) return true;
    uint64_t p = addr;
    const uint64_t end = addr + n;
    if (end < addr) return false;
    const uint32_t kReadableFlags = os::kPageReadonly | os::kPageReadWrite | os::kPageExecuteRead | os::kPageExecuteReadWrite;
    while (p < end) {
        os::MemoryInfo mbi{};
        if (!os::vm_query(p, &mbi)) return false;
        if (mbi.state != os::kMemCommit) return false;
        if (mbi.protect & (os::kPageGuard | os::kPageNoAccess)) return false;
        if (!(mbi.protect & kReadableFlags)) return false;
        const uint64_t next = mbi.base_address + mbi.region_size;
        if (next <= p) return false;
        p = next;
    }
    return true;
}

// <exe path without extension>_crash.txt
std::string default_report_path() {
    std::string p = os::executable_path();
    size_t slash = p.find_last_of("\\/");
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p.erase(dot);
    return p + "_crash.txt";
}

// Next to the report, a minidump of the same fault: <exe>_crash.dmp. Written from inside the handler because Windows
// Error Reporting does not produce one here - LocalDumps is configured and the service is running, but no dump
// appears even for a deliberate null write in a test program, so WER cannot be relied on. A dump is what makes a
// fault inside a closed-source driver analysable at all: dbghelp gives registers and raw stacks for every thread,
// which is more than the text report carries.
bool write_minidump(const std::string& base) {
#if !defined(_WIN32)
    (void)base;
    return false;
#else
    const HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
    if (!dbg) { NXLOG_E("crash", "minidump: dbghelp load failed (%lu)", GetLastError()); return false; }
    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                              PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION,
                                              PMINIDUMP_CALLBACK_INFORMATION);
    auto fn = reinterpret_cast<MiniDumpWriteDumpFn>(
        reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump")));
    if (!fn) { NXLOG_E("crash", "minidump: no MiniDumpWriteDump"); return false; }
    const HANDLE file = CreateFileW(std::wstring(base.begin(), base.end()).c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { NXLOG_E("crash", "minidump: create failed (%lu) path %s", GetLastError(), base.c_str()); return false; }
    // A small dump, not a full-memory one: the process holds a ~12 GB heap, so MiniDumpWithFullMemory takes minutes
    // and the process can be torn down by a second fault before it finishes (measured: the report was written and
    // no dump ever appeared). Stacks are what is needed here - the faulting thread's registers plus every thread's
    // call stack - and those are in a normal dump. Full memory can be asked for with NXRT_CRASH_FULL_DUMP=1.
    MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                                                    MiniDumpWithProcessThreadData);
    if (const char* full = std::getenv("NXRT_CRASH_FULL_DUMP"); full && full[0] == '1')
        type = static_cast<MINIDUMP_TYPE>(type | MiniDumpWithFullMemory | MiniDumpWithHandleData);
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = static_cast<PEXCEPTION_POINTERS>(crash_last_exception_pointers());
    mei.ClientPointers = FALSE;
    const BOOL ok = fn(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                       mei.ExceptionPointers ? &mei : nullptr, nullptr, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(file);
    NXLOG_E("crash", "minidump: ok=%d err=%lu ep=%d -> %s", static_cast<int>(ok), err,
            mei.ExceptionPointers ? 1 : 0, base.c_str());
    return ok != FALSE;
#endif
}

bool write_file(const std::string& path, const std::string& text) {
    os::File f;
    if (!f.open(path, 'w')) return false;
    const size_t done = f.write_at(0, text.data(), text.size());
    f.flush();
    return done == text.size();
}

// Ends the process with the crash exit code. The report is complete by the time this is called.
[[noreturn]] void terminate_with_exit_code() {
    log_flush();
    os::terminate_process(g_exit_code);
}

// Builds the whole report text for a fault raised on thread `tid`. `regs` are the faulting thread's registers when the host
// gives them (the host stack is unwound from them); null when it does not (the calling thread's stack is captured instead).
std::string build_report(const os::FaultInfo& fault, const os::ThreadContext* regs, uint32_t tid) {
    g_reports.fetch_add(1, std::memory_order_relaxed);
    std::string out;
    const uint64_t rip = fault.pc;
    const std::vector<ThreadRecord> threads = diag_threads();

    // The faulting thread: its registered name and Ctx. The current thread uses its thread-local Ctx; another thread
    // (stack-overflow helper) uses the Ctx its registry record holds.
    std::string tname = "unregistered";
    bool named = false;
    ::Ctx* gctx = nullptr;
    for (const auto& t : threads) {
        if (t.host_tid != tid) continue;
        if (!named) {
            tname = t.name.empty() ? std::string("(unnamed)") : t.name;
            named = true;
        }
        if (!gctx && t.ctx) gctx = t.ctx;
    }
    if (tid == os::current_thread_id()) gctx = diag_thread_ctx();
    if (gctx && !readable(reinterpret_cast<uint64_t>(gctx), sizeof(::Ctx))) gctx = nullptr;

    // Header.
    const char* code_name = nullptr;
    if (fault.code == kTrapCode) code_name = "GUEST TRAP";
    else if (fault.code == kUntranslatedCode) code_name = "UNTRANSLATED INSTRUCTION";
    else if (fault.code == kGuestBreakCode) code_name = "GUEST BREAK (svcBreak)";
    if (code_name) {
        appendf(out, "HOST EXCEPTION 0x%08lX (%s) at host address 0x%llx on thread %s (tid %lu)\n",
                static_cast<unsigned long>(fault.code), code_name, static_cast<unsigned long long>(rip),
                tname.c_str(), static_cast<unsigned long>(tid));
    } else {
        appendf(out, "HOST EXCEPTION 0x%08lX at host address 0x%llx on thread %s (tid %lu)\n",
                static_cast<unsigned long>(fault.code), static_cast<unsigned long long>(rip), tname.c_str(),
                static_cast<unsigned long>(tid));
    }
    appendf(out, "  in %s\n", symbols_describe(rip).c_str());
    if (fault.code == os::kFaultAccessViolation) {
        const char* what = fault.execute ? "executing" : fault.write ? "writing" : "reading";
        appendf(out, "  %s address 0x%llx\n", what, static_cast<unsigned long long>(fault.address));
    }

    // Last guest function: the lifted function whose host code contains the faulting instruction.
    if (const uint64_t g = guest_function_of(rip))
        appendf(out, "last guest function entered: f_%llx\n", static_cast<unsigned long long>(g));
    else
        out += "last guest function entered: (unknown: fault address is not inside lifted code)\n";

    // Guest registers.
    if (!gctx) {
        out += "guest registers: (no guest context on this thread)\n";
    } else {
        out += "guest registers:\n";
        for (int n = 0; n <= 30; ++n) {
            out += (n % 3 == 0) ? (n == 0 ? "  " : "\n  ") : "   ";
            appendf(out, "x%-2d %016llx", n, static_cast<unsigned long long>(reg(gctx, n)));
        }
        out += "\n";
        appendf(out, "  sp %016llx   tpidr %016llx   tpidrro %016llx\n", static_cast<unsigned long long>(sp(gctx)),
                static_cast<unsigned long long>(tpidr_el0(gctx)), static_cast<unsigned long long>(tpidrro_el0(gctx)));

        // [debug] dump_ptrs = <bytes> (HANDOVER 77.3): hex dump the guest memory every register points at. A guest assertion
        // that indexes a table by a value nothing else in the report explains cannot be read back otherwise.
        int64_t dlen = config_get_int("debug", "dump_ptrs", 0);
        if (dlen > 1024) dlen = 1024;
        // [debug] dump_at = 0x<addr>[>N][,0x<addr>[>N]...]: hex dump those guest addresses as well (the address a
        // register points into, or an entry of the table it indexes). ">N" follows the u64 pointer at the address N times
        // first, so a two-level chain (singleton -> object -> table bytes) can be read in one report.
        const std::string at = config_get_str("debug", "dump_at", "");
        for (size_t p = 0; p < at.size() && dlen >= 16;) {
            size_t q = at.find(',', p);
            if (q == std::string::npos) q = at.size();
            const std::string item = at.substr(p, q - p);
            p = q + 1;
            uint64_t a = std::strtoull(item.c_str(), nullptr, 0);
            const size_t arrow = item.find('>');
            const int hops = arrow == std::string::npos ? 0 : std::atoi(item.c_str() + arrow + 1);
            for (int h = 0; h < hops && a; ++h) {
                if (!readable(a, 8)) { a = 0; break; }
                a = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(a));
            }
            if (!a || !readable(a, static_cast<size_t>(dlen))) continue;
            appendf(out, "mem[at 0x%llx%s] (%lld bytes):\n", static_cast<unsigned long long>(a),
                    hops ? " (followed)" : "", static_cast<long long>(dlen));
            for (int64_t off = 0; off + 16 <= dlen; off += 16) {
                appendf(out, "  %04llx:", static_cast<unsigned long long>(off));
                for (int k = 0; k < 16; ++k)
                    appendf(out, " %02x", *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(a + off + k)));
                out += "\n";
            }
        }
        for (int n = 0; n <= 30 && dlen >= 16; ++n) {
            const uint64_t v = reg(gctx, n);
            if (v < 0x10000 || (v & 15) || !readable(v, static_cast<size_t>(dlen))) continue;
            appendf(out, "mem[x%d] at 0x%llx (%lld bytes):\n", n, static_cast<unsigned long long>(v), static_cast<long long>(dlen));
            for (int64_t off = 0; off + 16 <= dlen; off += 16) {
                appendf(out, "  %04llx:", static_cast<unsigned long long>(off));
                for (int k = 0; k < 16; ++k)
                    appendf(out, " %02x", *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(v + off + k)));
                out += "\n";
            }
        }
    }

    // Guest frame chain: lr of the Ctx, then the return address of every frame reachable through x29.
    if (!gctx) {
        out += "guest frame chain (x29): (none)\n";
    } else {
        appendf(out, "guest frame chain (x29): lr=0x%llx", static_cast<unsigned long long>(lr(gctx)));
        uint64_t f = fp(gctx);
        for (int i = 0; i < kMaxGuestFrames && f && readable(f, 16); ++i) {
            const uint64_t next = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f));
            const uint64_t ret = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f + 8));
            if (ret) appendf(out, " <- 0x%llx", static_cast<unsigned long long>(ret));
            if (next <= f) break;  // frames must go up the stack; anything else is a broken chain
            f = next;
        }
        out += "\n";
    }

    // Host call stack, symbolised: from the faulting thread's registers where the host gives them, else this thread's own stack
    // (which is the faulting thread's when the handler runs on it).
    uint64_t frames[kMaxHostFrames] = {};
    size_t nframes = regs ? detail::capture_stack(regs, frames, kMaxHostFrames) : 0;
    if (!nframes) nframes = detail::capture_stack_now(frames, kMaxHostFrames);
    out += "host call stack (innermost first):\n";
    if (!nframes) out += "  (none)\n";
    for (size_t i = 0; i < nframes; ++i) appendf(out, "  %s\n", symbols_describe(frames[i]).c_str());

    // Guest call stack: the lifted functions among the host frames, consecutive repeats dropped.
    out += "guest call stack (innermost first):";
    uint64_t last = 0;
    bool any = false;
    for (size_t i = 0; i < nframes; ++i) {
        const uint64_t g = guest_function_of(frames[i]);
        if (!g || g == last) continue;
        out += " ";
        out += symbols_describe_guest(g);   // "subsdk0!movie::MediaDecoder::Stop+0x12", or f_<VA>
        last = g;
        any = true;
    }
    if (!any) out += " (none)";
    out += "\n";

    // Threads of the registry.
    out += "threads:\n";
    if (threads.empty()) out += "  (none)\n";
    for (const auto& t : threads) {
        char lrbuf[32] = "-";
        if (t.ctx && readable(reinterpret_cast<uint64_t>(t.ctx), sizeof(::Ctx)))
            std::snprintf(lrbuf, sizeof lrbuf, "0x%llx", static_cast<unsigned long long>(lr(t.ctx)));
        appendf(out, "  %s tid=%lu guest_tid=%llu lr=%s\n", t.name.empty() ? "(unnamed)" : t.name.c_str(),
                static_cast<unsigned long>(t.host_tid), static_cast<unsigned long long>(t.guest_tid), lrbuf);
    }

    // Recent files, oldest first.
    const std::vector<std::string> files = diag_recent_files();
    out += "last files opened (oldest first):\n";
    if (files.empty()) out += "  (none)\n";
    for (const auto& f : files) appendf(out, "  %s\n", f.c_str());

    // The last 30 s of frame times: what the game was doing before it went wrong.
    out += frame_times_summary(30.0);
    // Registered non-blocking GPU/replay reports (draw_ring, NVN backend state).
    out += diag_extra_reports();
    return out;
}

// Log block, report file, stderr, then the on_report callback. Terminating is the caller's decision.
void emit(const std::string& text) {
    for (size_t pos = 0; pos < text.size();) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        NXLOG_E("crash", "%.*s", static_cast<int>(eol - pos), text.data() + pos);
        pos = eol + 1;
    }
    log_flush();
    const std::string path = g_path_given ? g_path : default_report_path();
    // This runs only on a real fault, which is the one signal that distinguishes a crash from a normal exit: the
    // prewarm breadcrumb cannot tell them apart on its own, because a clean exit also leaves whatever was mid-build
    // behind (the shutdown path does not run on that exit) and the same keys are rebuilt every run. So the set of
    // builds in flight at the moment of the fault is committed to the skip list here, exactly once, and the next
    // launch refuses those shader sets instead of handing them to the driver again.
    if (void (*hook)() = g_fault_hook.load(std::memory_order_relaxed)) hook();
    if (!path.empty()) write_file(path, text);
    // A dump of the same fault, for analysis after the fact. Written here rather than by WER because WER produces
    // nothing in this environment (LocalDumps set, WerSvc running, and still no dump even for a deliberate null
    // write in a test program).
    if (!path.empty()) {
        // "<exe>_crash.txt" -> "<exe>_crash.dmp": replace the extension, do not append a second filename to it.
        std::string dmp = path;
        const size_t dot = dmp.find_last_of('.');
        if (dot != std::string::npos && dot > dmp.find_last_of("\\/")) dmp.erase(dot);
        write_minidump(dmp + ".dmp");
    }
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
    if (g_on_report) g_on_report(text.c_str(), g_user);
}

[[noreturn]] void second_exception() {
    std::fputs("nxrt: second exception inside the crash handler, terminating\n", stderr);
    std::fflush(stderr);
    os::terminate_process(g_exit_code);
}

// The last-chance handler: nothing else handled the fault and the process would die. Writes the report and ends the process
// with the crash exit code; true is returned only as the fallback for a host that refuses to terminate.
bool crash_filter(const os::FaultInfo& fault) {
    if (fault.code == os::kFaultStackOverflow && g_overflow_reported.exchange(false))
        return false;  // the vectored handler already wrote this report: let the process die as it would have
    if (g_in_handler.exchange(true)) second_exception();
    const os::ThreadContext* regs = os::fault_context();
    emit(build_report(fault, regs && regs->rip ? regs : nullptr, os::current_thread_id()));
    if (g_terminate) terminate_with_exit_code();
    g_in_handler = false;
    return true;
}

uint32_t overflow_thread(void*) {
    emit(build_report(g_ov_fault, g_ov_ctx.rip ? &g_ov_ctx : nullptr, g_ov_tid));
    if (g_terminate) terminate_with_exit_code();
    return 0;
}

// A stack overflow leaves the faulting thread no stack to build a report on: the fault and its registers are copied, and a
// helper thread with a stack of its own writes the report. Every other fault is left to the handlers after this one.
os::FaultResult crash_vectored(const os::FaultInfo& fault) {
    if (fault.code != os::kFaultStackOverflow) return os::FaultResult::ContinueSearch;
    if (g_in_handler.exchange(true)) second_exception();
    g_ov_fault = fault;
    g_ov_ctx = os::ThreadContext{};
    if (const os::ThreadContext* regs = os::fault_context()) g_ov_ctx = *regs;
    g_ov_tid = os::current_thread_id();
    os::Thread th;
    if (th.start(overflow_thread, nullptr, kOverflowThreadStack, "crash-overflow")) {
        th.resume();
        th.join(kOverflowWaitMs);
        g_overflow_reported = true;
    }
    g_in_handler = false;
    return os::FaultResult::ContinueSearch;
}

}  // namespace

void crash_set_fault_hook(void (*fn)()) { g_fault_hook.store(fn, std::memory_order_relaxed); }

void crash_install(const CrashOptions& opt) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    g_path_given = opt.report_path != nullptr;
    g_path = opt.report_path ? opt.report_path : "";
    g_terminate = opt.terminate;
    g_exit_code = opt.exit_code;
    g_on_report = opt.on_report;
    g_user = opt.user;
    if (g_installed) return;
    g_prev_handler = os::set_crash_handler(crash_filter);
    os::set_thread_stack_guarantee(64 * 1024);  // stack reserved for the handlers if the thread overflows
    g_veh = os::fault_handler_add(crash_vectored, false);
    g_installed = true;
}

void crash_uninstall() {
    std::lock_guard<std::mutex> lk(g_install_mu);
    if (!g_installed) return;
    os::set_crash_handler(g_prev_handler);
    if (g_veh) os::fault_handler_remove(g_veh);
    g_veh = nullptr;
    g_prev_handler = nullptr;
    g_installed = false;
}

std::string crash_build_report(const os::FaultInfo& fault) {
    const os::ThreadContext* regs = os::fault_context();
    return build_report(fault, regs && regs->rip ? regs : nullptr, os::current_thread_id());
}

std::string crash_report_path() { return g_path_given ? g_path : default_report_path(); }

uint32_t crash_exceptions_reported() { return g_reports.load(std::memory_order_relaxed); }

}  // namespace nxrt
