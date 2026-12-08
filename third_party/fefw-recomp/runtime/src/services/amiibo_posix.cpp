// SPDX-License-Identifier: GPL-3.0-or-later
// The Linux backend of amiibo.h: a Switch Pro Controller found through hidraw, spoken to with the report protocol of the
// Windows backend (amiibo.cpp). Both of the Pro Controller's links give hidraw devices with numbered reports: USB, and
// Bluetooth through BlueZ. The only thing the host needs is read/write access to /dev/hidrawN.
#if !defined(_WIN32)
#include "amiibo.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/hidraw.h>

#include "nxrt/os.h"

namespace nxrt::services::amiibo {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint16_t kNintendoVendor = 0x057e;
constexpr uint16_t kProControllerProduct = 0x2009;
constexpr size_t kMcuReportOffset = 49;
using Report = std::array<uint8_t, 512>;
using Output = std::array<uint8_t, 49>;

uint8_t crc8(std::span<const uint8_t> bytes) {
    uint8_t crc = 0;
    for (auto byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<uint8_t>((crc << 1) ^ ((crc & 0x80) ? 7 : 0));
        }
    }
    return crc;
}

// The largest input report of the device, in bytes, from its report descriptor: for every Input item the Report Count times
// the Report Size (bits, rounded up to bytes), plus one byte for the report id when the descriptor has report ids. The Pro
// Controller's is 362 bytes (the full input state report with room for the NFC MCU data).
size_t max_input_report_bytes(const std::vector<uint8_t>& desc) {
    struct Global {
        int32_t report_size = 0;
        int32_t report_count = 0;
        int64_t report_id = -1;     // -1: the descriptor has no report ids
    };
    std::vector<Global> stack(1);   // stack[0]: the bottom, what Push copies and Pop restores
    size_t best_bits = 0;
    bool has_report_id = false;
    size_t i = 0;
    while (i < desc.size()) {
        const uint8_t tag = desc[i++];
        if (tag == 0xFE) {                              // a long item (none in a HID descriptor in practice)
            if (i + 2 > desc.size()) break;
            i += 2 + static_cast<size_t>(desc[i] | (desc[i + 1] << 8));
            continue;
        }
        const uint8_t prefix = tag & 3;                 // data size: 0, 1, 2 or 4 bytes
        const size_t data_bytes = prefix == 3 ? 4 : prefix;
        uint64_t v = 0;
        if (i + data_bytes > desc.size()) break;
        for (size_t b = 0; b < data_bytes; ++b) v |= static_cast<uint64_t>(desc[i + b]) << (8 * b);
        i += data_bytes;
        Global& g = stack.back();
        switch (static_cast<uint8_t>(tag & 0xFC)) {      // the item tag; the low two bits are the data size
            case 0x74: g.report_size = static_cast<int32_t>(v); break;          // Report Size (global)
            case 0x94: g.report_count = static_cast<int32_t>(v); break;        // Report Count (global)
            case 0x84: g.report_id = v; has_report_id = true; break;           // Report ID (global)
            case 0xA4: stack.push_back(g); break;                              // Push
            case 0xB4: if (stack.size() > 1) stack.pop_back(); break;          // Pop
            case 0x80: {                                                       // Input (main)
                const int64_t bits = static_cast<int64_t>(g.report_count) * g.report_size;
                if (bits > 0 && static_cast<size_t>(bits) > best_bits) best_bits = static_cast<size_t>(bits);
                break;
            }
            default: break;                               // Output, Feature, collections, usages, limits: not needed
        }
    }
    if (best_bits == 0) return 0;
    return (best_bits + 7) / 8 + (has_report_id ? 1 : 0);
}

// A hidraw node: opened once, read and written with a timeout.
class Controller {
public:
    explicit Controller(const std::wstring& path)
        : fd_(::open(os::narrow(path).c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK)) {
        if (fd_ < 0) return;
        int desc_size = 0;
        if (ioctl(fd_, HIDIOCGRDESCSIZE, &desc_size) < 0 || desc_size <= 0 || desc_size > HID_MAX_DESCRIPTOR_SIZE) {
            close();
            return;
        }
        desc_.size = desc_size;
        if (ioctl(fd_, HIDIOCGRDESC, &desc_) < 0) {
            close();
            return;
        }
        input_size_ = max_input_report_bytes(std::vector<uint8_t>(desc_.value, desc_.value + desc_.size));
    }
    ~Controller() { close(); }
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    bool ready() const { return fd_ >= 0 && input_size_ >= 362 && input_size_ <= Report{}.size(); }

    bool enable(nxrt::CancelToken stop) {
        changed_mode_ = true;
        if (!subcommand(3, 0x31, stop) || !subcommand(0x22, 0, stop)) return false;
        // The Pro Controller can retain its previous NFC session across scans.
        std::this_thread::sleep_for(350ms);
        if (!subcommand(0x22, 1, stop) || !wait_mode(1, stop)) return false;
        std::array<uint8_t, 38> config{0x21, 0, 4};
        config.back() = crc8(std::span(config).subspan(1, 36));
        if (!subcommand(0x21, config, stop) || !wait_mode(4, stop)) return false;
        if (!wait_nfc(0, stop, 5s)) return false;
        constexpr std::array<uint8_t, 5> polling{0, 0, 0, 0x2c, 1};
        return nfc(1, polling);
    }

    std::optional<Tag> read_tag(nxrt::CancelToken stop) {
        const auto deadline = Clock::now() + 45s;
        while (!stop.stop_requested() && Clock::now() < deadline) {
            if (!nfc(4)) break;
            auto reply = wait_report(0x31, stop, 100ms, [](const Report& report) {
                return report[49] == 0x2a && report[62] == 2 && report[64] == 7 && (report[56] == 4 || report[56] == 9);
            });
            if (reply) {
                if (auto tag = read_pages(stop)) {
                    // UID in the page image skips the first BCC byte.
                    constexpr std::array<size_t, 7> uid_offsets{0, 1, 2, 4, 5, 6, 7};
                    for (size_t k = 0; k < uid_offsets.size(); ++k) {
                        if ((*tag)[uid_offsets[k]] != (*reply)[65 + k]) return {};
                    }
                    return tag;
                }
                break;
            }
            if (io_failed_) break;
        }
        return {};
    }

private:
    // One timed transfer. A false answer is a timeout; `io_failed_` says when the device itself failed.
    bool io(bool write, uint8_t* data, size_t length, std::chrono::milliseconds timeout) {
        if (fd_ < 0) return false;
        pollfd pfd{fd_, static_cast<int16_t>(write ? POLLOUT : POLLIN), 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
        if (pr <= 0) return false;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            io_failed_ = true;
            return false;
        }
        const ssize_t n = write ? ::write(fd_, data, length) : ::read(fd_, data, length);
        if (n < 0) {
            if (errno != EAGAIN && errno != EINTR) io_failed_ = true;
            return false;
        }
        last_read_ = static_cast<size_t>(n);
        return write ? static_cast<size_t>(n) == length : true;
    }
    // Reads one report; false on timeout.
    bool read_report(Report& report, std::chrono::milliseconds timeout) {
        if (!io(false, report.data(), report.size(), timeout)) return false;
        return last_read_ >= 1;
    }

    bool send(uint8_t report, uint8_t command, std::span<const uint8_t> data = {}) {
        if (fd_ < 0) return false;
        std::array<uint8_t, 49> out{};
        out[0] = report;
        out[1] = counter_++ & 15;
        out[10] = command;
        std::copy(data.begin(), data.end(), out.begin() + 11);
        return io(true, out.data(), out.size(), 100ms);
    }

    template <typename Predicate>
    std::optional<Report> wait_report(uint8_t kind, nxrt::CancelToken stop, std::chrono::milliseconds timeout, Predicate accepts) {
        const auto deadline = Clock::now() + timeout;
        while (!stop.stop_requested() && !io_failed_ && Clock::now() < deadline) {
            Report report{};
            if (read_report(report, 40ms) && report[0] == kind && accepts(report)) return report;
        }
        return {};
    }

    bool subcommand(uint8_t command, std::span<const uint8_t> data, nxrt::CancelToken stop, std::chrono::milliseconds timeout = 1s) {
        if (stop.stop_requested() || !send(1, command, data)) return false;
        auto reply = wait_report(0x21, stop, timeout, [command](const Report& report) { return report[14] == command; });
        return reply && ((*reply)[13] & 0x80);
    }
    bool subcommand(uint8_t command, uint8_t value, nxrt::CancelToken stop, std::chrono::milliseconds timeout = 1s) {
        return subcommand(command, std::span(&value, 1), stop, timeout);
    }

    bool nfc(uint8_t command, std::span<const uint8_t> payload = {}, uint8_t packet = 0) {
        std::array<uint8_t, 38> data{command, 0, packet, 8, static_cast<uint8_t>(payload.size())};
        std::copy(payload.begin(), payload.end(), data.begin() + 5);
        data[36] = crc8(std::span(data).first(36));
        return send(0x11, 2, data);
    }

    template <typename Send, typename Predicate>
    std::optional<Report> query(Send send_query, Predicate accepts, nxrt::CancelToken stop, std::chrono::milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        while (!stop.stop_requested() && Clock::now() < deadline && send_query()) {
            if (auto reply = wait_report(0x31, stop, 100ms, accepts)) return reply;
            if (io_failed_) break;
        }
        return {};
    }

    bool wait_mode(uint8_t mode, nxrt::CancelToken stop) {
        return query([this] { return send(0x11, 1); }, [mode](const Report& report) { return report[49] == 1 && report[56] == mode; },
                     stop, 3s).has_value();
    }
    bool wait_nfc(uint8_t status, nxrt::CancelToken stop, std::chrono::milliseconds timeout) {
        return query([this] { return nfc(4); },
                     [status](const Report& report) {
                         return report[49] == 0x2a && report[50] == 0 && report[51] == 5 && report[55] == 0x31 && report[56] == status;
                     }, stop, timeout).has_value();
    }

    std::optional<Tag> read_pages(nxrt::CancelToken stop) {
        // Read the 135 four-byte pages in three ranges (00-3b, 3c-77, 78-86).
        constexpr std::array<uint8_t, 19> read{0xd0, 7, 0, 0, 0, 0, 0, 0, 0, 1, 3, 0, 0x3b, 0x3c, 0x77, 0x78, 0x86, 0, 0};
        if (!nfc(6, read)) return {};
        Tag tag{};
        size_t copied = 0;
        for (uint8_t packet = 0; packet < 2; ++packet) {
            auto reply = query([this, packet] { return nfc(4, {}, packet); },
                               [packet](const Report& report) {
                                   return (report[49] == 0x3a && report[51] == 7 && report[52] == packet + 1) ||
                                          (report[49] == 0x2a && report[56] == 7);
                               }, stop, 2s);
            if (!reply || (*reply)[49] != 0x3a) return {};
            const auto payload = static_cast<size_t>(((*reply)[54] << 8 | (*reply)[55]) & 0x7ff);
            const size_t header = packet == 0 ? 60 : 0;
            constexpr size_t payload_offset = kMcuReportOffset + 7;
            if (payload <= header || payload_offset + payload >= input_size_ || payload - header > tag.size() - copied) return {};
            std::copy_n(reply->begin() + payload_offset + header, payload - header, tag.begin() + copied);
            copied += payload - header;
        }
        if (copied != tag.size() || tag[0x10] != 0xa5 || tag[0x5b] != 2) return {};
        return tag;
    }

    void close() {
        if (fd_ >= 0) {
            if (changed_mode_) {
                nfc(2);
                subcommand(0x22, 0, {}, 250ms);
                subcommand(3, 0x30, {}, 250ms);
            }
            ::close(fd_);
            fd_ = -1;
        }
    }

    int fd_ = -1;
    size_t input_size_ = 0;    // the device's largest input report, in bytes
    size_t last_read_ = 0;
    hidraw_report_descriptor desc_{};
    uint8_t counter_ = 0;
    bool changed_mode_ = false;
    bool io_failed_ = false;
};

}  // namespace

// Finds a single Switch Pro Controller. The answer is the hidraw path ("/dev/hidrawN") as a wide string, as the service
// passes host paths around; empty when there is none, or more than one (the Windows backend answers the same).
std::wstring find_controller() {
    std::wstring match;
    DIR* dir = ::opendir("/dev");
    if (!dir) return {};
    while (const dirent* e = ::readdir(dir)) {
        if (std::strncmp(e->d_name, "hidraw", 6) != 0 || e->d_name[6] == '\0') continue;
        const std::string path = std::string("/dev/") + e->d_name;
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        hidraw_devinfo info{};
        const bool pro = ::ioctl(fd, HIDIOCGRAWINFO, &info) == 0 && info.vendor == kNintendoVendor &&
                         info.product == kProControllerProduct;
        ::close(fd);
        if (!pro) continue;
        if (!match.empty()) {
            match.clear();
            break;
        }
        match = os::widen(path);
    }
    ::closedir(dir);
    return match;
}

std::optional<Tag> scan(const std::wstring& path, nxrt::CancelToken stop) {
    static std::mutex scan_mutex;
    std::unique_lock lock(scan_mutex, std::try_to_lock);
    if (!lock || stop.stop_requested()) return {};
    Controller controller(path);
    if (!controller.ready() || !controller.enable(stop)) return {};
    return controller.read_tag(stop);
}

}  // namespace nxrt::services::amiibo
#endif  // !defined(_WIN32)
