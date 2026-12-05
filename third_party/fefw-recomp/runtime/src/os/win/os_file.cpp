// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: files. Paths are UTF-8 at the API edge and UTF-16 at the system calls.
#include "os_win.h"

#include <cstring>
#include <filesystem>
#include <iterator>

namespace fs = std::filesystem;

namespace nxrt::os {

File::~File() { close(); }

File::File(File&& o) noexcept : handle_(o.handle_) { o.handle_ = kInvalid; }

File& File::operator=(File&& o) noexcept {
    if (this != &o) {
        close();
        handle_ = o.handle_;
        o.handle_ = kInvalid;
    }
    return *this;
}

bool File::open(const std::string& path, char access, bool write_through) {
    close();
    DWORD da = 0, disp = 0;
    switch (access) {
        case 'r': da = GENERIC_READ; disp = OPEN_EXISTING; break;
        case 'w': da = GENERIC_WRITE; disp = CREATE_ALWAYS; break;
        case 'a': da = GENERIC_READ | GENERIC_WRITE; disp = OPEN_ALWAYS; break;
        case 'o': da = GENERIC_READ | GENERIC_WRITE; disp = OPEN_EXISTING; break;
        default:
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
    }
    HANDLE h = CreateFileW(widen(path).c_str(), da, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disp,
                           write_through ? FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH : FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    handle_ = uint64_t(h);
    return true;
}

void File::close() {
    if (handle_ == kInvalid) return;
    CloseHandle(HANDLE(handle_));
    handle_ = kInvalid;
}

uint64_t File::size() const {
    if (handle_ == kInvalid) return kInvalid;
    LARGE_INTEGER li;
    if (!GetFileSizeEx(HANDLE(handle_), &li)) return kInvalid;
    return uint64_t(li.QuadPart);
}

bool File::resize(uint64_t size) {
    if (handle_ == kInvalid) return false;
    // SetEndOfFile cuts or extends the file at the current position.
    LARGE_INTEGER li;
    li.QuadPart = LONGLONG(size);
    if (!SetFilePointerEx(HANDLE(handle_), li, nullptr, FILE_BEGIN)) return false;
    return SetEndOfFile(HANDLE(handle_)) != 0;
}

size_t File::read_at(uint64_t offset, void* dst, size_t n) {
    if (handle_ == kInvalid || !dst) return 0;
    OVERLAPPED ov{};
    ov.Offset = DWORD(offset & 0xFFFFFFFFu);
    ov.OffsetHigh = DWORD(offset >> 32);
    DWORD got = 0;
    if (!ReadFile(HANDLE(handle_), dst, DWORD(n), &got, &ov)) return 0;
    return size_t(got);
}

size_t File::write_at(uint64_t offset, const void* src, size_t n) {
    if (handle_ == kInvalid || !src) return 0;
    OVERLAPPED ov{};
    ov.Offset = DWORD(offset & 0xFFFFFFFFu);
    ov.OffsetHigh = DWORD(offset >> 32);
    DWORD put = 0;
    if (!WriteFile(HANDLE(handle_), src, DWORD(n), &put, &ov)) return 0;
    return size_t(put);
}

bool File::flush() {
    return handle_ != kInvalid && FlushFileBuffers(HANDLE(handle_)) != 0;
}

// ---- disposition helpers -------------------------------------------------------------------------------------------

static std::wstring w(const std::string& s) { return widen(s); }

bool file_exists(const std::string& path) { return GetFileAttributesW(w(path).c_str()) != INVALID_FILE_ATTRIBUTES; }

bool dir_exists(const std::string& path) {
    const DWORD a = GetFileAttributesW(w(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool file_delete(const std::string& path) { return DeleteFileW(w(path).c_str()) != 0; }

bool dir_create(const std::string& path) {
    // Creates the folder and its parents, one level at a time.
    std::wstring p = w(path);
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    for (size_t i = 3; i <= p.size(); ++i) {
        if (i < p.size() && p[i] != L'\\' && p[i] != L'/') continue;
        const std::wstring part = p.substr(0, i);
        if (!CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return dir_exists(path);
}

bool file_move_replace(const std::string& from, const std::string& to) {
    return MoveFileExW(w(from).c_str(), w(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool file_copy(const std::string& from, const std::string& to, bool fail_if_exists) {
    return CopyFileW(w(from).c_str(), w(to).c_str(), fail_if_exists ? TRUE : FALSE) != 0;
}

uint64_t file_mtime_100ns(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(w(path).c_str(), GetFileExInfoStandard, &a)) return 0;
    return (uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
}

bool file_times_100ns(const std::string& path, uint64_t* created, uint64_t* accessed, uint64_t* modified) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(w(path).c_str(), GetFileExInfoStandard, &a)) return false;
    if (created) *created = (uint64_t(a.ftCreationTime.dwHighDateTime) << 32) | a.ftCreationTime.dwLowDateTime;
    if (accessed) *accessed = (uint64_t(a.ftLastAccessTime.dwHighDateTime) << 32) | a.ftLastAccessTime.dwLowDateTime;
    if (modified) *modified = (uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    return true;
}

std::string temp_dir() {
    wchar_t buf[MAX_PATH + 1];
    const DWORD n = GetTempPathW(DWORD(std::size(buf)), buf);
    if (n == 0) return std::string(".");
    std::wstring s(buf, n);
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return narrow(s);
}

std::string full_path(const std::string& path) {
    const std::wstring in = w(path);
    const DWORD need = GetFullPathNameW(in.c_str(), 0, nullptr, nullptr);
    if (need == 0) return std::string();
    std::wstring out(need, L'\0');
    const DWORD n = GetFullPathNameW(in.c_str(), need, out.data(), nullptr);
    if (n == 0) return std::string();
    out.resize(n);
    return narrow(out);
}

std::string env_var(const std::string& name) {
    wchar_t buf[4096];
    const DWORD n = GetEnvironmentVariableW(w(name).c_str(), buf, DWORD(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return std::string();
    return narrow(std::wstring(buf, n));
}

bool remove_tree(const std::string& path) {
    // Recursively, read-only files included (a scratch folder is the runtime's own).
    const std::wstring p = w(path);
    std::error_code ec;
    if (!fs::exists(fs::path(p), ec)) return true;
    fs::remove_all(fs::path(p), ec);
    return !ec;
}

}  // namespace nxrt::os
