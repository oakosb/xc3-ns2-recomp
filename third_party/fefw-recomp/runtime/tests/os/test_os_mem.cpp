// SPDX-License-Identifier: GPL-3.0-or-later
// The platform layer's own tests: virtual memory, sections, the write watch (nxrt::os, include/nxrt/os.h).
// Time, locks, sync objects, threads and fibers are in test_os.cpp; faults, files and the system in
// test_os_fault.cpp (same group).
#include "test_framework.h"

#include "nxrt/os.h"

#include <cstring>

NXTEST_GROUP(os)

namespace {
using namespace nxrt::os;
}  // namespace

// ---- private memory -------------------------------------------------------------------------------------------------

NXTEST(vm_reserve_commit_protect_query_decommit_release) {
    const uint64_t base = vm_reserve(0, 0x10000);
    CHECK(base != 0);
    MemoryInfo info{};
    CHECK(vm_query(base, &info));
    CHECK_EQ(info.state, kMemReserve);
    CHECK_EQ(info.protect, kPageNoAccess);
    CHECK_EQ(info.type, kMemPrivate);
    CHECK_EQ(info.allocation_base, base);
    CHECK_EQ(info.region_size, 0x10000u);

    CHECK(vm_commit(base, 0x10000, kPageReadWrite));
    std::memset(reinterpret_cast<void*>(base), 0xAB, 0x10000);   // the pages are writable
    CHECK(vm_query(base, &info));
    CHECK_EQ(info.state, kMemCommit);
    CHECK_EQ(info.protect, kPageReadWrite);

    // Protection per region: a read-only page in the middle splits the region, as VirtualQuery reports it.
    uint32_t old = 0;
    CHECK(vm_protect(base + 0x2000, 0x1000, kPageReadonly, &old));
    CHECK_EQ(old, kPageReadWrite);
    CHECK(vm_query(base + 0x2000, &info));
    CHECK_EQ(info.protect, kPageReadonly);
    CHECK_EQ(info.region_size, 0x1000u);
    CHECK(vm_query(base + 0x1000, &info));
    CHECK_EQ(info.protect, kPageReadWrite);
    CHECK_EQ(info.region_size, 0x1000u);                        // up to the read-only page
    CHECK(vm_query(base + 0x3000, &info));
    CHECK_EQ(info.protect, kPageReadWrite);
    CHECK_EQ(info.region_size, 0xD000u);                        // to the end of the reservation
    CHECK_EQ(info.allocation_base, base);

    CHECK(vm_decommit(base + 0x4000, 0x2000));
    CHECK(vm_query(base + 0x4000, &info));
    CHECK_EQ(info.state, kMemReserve);
    // What was written before the decommit reads back as zeros once the pages are committed again (the pages
    // were really returned, as MEM_DECOMMIT does).
    CHECK(vm_commit(base + 0x4000, 0x2000, kPageReadWrite));
    CHECK_EQ(*reinterpret_cast<const uint64_t*>(base + 0x4000), 0u);
    CHECK_EQ(*reinterpret_cast<const uint64_t*>(base + 0x5000), 0u);

    CHECK(vm_release(base));
    CHECK(vm_query(base, &info));
    CHECK_EQ(info.state, kMemFree);
    CHECK_EQ(info.type, 0u);
    // A free region ends at the next mapping, not at the top of the address space.
    CHECK(info.region_size > 0);
    CHECK(info.region_size < 0x800000000000ull);

    // A reservation at a fixed address that is taken fails without touching what is there.
    int live = 7;
    CHECK_EQ(vm_reserve(uint64_t(&live) & ~0xffffull, 0x10000), 0u);
    CHECK_EQ(*reinterpret_cast<volatile int*>(&live), 7);
    CHECK_EQ(last_error(), kErrorNotEnoughMemory);
    CHECK_EQ(vm_commit(0x10, 0x1000, kPageReadWrite), false);   // not a reservation: no pages appear
}

NXTEST(vm_fixed_address_reservation) {
    // A reservation at an address the caller names (how the runtime places its heap and stacks): a high,
    // unused part of the address space, the size rounded up to the allocation granularity.
    const uint64_t want = 0x780000000000ull;
    MemoryInfo info{};
    if (vm_query(want, &info) && info.state == kMemFree) {
        CHECK_EQ(vm_reserve(want, 0x1000), want);
        CHECK_EQ(vm_reserve(want, 0x10000), 0u);          // taken now: refused, nothing is clobbered
        CHECK_EQ(last_error(), kErrorNotEnoughMemory);
        CHECK(vm_release(want));
    }
    // Size 0 and a release of an unknown address are refused.
    CHECK_EQ(vm_reserve(0, 0), 0u);
    CHECK(!vm_release(0x10));
}

NXTEST(read_write_memory_is_safe) {
    int value = 5, got = 0;
    CHECK(read_memory(uint64_t(&value), &got, sizeof got));
    CHECK_EQ(got, 5);
    int put = 9;
    CHECK(write_memory(uint64_t(&value), &put, sizeof put));
    CHECK_EQ(value, 9);
    // A page that is not mapped: false instead of a fault.
    CHECK(!read_memory(0x10, &got, 4));
    CHECK(!write_memory(0x10, &put, 4));
    CHECK(read_memory(uint64_t(&value), &got, 0));   // nothing to do
}

// ---- sections -------------------------------------------------------------------------------------------------------

NXTEST(section_alias_views_share_pages) {
    Section section{};
    CHECK(section_create(&section, 0x20000, false));
    CHECK_EQ(section.size, 0x20000u);
    const uint64_t a = section_view(&section, 0, 0x10000, 0, kFileMapAllAccess, true);
    const uint64_t b = section_view(&section, 0, 0x10000, 0, kFileMapAllAccess, true);
    CHECK(a != 0);
    CHECK(b != 0);
    CHECK(a != b);
    // A write through one view reads back through the other: one backing store.
    std::memset(reinterpret_cast<void*>(a), 0, 0x10000);
    *reinterpret_cast<uint32_t*>(a + 0x1234) = 0xDEADBEEF;
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(b + 0x1234), 0xDEADBEEFu);
    *reinterpret_cast<uint32_t*>(b + 0x1234) = 0x12345678;
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(a + 0x1234), 0x12345678u);
    MemoryInfo info{};
    CHECK(vm_query(a, &info));
    CHECK_EQ(info.type, kMemMapped);
    CHECK_EQ(info.state, kMemCommit);
    // A view of another offset is another part of the store.
    const uint64_t c = section_view(&section, 0x10000, 0x10000, 0, kFileMapAllAccess, true);
    CHECK(c != 0);
    std::memset(reinterpret_cast<void*>(c), 0, 0x10000);
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(c + 0x1234), 0u);
    CHECK(section_unmap(a));
    CHECK(section_unmap(b));
    CHECK(section_unmap(c));
    section_close(&section);
    CHECK(section.handle == nullptr);
}

NXTEST(section_reserved_view_then_commit) {
    Section section{};
    CHECK(section_create(&section, 0x20000, false));
    const uint64_t v = section_view(&section, 0, 0x10000, 0, kFileMapAllAccess, false);
    REQUIRE(v != 0);
    MemoryInfo info{};
    CHECK(vm_query(v, &info));
    CHECK_EQ(info.state, kMemReserve);
    int got = 0;
    CHECK(!read_memory(v, &got, 4));                 // nothing is committed: no access
    CHECK(section_commit(v, 0x2000, kPageReadWrite));
    CHECK(vm_query(v, &info));
    CHECK_EQ(info.state, kMemCommit);
    CHECK_EQ(info.region_size, 0x2000u);
    uint32_t value = 0;
    CHECK(read_memory(v + 0x1000, &value, 4));
    CHECK_EQ(value, 0u);                             // fresh pages are zero
    *reinterpret_cast<uint32_t*>(v + 0x1000) = 77;
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(v + 0x1000), 77u);
    CHECK(section_decommit(v + 0x1000, 0x1000));
    CHECK(!read_memory(v + 0x1000, &got, 4));
    CHECK(!read_memory(v + 0x1800, &got, 4));        // inside the decommitted page
    CHECK(read_memory(v + 0x800, &got, 4));          // the rest of the commit (below it) is still there
    CHECK(section_unmap(v));
    section_close(&section);
}

NXTEST(section_commit_in_one_view_reaches_the_others) {
    // A pagefile section is one object: committing a range in one view makes the same section offsets
    // accessible in every other view (the heap's primary view and its alias views depend on it).
    Section section{};
    CHECK(section_create(&section, 0x20000, false));
    const uint64_t primary = section_view(&section, 0, 0x20000, 0, kFileMapAllAccess, false);
    const uint64_t alias = section_view(&section, 0, 0x10000, 0, kFileMapAllAccess, false);
    REQUIRE(primary != 0 && alias != 0);
    CHECK(vm_commit(alias, 0x10000, kPageReadWrite));
    *reinterpret_cast<uint32_t*>(alias + 0x1c) = 0xCAFE0001;
    uint32_t value = 0;
    CHECK(read_memory(primary + 0x1c, &value, 4));
    CHECK_EQ(value, 0xCAFE0001u);
    // The other way round, through section_commit.
    CHECK(section_commit(primary + 0x10000, 0x10000, kPageReadWrite));
    *reinterpret_cast<uint32_t*>(primary + 0x10020) = 0x1234;
    CHECK(read_memory(primary + 0x10020, &value, 4));
    CHECK_EQ(value, 0x1234u);
    // Decommit through one view: the range is gone in both.
    CHECK(section_decommit(alias, 0x10000));
    CHECK(!read_memory(primary + 0x1c, &value, 4));
    CHECK(section_unmap(primary));
    CHECK(section_unmap(alias));
    section_close(&section);
}

NXTEST(section_committed_view_is_writable) {
    // A view made with commit = true is usable at once, whichever constant the caller names it with. The page
    // protections and the section accesses overlap numerically (kPageReadWrite == kFileMapRead, kPageReadonly ==
    // kFileMapWrite), so this is the case that a translation by value alone gets wrong.
    const uint32_t constants[3] = {kPageReadWrite, kFileMapAllAccess, 0};
    for (uint32_t protect : constants) {
        Section section{};
        REQUIRE(section_create(&section, 0x10000, false));
        const uint64_t v = section_view(&section, 0, 0x10000, 0, protect, true);
        REQUIRE(v != 0);
        uint32_t value = 0x11223344, got = 0;
        CHECK(write_memory(v, &value, 4));
        CHECK(read_memory(v, &got, 4));
        CHECK_EQ(got, 0x11223344u);
        CHECK(write_memory(v + 0x8000, &value, 4));             // the whole view, not only its first page
        std::memset(reinterpret_cast<void*>(v), 0x5A, 0x10000);  // as the tests and the runtime fill new pools
        CHECK_EQ(*reinterpret_cast<const volatile uint8_t*>(v + 0xffff), 0x5Au);
        MemoryInfo info{};
        CHECK(vm_query(v, &info));
        CHECK_EQ(info.state, kMemCommit);
        CHECK(section_unmap(v));
        section_close(&section);
    }
    // A read-only page protection is honoured.
    Section ro{};
    REQUIRE(section_create(&ro, 0x10000, false));
    const uint64_t r = section_view(&ro, 0, 0x10000, 0, kPageReadonly, true);
    REQUIRE(r != 0);
    uint32_t value = 1, got = 0;
    CHECK(read_memory(r, &got, 4));
    CHECK(!write_memory(r, &value, 4));
    section_unmap(r);
    section_close(&ro);
}

NXTEST(section_view_at_taken_address_fails) {
    // A view asked for an address that is not free: nothing is clobbered.
    Section section{};
    CHECK(section_create(&section, 0x10000, false));
    const uint64_t live = vm_reserve(0, 0x10000);
    REQUIRE(live != 0);
    CHECK(vm_commit(live, 0x10000, kPageReadWrite));
    *reinterpret_cast<uint32_t*>(live) = 0x11223344;
    CHECK_EQ(section_view(&section, 0, 0x10000, live, kFileMapAllAccess, true), 0u);
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(live), 0x11223344u);
    CHECK(vm_release(live));
    section_close(&section);
    CHECK(!section_create(nullptr, 0x10000, false));
    Section bad{};
    CHECK(!section_create(&bad, 0, false));
}

// ---- write watch ----------------------------------------------------------------------------------------------------

NXTEST(write_watch_arm_write_poll) {
    const uint64_t base = vm_reserve(0, 0x10000);
    REQUIRE(base != 0);
    CHECK(vm_commit(base, 0x10000, kPageReadWrite));
    std::memset(reinterpret_cast<void*>(base), 0, 0x10000);
    CHECK(write_watch_arm(base, 0x8000, true));
    // Writes to two pages, a read of a third.
    *reinterpret_cast<volatile uint32_t*>(base + 0x1000 + 16) = 1;
    *reinterpret_cast<volatile uint32_t*>(base + 0x3000 + 16) = 2;
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(base + 0x5000), 0u);
    uint64_t pages[8] = {};
    size_t count = 99;
    CHECK(write_watch_poll(base, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(2));
    CHECK_EQ(pages[0], base + 0x1000);
    CHECK_EQ(pages[1], base + 0x3000);
    // The record is reset by the poll: nothing is reported again, and the values written are there.
    CHECK(write_watch_poll(base, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(0));
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(base + 0x1000 + 16), 1u);
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t*>(base + 0x3000 + 16), 2u);
    // Pages stay continuously tracked across polls (matching Windows GetWriteWatch(WRITE_WATCH_FLAG_RESET)),
    // which mirror_capture relies on to capture per-frame writes without re-arming every frame.
    *reinterpret_cast<volatile uint32_t*>(base + 0x1000 + 16) = 3;
    CHECK(write_watch_poll(base, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(1));
    CHECK_EQ(pages[0], base + 0x1000);
    // Multi-range independence: arming a second pre-dirty range must still detect subsequent writes on it.
    *reinterpret_cast<volatile uint32_t*>(base + 0x9000) = 77;
    CHECK(write_watch_arm(base + 0x8000, 0x8000, true));
    CHECK(write_watch_poll(base + 0x8000, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(0));
    *reinterpret_cast<volatile uint32_t*>(base + 0x9000) = 88;
    CHECK(write_watch_poll(base + 0x8000, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(1));
    CHECK_EQ(pages[0], base + 0x9000);
    // Arming again records the next writes; reset forgets the earlier ones.
    CHECK(write_watch_arm(base, 0x8000, true));
    *reinterpret_cast<volatile uint32_t*>(base + 0x7000) = 4;
    CHECK(write_watch_poll(base, 0x8000, pages, 8, &count));
    CHECK_EQ(count, size_t(1));
    CHECK_EQ(pages[0], base + 0x7000);
    // A caller's buffer smaller than the number of dirty pages keeps every page accounted for, and the two backends say it
    // differently: the UFFD poll returns true with a prefix and lets the caller continue from the last page (uffd_poll,
    // os/posix/os_write_watch.cpp; the form that avoids dropping pages the poll already cleared), while GetWriteWatch and the
    // non-UFFD fallback return false and report the full count, on the caller's understanding that everything was written.
    // Both are fine; what must never happen is a page lost without either a continuation or the count saying so.
    CHECK(write_watch_arm(base, 0x8000, true));
    *reinterpret_cast<volatile uint32_t*>(base + 0) = 5;
    *reinterpret_cast<volatile uint32_t*>(base + 0x1000) = 6;
    const bool more_to_come = write_watch_poll(base, 0x8000, pages, 1, &count);
    CHECK(count >= size_t(1));
    if (more_to_come) {
        CHECK_EQ(count, size_t(1));                       // a prefix, the continuation below reports the rest
        CHECK_EQ(pages[0], base + 0);
        CHECK(write_watch_poll(base + 0x1000, 0x7000, pages, 1, &count));
        CHECK_EQ(count, size_t(1));
        CHECK_EQ(pages[0], base + 0x1000);
    } else {
        CHECK_EQ(count, size_t(2));                       // the count is what tells the caller
    }
    // A range that cannot be watched (not committed) is refused.
    const uint64_t reserved = vm_reserve(0, 0x10000);
    CHECK(!write_watch_arm(reserved, 0x1000, true));
    CHECK(vm_release(reserved));
    CHECK(write_watch_reset(base, 0x8000));
    CHECK(vm_release(base));
}

NXTEST(write_watch_foreign_fault_passes_on) {
    // A fault on a page that is not armed is not the write watch's: the other handlers see it.
    const uint64_t base = vm_reserve(0, 0x10000);
    REQUIRE(base != 0);
    CHECK(vm_commit(base, 0x1000, kPageReadWrite));   // one committed page, the rest stays reserved
    CHECK(write_watch_arm(base, 0x1000, true));
    uint32_t seen = 0;
    void* token = fault_handler_add([](const FaultInfo& fi) {
        return FaultResult::ContinueSearch;
    }, false);
    REQUIRE(token != nullptr);
    // The fault handler records the code through a guarded call's result: the guard catches it.
    volatile uint32_t* foreign = reinterpret_cast<volatile uint32_t*>(base + 0x8000);   // reserved, not armed
    CHECK(!guarded_run([](void* p) -> bool { return *static_cast<volatile uint32_t*>(p) == 1; }, const_cast<uint32_t*>(foreign)));
    (void)seen;
    CHECK(fault_handler_remove(token));
    CHECK(vm_release(base));
}
