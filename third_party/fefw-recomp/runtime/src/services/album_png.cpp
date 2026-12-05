// SPDX-License-Identifier: GPL-3.0-or-later
// The PNG encoder of the album (caps:su) for the hosts without the Windows Imaging Component: a PNG writer that needs no
// zlib. The image data goes into the file as it is: deflate "stored" blocks, each up to 65535 bytes of filtered scanlines (a
// filter byte 0, then the RGB bytes of the row). The file is larger than a compressed one and every PNG reader opens it.
// album.cpp has the service; album_png_wic.cpp is the Windows encoder.
#if !defined(_WIN32)
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "services_internal.h"

namespace nxrt::services {
namespace {

void put_be32(std::vector<uint8_t>* out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out->push_back(static_cast<uint8_t>(v >> shift));
}

// The CRC-32 of PNG (ISO 3309 / ITU-T V.42): polynomial 0xEDB88320, no reflection of the result, initial and final value
// 0xFFFFFFFF.
uint32_t crc32(const uint8_t* data, size_t n) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void put_chunk(std::vector<uint8_t>* out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, static_cast<uint32_t>(n));
    const size_t start = out->size();
    out->insert(out->end(), type, type + 4);
    out->insert(out->end(), data, data + n);
    put_be32(out, crc32(out->data() + start, n + 4));
}

// The zlib stream of IDAT with the data stored uncompressed: a 2-byte header, one final stored block per 65535 bytes, and
// the Adler-32 of the data (RFC 1950, RFC 1951).
void zlib_stored(std::vector<uint8_t>* out, const uint8_t* data, size_t n) {
    out->push_back(0x78);   // CMF: deflate, a 32K window
    out->push_back(0x01);   // FLG: no dictionary, the fastest level; makes (CMF * 256 + FLG) a multiple of 31
    size_t pos = 0;
    do {
        const size_t len = n - pos < 65535 ? n - pos : 65535;
        out->push_back(pos + len >= n ? 1 : 0);   // BFINAL, BTYPE 00, then the byte boundary
        out->push_back(static_cast<uint8_t>(len & 0xFF));
        out->push_back(static_cast<uint8_t>(len >> 8));
        out->push_back(static_cast<uint8_t>(~len & 0xFF));
        out->push_back(static_cast<uint8_t>((~len >> 8) & 0xFF));
        out->insert(out->end(), data + pos, data + pos + len);
        pos += len;
    } while (pos < n);
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    put_be32(out, (b << 16) | a);
}

}  // namespace

bool album_write_png(const std::filesystem::path& file, const uint8_t* rgba, uint32_t width, uint32_t height, std::string* err) {
    if (width == 0 || height == 0 || width > 0x7FFFFFFFu || height > 0x7FFFFFFFu) {
        if (err) *err = "the image size is not one a PNG can hold";
        return false;
    }
    // 24-bit RGB rows (the album keeps no alpha; the game's alpha channel is whatever its render target held), each behind
    // its filter byte (0: none).
    const size_t row_bytes = static_cast<size_t>(width) * 3;
    const size_t stride = row_bytes + 1;
    std::vector<uint8_t> raw(stride * static_cast<size_t>(height));
    for (size_t y = 0; y < height; ++y) {
        uint8_t* row = raw.data() + y * stride;
        row[0] = 0;
        for (size_t x = 0; x < width; ++x) {
            const uint8_t* px = rgba + (y * static_cast<size_t>(width) + x) * 4;
            row[1 + x * 3 + 0] = px[0];
            row[1 + x * 3 + 1] = px[1];
            row[1 + x * 3 + 2] = px[2];
        }
    }

    std::vector<uint8_t> png;
    static const uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSignature, kSignature + 8);
    uint8_t ihdr[13];
    auto be32 = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v >> 24);
        p[1] = static_cast<uint8_t>(v >> 16);
        p[2] = static_cast<uint8_t>(v >> 8);
        p[3] = static_cast<uint8_t>(v);
    };
    be32(ihdr + 0, width);
    be32(ihdr + 4, height);
    ihdr[8] = 8;    // bit depth
    ihdr[9] = 2;    // colour type: truecolour RGB
    ihdr[10] = 0;   // compression: deflate
    ihdr[11] = 0;   // filter method: adaptive, five filter types
    ihdr[12] = 0;   // interlace: none
    put_chunk(&png, "IHDR", ihdr, sizeof ihdr);
    std::vector<uint8_t> z;
    zlib_stored(&z, raw.data(), raw.size());
    put_chunk(&png, "IDAT", z.data(), z.size());
    put_chunk(&png, "IEND", nullptr, 0);

    std::error_code ec;
    // The path as UTF-8: the host's file names are byte strings (UTF-8 on Linux).
    const std::u8string u8 = file.u8string();
    const std::string path(u8.begin(), u8.end());
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        if (err) *err = "cannot open the file for writing (errno " + std::to_string(errno) + ")";
        return false;
    }
    const size_t written = std::fwrite(png.data(), 1, png.size(), f);
    const bool ok = written == png.size() && std::fclose(f) == 0;
    if (!ok) {
        if (err) *err = "the file could not be written to its end";
        std::filesystem::remove(file, ec);
        return false;
    }
    return true;
}

}  // namespace nxrt::services
#endif  // !defined(_WIN32)
