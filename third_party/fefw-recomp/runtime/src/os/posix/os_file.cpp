// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: files. A File is a positional-access descriptor (pread / pwrite are safe from several
// threads); paths are UTF-8 byte strings at the system call edge.
#include "os_posix.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <linux/stat.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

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
    (void)write_through;   // O_SYNC would slow every save write down; flush() is fsync when it is wanted
    int flags;
    mode_t mode = 0644;
    switch (access) {
        case 'r': flags = O_RDONLY; break;
        case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
        case 'a': flags = O_RDWR | O_CREAT; break;
        case 'o': flags = O_RDWR; break;
        default:
            set_last_error(kErrorInvalidParameter);
            return false;
    }
    const int fd = ::open(path.c_str(), flags | O_CLOEXEC, mode);
    if (fd < 0) {
        posix_detail::set_error_from_errno(errno);
        return false;
    }
    handle_ = uint64_t(fd);
    return true;
}

void File::close() {
    if (handle_ == kInvalid) return;
    ::close(int(handle_));
    handle_ = kInvalid;
}

uint64_t File::size() const {
    if (handle_ == kInvalid) return kInvalid;
    struct stat st;
    if (fstat(int(handle_), &st) != 0) return kInvalid;
    return uint64_t(st.st_size);
}

bool File::resize(uint64_t size) {
    if (handle_ == kInvalid) {
        set_last_error(kErrorInvalidHandle);
        return false;
    }
    if (ftruncate(int(handle_), off_t(size)) != 0) {
        posix_detail::set_error_from_errno(errno);
        return false;
    }
    return true;
}

size_t File::read_at(uint64_t offset, void* dst, size_t n) {
    if (handle_ == kInvalid || !dst) return 0;
    size_t done = 0;
    while (done < n) {
        const ssize_t r = pread(int(handle_), static_cast<char*>(dst) + done, n - done, off_t(offset + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            posix_detail::set_error_from_errno(errno);
            break;
        }
        if (r == 0) {
            set_last_error(kErrorHandleEof);
            break;
        }
        done += size_t(r);
    }
    return done;
}

size_t File::write_at(uint64_t offset, const void* src, size_t n) {
    if (handle_ == kInvalid || !src) return 0;
    size_t done = 0;
    while (done < n) {
        const ssize_t r = pwrite(int(handle_), static_cast<const char*>(src) + done, n - done, off_t(offset + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            posix_detail::set_error_from_errno(errno);
            break;
        }
        done += size_t(r);
    }
    return done;
}

bool File::flush() {
    if (handle_ == kInvalid) return false;
    if (fsync(int(handle_)) != 0) {
        posix_detail::set_error_from_errno(errno);
        return false;
    }
    return true;
}

// ---- disposition helpers -------------------------------------------------------------------------------------------

static bool set_from_fs_error(const std::error_code& ec) {
    posix_detail::set_error_from_errno(ec.value() ? ec.value() : EINVAL);
    return false;
}

bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::is_regular_file(fs::path(path), ec);
}

bool dir_exists(const std::string& path) {
    std::error_code ec;
    return fs::is_directory(fs::path(path), ec);
}

bool file_delete(const std::string& path) {
    std::error_code ec;
    const bool removed = fs::remove(fs::path(path), ec);
    if (ec) return set_from_fs_error(ec);
    if (!removed) {
        // Nothing was there (or it was a folder that is not empty).
        set_last_error(fs::is_directory(fs::path(path)) ? kErrorAccessDenied : kErrorFileNotFound);
        return false;
    }
    return true;
}

bool dir_create(const std::string& path) {
    // Creates the folder and the parents on the way (the runtime's folders are nested).
    std::error_code ec;
    fs::create_directories(fs::path(path), ec);
    if (ec) {
        if (dir_exists(path)) return true;
        return set_from_fs_error(ec);
    }
    return true;
}

bool file_move_replace(const std::string& from, const std::string& to) {
    // rename(2) replaces the target atomically on the same file system.
    std::error_code ec;
    fs::rename(fs::path(from), fs::path(to), ec);
    if (!ec) return true;
    return set_from_fs_error(ec);
}

bool file_copy(const std::string& from, const std::string& to, bool fail_if_exists) {
    std::error_code ec;
    const fs::copy_options opt = fail_if_exists ? fs::copy_options::none : fs::copy_options::overwrite_existing;
    const bool copied = fs::copy_file(fs::path(from), fs::path(to), opt, ec);
    if (copied) return true;
    return set_from_fs_error(ec);
}

uint64_t file_mtime_100ns(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return 0;
    // Seconds and nanoseconds since the epoch -> 100 ns since 1601.
    const uint64_t ns = uint64_t(st.st_mtim.tv_sec) * 1000000000ull + uint64_t(st.st_mtim.tv_nsec);
    return ns / 100 + posix_detail::kUnixEpochFiletime;
}

namespace {
uint64_t filetime_of(const timespec& ts) {
    const uint64_t ns = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
    return ns / 100 + posix_detail::kUnixEpochFiletime;
}
}  // namespace

bool file_times_100ns(const std::string& path, uint64_t* created, uint64_t* accessed, uint64_t* modified) {
    if (created) *created = 0;
    if (accessed) *accessed = 0;
    if (modified) *modified = 0;
    // statx: the birth time when the file system records one (btime); else the modification time is reported.
    struct statx sx;
    if (syscall(SYS_statx, AT_FDCWD, path.c_str(), 0, STATX_ALL, &sx) == 0) {
        const uint64_t m = (uint64_t(sx.stx_mtime.tv_sec) * 1000000000ull + sx.stx_mtime.tv_nsec) / 100 + posix_detail::kUnixEpochFiletime;
        if (modified) *modified = m;
        if (accessed) *accessed = (uint64_t(sx.stx_atime.tv_sec) * 1000000000ull + sx.stx_atime.tv_nsec) / 100 + posix_detail::kUnixEpochFiletime;
        uint64_t c = m;
        if (sx.stx_mask & STATX_BTIME) c = (uint64_t(sx.stx_btime.tv_sec) * 1000000000ull + sx.stx_btime.tv_nsec) / 100 + posix_detail::kUnixEpochFiletime;
        else if (sx.stx_mask & STATX_CTIME) c = (uint64_t(sx.stx_ctime.tv_sec) * 1000000000ull + sx.stx_ctime.tv_nsec) / 100 + posix_detail::kUnixEpochFiletime;
        if (created) *created = c;
        return true;
    }
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return false;
    if (modified) *modified = filetime_of(st.st_mtim);
    if (accessed) *accessed = filetime_of(st.st_atim);
    if (created) *created = filetime_of(st.st_ctim);
    return true;
}

std::string temp_dir() {
    const char* t = std::getenv("TMPDIR");
    if (t && *t) {
        std::string s = t;
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    }
    return "/tmp";
}

std::string full_path(const std::string& path) {
    // The absolute, normalised form (the file need not exist). "." segments go, ".." is kept where the path
    // does not exist yet, as MakePath absolute does not resolve links either.
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(path), ec);
    if (ec) return "";
    p = p.lexically_normal();
    return p.generic_string();
}

std::string env_var(const std::string& name) {
    const char* v = std::getenv(name.c_str());
    return v ? std::string(v) : std::string();
}

bool remove_tree(const std::string& path) {
    std::error_code ec;
    if (!fs::exists(fs::path(path), ec)) return true;
    fs::remove_all(fs::path(path), ec);
    return !ec;
}

}  // namespace nxrt::os
