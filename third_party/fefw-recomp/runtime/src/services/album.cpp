// SPDX-License-Identifier: GPL-3.0-or-later
// caps:su (IScreenShotApplicationService): the photos the game saves are written as PNG files into the album folder ([album] dir,
// default "album" next to the exe).
//
// The path from the game (Pokopia main, sdk module from the same title, read in IDA):
//   nn::album::SaveScreenshot(const void* rgba, size_t size, ImageSize, AlbumReportOption)    sdk 0x1a2160
//     -> nn::capsrv::SaveScreenShotForApplication(entry*, data, size, ScreenShotAttribute&, ApplicationData&, option)  sdk 0x28182c
//     -> caps:su (InitializeForApplication, sdk 0x2815f8) cmd 205 SaveScreenShotEx1 (proxy sdk 0x281d40 / 0x2821ec).
// ImageSize 0 is 1280x720 and 1 is 1920x1080 (nn::album::GetImageWidth / GetImageHeight, sdk 0x1a0ab0 / 0x1a0ae0); the data is linear
// RGBA8, at least 4 * width * height bytes (SaveScreenshot aborts otherwise). Cmd 205 request: raw ScreenShotAttribute (0x40 bytes, u32
// ImageSize first), u32 AlbumReportOption at 0x40, u64 AppletResourceUserId at 0x48; buffer 0 the ApplicationData (0x404 bytes on
// Switch 2, 0x400 on Switch 1), buffer 1 the image (both MapAlias in-buffers). Reply: the 0x20-byte ApplicationAlbumEntry. Cmds 203
// (Ex0, no ApplicationData) and 210 (Ex2, a user id list) share the raw layout and take the image as their largest buffer.
// ApplicationAlbumEntry layout from libnx caps.h (CapsApplicationAlbumEntry v1: u64 size, u64 hash, AlbumFileDateTime, storage,
// content, pad, unk_x1f = 1). The PNG encoder is album_png_wic.cpp (the Windows Imaging Component) or album_png.cpp (a
// PNG writer without zlib); both give the same function, album_write_png.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/os.h"
#include "services_internal.h"

namespace nxrt::services {

namespace {

using ipc::Request;
using ipc::Response;
using ipc::Service;

constexpr size_t kAttributeSize = 0x40;
constexpr size_t kOptionOffset = 0x40;
constexpr size_t kEntrySize = 0x20;
constexpr uint8_t kStorageSd = 1;       // CapsAlbumStorage_Sd
constexpr uint8_t kContentScreenshot = 0;

}  // namespace

std::filesystem::path album_dir() {
    std::filesystem::path d = std::filesystem::u8path(config_get_str("album", "dir", "album"));
    if (d.empty()) d = "album";
    if (d.is_absolute()) return d;
    std::error_code ec;
    const std::string exe = os::executable_dir();
    return (exe.empty() ? std::filesystem::current_path(ec) : std::filesystem::path(exe)) / d;
}

namespace {

// The image of a SaveScreenShotEx* request: the largest in-buffer.
ipc::Buffer image_buffer(const Request& req) {
    ipc::Buffer best;
    for (size_t i = 0; i < 4; ++i) {
        const ipc::Buffer b = req.in_buf(i);
        if (b.addr && b.size > best.size) best = b;
    }
    return best;
}

uint32_t save_screenshot(Request& req, Response& rsp) {
    static std::mutex save_mu;   // two saves in the same second must not pick the same file name
    const uint32_t image_size = req.arg<uint32_t>(0);
    const uint32_t option = req.arg<uint32_t>(kOptionOffset);
    const ipc::Buffer img = image_buffer(req);
    uint32_t w = 1280, h = 720;
    if (image_size == 1 || (image_size >= 2 && img.size >= 1920ull * 1080 * 4)) {
        w = 1920;
        h = 1080;
    }
    uint8_t entry[kEntrySize] = {};
    if (!img.addr || img.size < static_cast<uint64_t>(w) * h * 4) {
        NXLOG_W("caps", "SaveScreenShot (cmd %u): image buffer of %llu bytes is too small for %ux%u RGBA8: not saved", req.cmd,
                static_cast<unsigned long long>(img.size), w, h);
        rsp.out.insert(rsp.out.end(), entry, entry + sizeof entry);
        return 0;
    }

    const auto now = std::chrono::system_clock::now();
    const int file_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    int cal[6] = {}, ms = 0;
    os::local_time(&cal[0], &cal[1], &cal[2], &cal[3], &cal[4], &cal[5], &ms);

    std::lock_guard<std::mutex> lk(save_mu);
    const std::filesystem::path dir = album_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char base[64];
    std::snprintf(base, sizeof base, "%04d-%02d-%02d_%02d-%02d-%02d-%03d", cal[0], cal[1], cal[2], cal[3],
                  cal[4], cal[5], file_ms);
    std::filesystem::path file = dir / (std::string(base) + ".png");
    for (int i = 2; std::filesystem::exists(file, ec) && i < 100; ++i) file = dir / (std::string(base) + "_" + std::to_string(i) + ".png");

    std::string why;
    if (!album_write_png(file, reinterpret_cast<const uint8_t*>(img.addr), w, h, &why)) {
        // Reported as saved: a failure would make the game show the error applet for what is a host disk problem.
        NXLOG_E("caps", "SaveScreenShot (cmd %u): writing %s failed: %s", req.cmd, file.u8string().c_str(), why.c_str());
        rsp.out.insert(rsp.out.end(), entry, entry + sizeof entry);
        return 0;
    }
    const uint64_t fsize = std::filesystem::file_size(file, ec);
    NXLOG_I("caps", "SaveScreenShot (cmd %u): %ux%u photo saved to %s (%llu bytes, report option 0x%x)", req.cmd, w, h,
            file.u8string().c_str(), static_cast<unsigned long long>(ec ? 0 : fsize), option);

    // ApplicationAlbumEntry: u64 size, u64 hash (none kept: 0), AlbumFileDateTime {u16 year, u8 month, day, hour, minute, second, id},
    // u8 storage, u8 content, 5 bytes pad, u8 1.
    const uint64_t size64 = ec ? 0 : fsize;
    std::memcpy(entry + 0, &size64, 8);
    const uint16_t year = static_cast<uint16_t>(cal[0]);
    std::memcpy(entry + 0x10, &year, 2);
    entry[0x12] = static_cast<uint8_t>(cal[1]);
    entry[0x13] = static_cast<uint8_t>(cal[2]);
    entry[0x14] = static_cast<uint8_t>(cal[3]);
    entry[0x15] = static_cast<uint8_t>(cal[4]);
    entry[0x16] = static_cast<uint8_t>(cal[5]);
    entry[0x17] = 0;
    entry[0x18] = kStorageSd;
    entry[0x19] = kContentScreenshot;
    entry[0x1F] = 1;
    rsp.out.insert(rsp.out.end(), entry, entry + sizeof entry);
    return 0;
}

}  // namespace

std::shared_ptr<Service> make_screenshot_app() {
    return make_iface("IScreenShotApplicationService", [](Service& s) {
        s.add_cmd(32, "SetShimLibraryVersion", [](Request&, Response&) -> uint32_t {
            NXLOG_D("caps", "SetShimLibraryVersion (caps:su): accepted");
            return 0;
        });
        s.add_cmd(203, "SaveScreenShotEx0", save_screenshot);
        s.add_cmd(205, "SaveScreenShotEx1", save_screenshot);
        s.add_cmd(210, "SaveScreenShotEx2", save_screenshot);
    });
}

}  // namespace nxrt::services
