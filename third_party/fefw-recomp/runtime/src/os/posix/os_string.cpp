// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: strict UTF-8 <-> UTF-32 (wchar_t) conversion and case-insensitive comparison.
#include "os_posix.h"

#include <cctype>
#include <cstring>

namespace nxrt::os {
namespace {

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(char(cp));
    } else if (cp < 0x800) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

// Decodes one code point at s[i]; advances i. Returns false on malformed input (overlong, surrogate, out of
// range, a truncated or bad continuation byte): the strictness of MB_ERR_INVALID_CHARS.
bool next_cp(const char* s, size_t len, size_t& i, uint32_t& cp) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        cp = c;
        ++i;
        return true;
    }
    int n = 0;
    uint32_t v = 0;
    uint32_t minimum = 0;
    if ((c & 0xE0) == 0xC0) {
        n = 1;
        v = c & 0x1F;
        minimum = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        n = 2;
        v = c & 0x0F;
        minimum = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        n = 3;
        v = c & 0x07;
        minimum = 0x10000;
    } else {
        return false;                                  // a continuation byte or an F8..FF lead
    }
    if (i + size_t(n) >= len) return false;            // truncated (the last byte may be the terminator)
    for (int k = 1; k <= n; ++k) {
        const unsigned char cc = static_cast<unsigned char>(s[i + size_t(k)]);
        if ((cc & 0xC0) != 0x80) return false;
        v = (v << 6) | (cc & 0x3F);
    }
    if (v < minimum || v > 0x10FFFF) return false;     // overlong or out of range
    if (v >= 0xD800 && v <= 0xDFFF) return false;      // a surrogate is not a character
    cp = v;
    i += size_t(n) + 1;
    return true;
}

}  // namespace

bool utf8_to_wide(const std::string& in, std::wstring& out) {
    out.clear();
    size_t i = 0;
    while (i < in.size()) {
        uint32_t cp = 0;
        if (!next_cp(in.data(), in.size(), i, cp)) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<wchar_t>(cp));       // wchar_t is UTF-32 on Linux
    }
    return true;
}

bool wide_to_utf8(const std::wstring& in, std::string& out) {
    out.clear();
    for (wchar_t wc : in) {
        const uint32_t cp = static_cast<uint32_t>(wc);
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.clear();
            return false;
        }
        append_utf8(out, cp);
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
