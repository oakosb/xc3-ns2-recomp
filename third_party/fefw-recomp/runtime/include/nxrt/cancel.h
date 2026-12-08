// SPDX-License-Identifier: GPL-3.0-or-later
// A cancellation flag for work a caller may abandon (a scan, a probe loop a guest asked to stop).
//
// Why not std::stop_token: the Windows package builds its runtime libraries with llvm-mingw and links the
// result with the zig it bundles (lib/c/... zig 0.14.0, whose libc++ is clang 19). <stop_token> needs
// _LIBCPP_HAS_THREADS, and it is absent from that libc++ entirely, so the amiibo service could not be
// compiled for the package at all. This type is the whole of what the call sites use - a token whose
// stop_requested() a cooperative loop polls - and it needs only <atomic>, which every libc++ has.
#pragma once

#include <atomic>
#include <memory>

namespace nxrt {

// The shared "please stop" bit. Held by the caller that starts the work and read by the work itself.
class CancelSource {
public:
    void request_stop() { flag_->store(true, std::memory_order_relaxed); }
    bool stop_requested() const { return flag_->load(std::memory_order_relaxed); }

    struct Token {
        // True once request_stop() has been called on the source this token came from. A default-constructed
        // token never asks to stop, so a call site that has no source to hand keeps its old behaviour.
        bool stop_requested() const { return flag_ && flag_->load(std::memory_order_relaxed); }
        std::shared_ptr<std::atomic<bool>> flag_;
    };
    Token token() const { return Token{flag_}; }

private:
    std::shared_ptr<std::atomic<bool>> flag_ = std::make_shared<std::atomic<bool>>(false);
};

using CancelToken = CancelSource::Token;

}  // namespace nxrt
