// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal C++20 std::atomic_ref replacement for NDK libc++ releases that do not ship it (NDK r27 / LLVM 18).
// The runtime only takes references to plain 32/64-bit integer words; GCC/Clang's __atomic builtins lower to the same
// LSE/LL-SC sequences on arm64 and to lock-prefixed instructions on x86-64.
#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace nxrt {

template <class T>
class atomic_ref {
    static_assert(std::is_integral_v<T> && (sizeof(T) == 4 || sizeof(T) == 8),
                  "nxrt::atomic_ref supports 32- and 64-bit integer words");

public:
    explicit atomic_ref(T& object) noexcept : p_(&object) {}
    atomic_ref(const atomic_ref&) = delete;
    atomic_ref& operator=(const atomic_ref&) = delete;

    T load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
        return __atomic_load_n(p_, static_cast<int>(order));
    }
    void store(T value, std::memory_order order = std::memory_order_seq_cst) const noexcept {
        __atomic_store_n(p_, value, static_cast<int>(order));
    }
    T fetch_add(T value, std::memory_order order = std::memory_order_seq_cst) const noexcept {
        return __atomic_fetch_add(p_, value, static_cast<int>(order));
    }
    T exchange(T value, std::memory_order order = std::memory_order_seq_cst) const noexcept {
        return __atomic_exchange_n(p_, value, static_cast<int>(order));
    }
    bool compare_exchange_strong(T& expected, T desired, std::memory_order success,
                                 std::memory_order failure) const noexcept {
        return __atomic_compare_exchange_n(p_, &expected, desired, false, static_cast<int>(success),
                                           static_cast<int>(failure));
    }

private:
    T* p_;
};

}  // namespace nxrt
