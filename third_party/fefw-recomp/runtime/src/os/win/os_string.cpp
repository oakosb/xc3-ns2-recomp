// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: strict UTF-8 <-> UTF-16 conversion and case-insensitive comparison.
#include "os_win.h"

#include <cctype>

namespace nxrt::os {

bool utf8_to_wide(const std::string& in, std::wstring& out) {
    out.clear();
    if (in.empty()) return true;
    // MB_ERR_INVALID_CHARS: a malformed sequence fails instead of becoming U+FFFD.
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), int(in.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(size_t(n));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), int(in.size()), out.data(), n) != n) {
        out.clear();
        return false;
    }
    return true;
}

bool wide_to_utf8(const std::wstring& in, std::string& out) {
    out.clear();
    if (in.empty()) return true;
    // WC_ERR_INVALID_CHARS: an unpaired surrogate fails instead of being replaced.
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.data(), int(in.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(size_t(n));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.data(), int(in.size()), out.data(), n, nullptr, nullptr) != n) {
        out.clear();
        return false;
    }
    return true;
}

bool equals_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char x = static_cast<unsigned char>(a[i]), y = static_cast<unsigned char>(b[i]);
        if (x == y) continue;
        const auto lower = [](unsigned char c) -> unsigned char { return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c; };
        if (lower(x) != lower(y)) return false;
    }
    return true;
}

}  // namespace nxrt::os
