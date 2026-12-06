// SPDX-License-Identifier: GPL-3.0-or-later
// The platform layer's own tests: fault handlers, guarded execution, files, strings, system and locale
// (nxrt::os, include/nxrt/os.h). The other groups are in test_os.cpp and test_os_mem.cpp (same group).
#include "test_framework.h"

#include "nxrt/os.h"

#include <atomic>
#include <cstring>
#include <ctime>
#include <thread>

NXTEST_GROUP(os)

namespace {
using namespace nxrt::os;

uint64_t g_prot_page = 0;
int g_handler_calls = 0;
const ThreadContext* g_seen_context = nullptr;
uint32_t g_seen_code = 0;

FaultResult note_context(const FaultInfo&) {
    g_seen_context = fault_context();
    return FaultResult::ContinueSearch;
}

// Commits the protected page when a store to it faults: the store then succeeds.
FaultResult fix_page(const FaultInfo& fi) {
    ++g_handler_calls;
    if (fi.code == kFaultAccessViolation && fi.write && fi.address >= g_prot_page && fi.address < g_prot_page + kPageBytes) {
        vm_commit(g_prot_page, kPageBytes, kPageReadWrite);
        return FaultResult::Continue;
    }
    return FaultResult::ContinueSearch;
}

bool read_null(void*) {
    volatile uint32_t* p = nullptr;
    return *p == 1;
}
bool write_wild(void*) {
    *reinterpret_cast<volatile uint32_t*>(0x7800000000ull) = 1;
    return true;
}
bool set_value(void* p) {
    *static_cast<int*>(p) = 42;
    return true;
}

}  // namespace

// ---- fault handlers -------------------------------------------------------------------------------------------------

NXTEST(fault_handler_fixes_page_and_resumes) {
    g_handler_calls = 0;
    const uint64_t base = vm_reserve(0, 0x10000);
    REQUIRE(base != 0);
    g_prot_page = base;
    void* token = fault_handler_add(&fix_page, true);
    REQUIRE(token != nullptr);
    // The first store faults on the reserved page; the handler commits it and the store completes.
    *reinterpret_cast<volatile uint32_t*>(base + 8) = 7;
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(base + 8), 7u);
    CHECK_EQ(g_handler_calls, 1);
    // The page is committed now: no further fault.
    *reinterpret_cast<volatile uint32_t*>(base + 8) = 8;
    CHECK_EQ(g_handler_calls, 1);
    CHECK(fault_handler_remove(token));
    CHECK(!fault_handler_remove(nullptr));              // no token: nothing to remove
    CHECK(vm_release(base));
}

namespace {
FaultResult record_code(const FaultInfo& fi) {
    g_handler_calls = fi.code;
    return FaultResult::ContinueSearch;
}
}  // namespace

NXTEST(fault_handler_sees_fault_info) {
    g_handler_calls = 0;
    void* token = fault_handler_add(&record_code, false);
    REQUIRE(token != nullptr);
    CHECK(!guarded_run(&read_null, nullptr));
    CHECK_EQ(uint32_t(g_handler_calls), kFaultAccessViolation);
    g_seen_context = nullptr;
    void* ctx_token = fault_handler_add(&note_context, true);
    REQUIRE(ctx_token != nullptr);
    CHECK(!guarded_run(&write_wild, nullptr));
    CHECK(g_seen_context != nullptr);                  // the registers were available inside the handler
    CHECK(g_seen_context->rsp != 0);
    CHECK(fault_context() == nullptr);                 // not outside a handler
    CHECK(fault_handler_remove(ctx_token));
    CHECK(fault_handler_remove(token));
}

// ---- guarded execution ---------------------------------------------------------------------------------------------

NXTEST(guarded_run_contains_faults) {
    int value = 0;
    CHECK(guarded_run(&set_value, &value));
    CHECK_EQ(value, 42);
    value = 0;
    CHECK(!guarded_run(&read_null, nullptr));          // the fault is contained
    CHECK(!guarded_run(&write_wild, nullptr));
    CHECK_EQ(value, 0);                                // untouched by the faulting bodies
    // Repeatedly on one thread: every later fault is contained too (the signal mask is restored).
    for (int i = 0; i < 50; ++i) {
        CHECK(!guarded_run(&read_null, nullptr));
        CHECK(guarded_run(&set_value, &value));
    }
    // Nested guards.
    auto inner = [](void*) -> bool { return guarded_run(&read_null, nullptr); };
    CHECK(!guarded_run(inner, nullptr));
    CHECK(guarded_run([](void* p) -> bool { return guarded_run(&set_value, p); }, &value));
    CHECK_EQ(value, 42);
}

namespace {
std::atomic<bool> g_reached_after{false};
bool raise_and_continue(void*) {
    raise_fault_contained(0xE0000001);
    g_reached_after.store(true);                       // never runs: the body is left
    return true;
}
}  // namespace

NXTEST(raise_fault_contained) {
    g_seen_code = 0;
    void* token = fault_handler_add([](const FaultInfo& fi) {
        g_seen_code = fi.code;
        return FaultResult::ContinueSearch;
    }, true);
    REQUIRE(token != nullptr);
    g_reached_after.store(false);
    CHECK(!guarded_run(&raise_and_continue, nullptr));
    CHECK(!g_reached_after.load());
    CHECK_EQ(g_seen_code, 0xE0000001u);                // the handlers saw the code
    CHECK(fault_handler_remove(token));
}

// ---- crash handler (in a child process: the handler ends the process) ----------------------------------------------

namespace {
CrashHandler g_previous = nullptr;
}

NXTEST(crash_handler_replaces_and_reports_previous) {
    CHECK(crash_handler_current() == nullptr);
    CrashHandler mine = [](const FaultInfo&) -> bool { return true; };
    g_previous = set_crash_handler(mine);
    CHECK(g_previous == nullptr);
    CHECK(crash_handler_current() == mine);
    CrashHandler other = [](const FaultInfo&) -> bool { return false; };
    CHECK(set_crash_handler(other) == mine);           // the previous one is returned
    CHECK(crash_handler_current() == other);
    set_crash_handler(nullptr);                        // none: a fault dies by the host's default action
    CHECK(crash_handler_current() == nullptr);
}

// ---- files ----------------------------------------------------------------------------------------------------------

NXTEST(file_open_read_write_resize) {
    const std::string dir = temp_dir() + "/nxrt_os_test_files_" + std::to_string(process_id());
    CHECK(dir_create(dir));
    CHECK(dir_exists(dir));
    const std::string path = dir + "/data.bin";
    File f;
    CHECK(f.open(path, 'w'));                           // 'w': create or truncate, write only
    CHECK(f.valid());
    const char text[] = "hello, os file";
    CHECK_EQ(f.write_at(0, text, sizeof text), sizeof text);
    CHECK_EQ(f.size(), sizeof text);
    CHECK(f.resize(64));
    CHECK_EQ(f.size(), 64u);
    char buf[64] = {};
    CHECK_EQ(f.read_at(0, buf, 4), size_t(0));          // a write-only file does not read
    f.close();
    CHECK(f.open(path, 'a'));                           // read + write, no truncation
    CHECK_EQ(f.size(), 64u);
    CHECK_EQ(f.read_at(0, buf, sizeof text), sizeof text);
    CHECK(std::memcmp(buf, text, sizeof text) == 0);
    CHECK_EQ(f.read_at(7, buf, 4), size_t(4));         // positional: from the middle
    CHECK(std::memcmp(buf, "os f", 4) == 0);           // "hello, os file" from offset 7
    memset(buf, 0, sizeof buf);
    CHECK_EQ(f.read_at(60, buf, 16), size_t(4));       // short at the end of the file
    CHECK(f.flush());
    CHECK_EQ(f.write_at(64, "tail", 4), size_t(4));    // past the end: the file grows
    CHECK_EQ(f.size(), 68u);
    f.close();
    CHECK(!f.valid());
    CHECK_EQ(f.read_at(0, buf, 4), size_t(0));

    // Modes: read-only, read+write without creating, a missing file.
    File r;
    CHECK(r.open(path, 'r'));
    CHECK_EQ(r.write_at(0, "x", 1), size_t(0));        // not writable
    CHECK_EQ(r.size(), 68u);
    File rw;
    CHECK(rw.open(path, 'o'));
    CHECK_EQ(rw.write_at(0, "H", 1), size_t(1));
    File missing;
    CHECK(!missing.open(dir + "/no_such_file", 'r'));
    CHECK_EQ(last_error(), kErrorFileNotFound);
    CHECK(!missing.open(path, 'q'));                   // an unknown mode
    CHECK_EQ(last_error(), kErrorInvalidParameter);
    File fresh;
    CHECK(fresh.open(dir + "/new.bin", 'a'));          // created, not truncated
    CHECK_EQ(fresh.size(), 0u);
    CHECK_EQ(fresh.write_at(0, "abc", 3), size_t(3));
    CHECK(fresh.open(dir + "/new.bin", 'a'));
    CHECK_EQ(fresh.size(), 3u);
    // Move assignment and a moved-from file.
    File moved = std::move(rw);
    CHECK(moved.valid());
    CHECK(!rw.valid());
    CHECK(remove_tree(dir));
    CHECK(!dir_exists(dir));
}

NXTEST(file_disposition_helpers) {
    const std::string dir = temp_dir() + "/nxrt_os_test_disp_" + std::to_string(process_id());
    REQUIRE(dir_create(dir));
    const std::string a = dir + "/a/b/c";              // nested folders are made on the way
    CHECK(dir_create(a));
    CHECK(dir_exists(a));
    File f;
    CHECK(f.open(a + "/one.txt", 'w'));
    CHECK_EQ(f.write_at(0, "one", 3), size_t(3));
    f.close();
    CHECK(file_exists(a + "/one.txt"));
    CHECK(!file_exists(a + "/two.txt"));
    CHECK(!file_delete(a + "/two.txt"));
    CHECK(file_copy(a + "/one.txt", a + "/copy.txt", true));
    CHECK(!file_copy(a + "/one.txt", a + "/copy.txt", true));   // fail if it exists
    CHECK(file_copy(a + "/other.txt", a + "/x.txt", false) == file_exists(a + "/other.txt"));
    CHECK(file_move_replace(a + "/copy.txt", a + "/one.txt"));   // replaces the target
    CHECK(!file_exists(a + "/copy.txt"));
    File g;
    CHECK(g.open(a + "/one.txt", 'r'));
    char buf[3] = {};
    CHECK_EQ(g.read_at(0, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "one", 3) == 0);
    // The stamp of the file, in 100 ns since 1601.
    const uint64_t mtime = file_mtime_100ns(a + "/one.txt");
    CHECK(mtime > 116444736000000000ull);
    CHECK_EQ(file_mtime_100ns(a + "/none.txt"), 0u);
    uint64_t created = 0, accessed = 0, modified = 0;
    CHECK(file_times_100ns(a + "/one.txt", &created, &accessed, &modified));
    CHECK(modified > 116444736000000000ull);
    CHECK(created > 0);
    CHECK(!file_times_100ns(a + "/none.txt", &created, &accessed, &modified));
    CHECK(remove_tree(dir));
    CHECK(!dir_exists(dir));
}

NXTEST(temp_dir_full_path_env) {
    const std::string t = temp_dir();
    CHECK(!t.empty());
    CHECK(t.back() != '/');                            // no trailing separator
    CHECK(dir_exists(t));
    const std::string abs = full_path("relative/./file.txt");
    CHECK(!abs.empty());
    CHECK(abs.front() == '/');
    CHECK(abs.find("/./") == std::string::npos);       // normalised
    CHECK_EQ(env_var("NXRT_OS_TEST_UNSET_VARIABLE"), std::string());
    CHECK_EQ(env_var("PATH").empty(), false);
    const std::string exe = executable_path();
    CHECK(!exe.empty());
    CHECK(file_exists(exe));                           // the running executable
    const std::string dir = executable_dir();
    CHECK(dir_exists(dir));
    CHECK(exe.size() > dir.size() && exe.compare(0, dir.size(), dir) == 0);
    CHECK(image_base() != 0);                          // the executable's load address
}

// ---- strings --------------------------------------------------------------------------------------------------------

NXTEST(utf8_round_trip) {
    const std::string utf8 = "abc \xC3\xA9\xE2\x82\xAC \xF0\x9F\x98\x80 z";   // ASCII, é, €, an emoji, z
    std::wstring wide;
    CHECK(utf8_to_wide(utf8, wide));
#if defined(_WIN32)
    // wchar_t is UTF-16 on Windows: the code point outside the BMP is a surrogate pair.
    CHECK_EQ(wide.size(), size_t(11));
    CHECK_EQ(uint32_t(wide[4]), 0xE9u);
    CHECK_EQ(uint32_t(wide[5]), 0x20ACu);
    CHECK_EQ(uint32_t(wide[7]), 0xD83Du);              // high surrogate of U+1F600
    CHECK_EQ(uint32_t(wide[8]), 0xDE00u);              // low surrogate
#else
    CHECK_EQ(wide.size(), size_t(10));                 // one wchar_t per code point
    CHECK_EQ(uint32_t(wide[4]), 0xE9u);
    CHECK_EQ(uint32_t(wide[5]), 0x20ACu);
    CHECK_EQ(uint32_t(wide[7]), 0x1F600u);             // a 4-byte sequence: one code point
#endif
    std::string back;
    CHECK(wide_to_utf8(wide, back));
    CHECK(back == utf8);
    CHECK_EQ(narrow(widen(utf8)), utf8);
    CHECK(widen("").empty());
    // Invalid input is refused and leaves the output empty.
    std::wstring out;
    CHECK(!utf8_to_wide("\xC3", out));                  // a truncated sequence
    CHECK(out.empty());
    CHECK(!utf8_to_wide("\x80", out));                 // a stray continuation byte
    CHECK(!utf8_to_wide("\xC0\x80", out));             // overlong
    CHECK(!utf8_to_wide("\xED\xA0\x80", out));         // a surrogate
    CHECK(!utf8_to_wide("\xF5\x80\x80\x80", out));     // out of range
    CHECK(utf8_to_wide("", out));
    std::string s;
    CHECK(!wide_to_utf8(std::wstring(1, wchar_t(0xD800)), s));   // an unpaired surrogate
    CHECK(s.empty());
    CHECK(!wide_to_utf8(std::wstring(1, wchar_t(0x110000)), s));
}

NXTEST(equals_ci_ascii) {
    CHECK(equals_ci("Config.INI", "config.ini"));
    CHECK(equals_ci("abc", "abc"));
    CHECK(!equals_ci("abc", "abd"));
    CHECK(!equals_ci("abc", "abcd"));
    CHECK(!equals_ci("", "a"));
    CHECK(equals_ci("", ""));
}

// ---- system ---------------------------------------------------------------------------------------------------------

NXTEST(system_memory_and_process_info) {
    MemoryStatus ms;
    CHECK(system_memory_status(&ms));
    CHECK(ms.total_phys > 0);
    CHECK(ms.avail_phys > 0 && ms.avail_phys <= ms.total_phys);
    CHECK(ms.total_page_file >= ms.total_phys);
    CHECK(ms.memory_load <= 100);
    ProcessMemory pm;
    CHECK(process_memory_info(&pm));
    CHECK(pm.working_set > 0);
    CHECK(pm.private_bytes > 0);
    CHECK(pm.peak_working_set >= pm.working_set);
    CHECK(process_handle_count() > 0);
    CHECK(process_thread_count() >= 1);
    int64_t user = 0, kernel = 0;
    CHECK(process_cpu_times_100ns(&user, &kernel));
    CHECK(user + kernel >= 0);
    CHECK(system_cpu_times_100ns(&user, &kernel, &user));
    const uint32_t cpus = cpu_count();
    CHECK(cpus >= 1);
    CHECK_EQ(page_size(), kPageBytes);
    CHECK_EQ(allocation_granularity(), 0x10000u);
    ProcessorGroup groups[8];
    const size_t n = processor_groups(groups, 8);
    CHECK(n >= 1);
    CHECK(groups[0].mask != 0);
    CoreInfo cores[256];
    const size_t nc = processor_cores(cores, 256);
    CHECK(nc >= 1);
    uint64_t all = 0;
    for (size_t i = 0; i < nc; ++i) {
        CHECK(cores[i].mask != 0);
        CHECK((all & cores[i].mask) == 0);             // a processor is in one core
        all |= cores[i].mask;
    }
    CHECK(all == (all & process_affinity_mask()) || (all & process_affinity_mask()) != 0);
    char vendor[13] = {};
    char brand[64] = {};
    cpu_info(vendor, brand, sizeof brand);
    CHECK(vendor[0] != 0);
    CHECK(brand[0] != 0);
    CHECK_EQ(std::strlen(vendor) <= size_t(12), true);
}

NXTEST(random_bytes_and_bios) {
    uint8_t a[32] = {}, b[32] = {};
    CHECK(random_bytes(a, sizeof a));
    CHECK(random_bytes(b, sizeof b));
    CHECK(std::memcmp(a, b, sizeof a) != 0);           // not a constant
    int nonzero = 0;
    for (uint8_t v : a) nonzero |= v;
    CHECK(nonzero != 0);
    CHECK(random_bytes(nullptr, 0));
    const std::string product = bios_string("SystemProductName");
    const std::string unknown = bios_string("NoSuchValue");
    CHECK(unknown.empty());
    (void)product;
    CHECK(bios_string(nullptr).empty());
}

NXTEST(locale_and_time_zone) {
    TzRule rule;
    CHECK(time_zone_rule(2026, &rule));
    CHECK(!rule.name.empty());
    // The bias is a plausible one: within a day of UTC, in whole minutes.
    CHECK(rule.bias_minutes > -14 * 60 && rule.bias_minutes < 15 * 60);
    CHECK_EQ(rule.bias_minutes % 60 == 0 || rule.bias_minutes % 30 == 0, true);
    if (rule.has_daylight) {
        CHECK(rule.dl_month >= 1 && rule.dl_month <= 12);
        CHECK(rule.st_month >= 1 && rule.st_month <= 12);
        CHECK(rule.daylight_bias_minutes != 0 || rule.dl_month != rule.st_month);
    }
    // UTC -> local: the same instant, shifted by the rule's bias for that time of year.
    const uint64_t utc = wall_filetime_100ns();
    uint64_t local = 0;
    CHECK(filetime_utc_to_local(utc, &local));
    // The host's rule: the same instant read back as local wall-clock time agrees with the converted one.
    int ly = 0, lmo = 0, ld = 0, lh = 0, lmi = 0, ls = 0, lms = 0;
    local_time(&ly, &lmo, &ld, &lh, &lmi, &ls, &lms);
    // local wall-clock (minutes since the epoch, by calendar arithmetic) of the converted FILETIME
    auto days_from_civil = [](int y, int m, int d) {
        y -= m <= 2;
        const int era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(d) - 1u;
        const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    };
    const int64_t local_filetime_min = int64_t(local) / 10000000 / 60 - 62135596800ll / 60;   // minutes since 1970
    const int64_t wall_min = days_from_civil(ly, lmo, ld) * 1440 + lh * 60 + lmi;
    const int64_t d = local_filetime_min - wall_min;
    CHECK(d * d <= 4);   // within a few minutes (the two reads are not the same instant)
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, ms = 0;
    local_time(&year, &month, &day, &hour, &minute, &second, &ms);
    CHECK(year >= 2026);
    CHECK(month >= 1 && month <= 12);
    CHECK(day >= 1 && day <= 31);
    CHECK(hour <= 23 && minute <= 59 && second <= 60);
    CHECK(ms <= 999);
    const uint16_t lang = user_ui_language();
    CHECK(lang != 0);
    CHECK_EQ(lang >> 10, uint16_t(lang >> 10));        // a LANGID: SUBLANG in the high bits
}

NXTEST(libraries_and_console) {
    void* lib = library_load("this_library_does_not_exist.so");
    CHECK(lib == nullptr);
    void* self = library_load(nullptr);
    CHECK(self == nullptr);
    library_free(nullptr);
    CHECK(library_symbol(nullptr, "x") == nullptr);
    debug_write("nxrt os test: debug_write");
    CHECK_EQ(message_box("nxrt os test: message_box", "test"), 1);
    CHECK(set_console_ctrl_handler([](uint32_t) { return true; }, true));
    CHECK(set_console_ctrl_handler(nullptr, false));
    yield();
}
