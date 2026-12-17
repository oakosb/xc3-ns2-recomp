// SPDX-License-Identifier: GPL-3.0-or-later
// Windows display HDR query (win_display.cpp), see win_display.h. Each call reads everything fresh:
//   1. HMONITOR and MONITORINFOEXW (MonitorFromWindow / MonitorFromPoint, GetMonitorInfoW) give the GDI device name, e.g. \\.\DISPLAY1.
//   2. CCD (GetDisplayConfigBufferSizes + QueryDisplayConfig, active paths) finds the path whose source GDI name is that device, then
//      DisplayConfigGetDeviceInfo gives the advanced-colour state and DISPLAYCONFIG_SDR_WHITE_LEVEL for its target.
//   3. A new DXGI factory (CreateDXGIFactory1) finds the output whose DXGI_OUTPUT_DESC1::Monitor is the HMONITOR and reads its
//      luminance values and colour space through IDXGIOutput6::GetDesc1.
// hdr_enabled needs both the CCD advanced-colour flags and the HDR10 colour space: DXGI cannot tell HDR from auto-colour SDR by itself,
// and the CCD flags alone also cover the SDR wide-colour case.
// Windows only (GDI, CCD, DXGI): on the other hosts the query answers "not known" (the #else section at the end of the file).
#if defined(_WIN32)
#include <windows.h>
#include <wingdi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cwchar>
#include <vector>

#include "extras/win_display.h"

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

namespace nxrt::extras {
namespace {

using Microsoft::WRL::ComPtr;

// Writes text into a fixed buffer, always NUL-terminated.
template <size_t N>
void put(char (&dst)[N], const char* text) {
    std::snprintf(dst, N, "%s", text);
}

// Narrows a wide name (device names are ASCII in practice; anything else becomes '?'). Stops at NUL or max_len.
template <size_t N>
void narrow(const wchar_t* src, size_t max_len, char (&dst)[N]) {
    size_t i = 0;
    for (; i < max_len && src[i] != L'\0' && i + 1 < N; ++i) dst[i] = src[i] < 128 ? static_cast<char>(src[i]) : '?';
    dst[i] = '\0';
}

// Finds the active CCD path whose source GDI device name equals gdi_name. Returns its target adapter id and target id.
bool find_active_target(const wchar_t* gdi_name, LUID* adapter, UINT32* target_id, char* note, size_t cap) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool sized = false;
    // The buffer sizes can change between the two calls, so retry on ERROR_INSUFFICIENT_BUFFER (documented pattern).
    for (int attempt = 0; attempt < 3 && !sized; ++attempt) {
        UINT32 path_count = 0, mode_count = 0;
        LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
        if (rc != ERROR_SUCCESS) {
            std::snprintf(note, cap, "CCD: GetDisplayConfigBufferSizes %ld", rc);
            return false;
        }
        paths.assign(path_count, DISPLAYCONFIG_PATH_INFO{});
        modes.assign(mode_count, DISPLAYCONFIG_MODE_INFO{});
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        if (rc == ERROR_INSUFFICIENT_BUFFER) continue;
        if (rc != ERROR_SUCCESS) {
            std::snprintf(note, cap, "CCD: QueryDisplayConfig %ld", rc);
            return false;
        }
        paths.resize(path_count);
        sized = true;
    }
    if (!sized) {
        std::snprintf(note, cap, "CCD: QueryDisplayConfig kept changing size");
        return false;
    }

    for (const DISPLAYCONFIG_PATH_INFO& p : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof src;
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (std::wcsncmp(src.viewGdiDeviceName, gdi_name, CCHDEVICENAME) == 0) {
            *adapter = p.targetInfo.adapterId;
            *target_id = p.targetInfo.id;
            return true;
        }
    }
    std::snprintf(note, cap, "CCD: no active path for this monitor");
    return false;
}

// Reads the advanced-colour flags and the SDR white level (in nits) for the monitor's active CCD target.
bool read_ccd(const wchar_t* gdi_name, bool* adv_supported, bool* adv_enabled, float* sdr_white_nits, char* note, size_t cap) {
    LUID adapter{};
    UINT32 target_id = 0;
    if (!find_active_target(gdi_name, &adapter, &target_id, note, cap)) return false;

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ac{};
    ac.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    ac.header.size = sizeof ac;
    ac.header.adapterId = adapter;
    ac.header.id = target_id;
    LONG rc = DisplayConfigGetDeviceInfo(&ac.header);
    if (rc != ERROR_SUCCESS) {
        std::snprintf(note, cap, "CCD: advanced colour query %ld", rc);
        return false;
    }
    *adv_supported = ac.advancedColorSupported != 0;
    *adv_enabled = ac.advancedColorEnabled != 0;

    DISPLAYCONFIG_SDR_WHITE_LEVEL sw{};
    sw.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    sw.header.size = sizeof sw;
    sw.header.adapterId = adapter;
    sw.header.id = target_id;
    rc = DisplayConfigGetDeviceInfo(&sw.header);
    if (rc != ERROR_SUCCESS) {
        std::snprintf(note, cap, "CCD: SDR white level query %ld", rc);
        return false;
    }
    *sdr_white_nits = static_cast<float>(sw.SDRWhiteLevel) / 1000.0f * 80.0f;

    std::snprintf(note, cap, "CCD ok: adv sup=%d on=%d", *adv_supported ? 1 : 0, *adv_enabled ? 1 : 0);
    return true;
}

// Finds the DXGI output for hmon (a fresh factory each call, so no cached state) and reads its luminance and colour space.
bool read_dxgi(HMONITOR hmon, DisplayHdrInfo* out, DXGI_COLOR_SPACE_TYPE* color_space, char* note, size_t cap) {
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        std::snprintf(note, cap, "DXGI: CreateDXGIFactory1 0x%08lx", static_cast<unsigned long>(hr));
        return false;
    }
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, adapter.GetAddressOf()))) break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(o, output.GetAddressOf()))) break;
            ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6))) continue;
            DXGI_OUTPUT_DESC1 desc{};
            if (FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor != hmon) continue;

            out->max_nits = desc.MaxLuminance;
            out->min_nits = desc.MinLuminance;
            out->max_fullframe_nits = desc.MaxFullFrameLuminance;
            *color_space = desc.ColorSpace;
            std::snprintf(note, cap, "DXGI ok: colour space %d", static_cast<int>(desc.ColorSpace));
            return true;
        }
    }
    std::snprintf(note, cap, "DXGI: no output for this monitor");
    return false;
}

bool run(void* hwnd, DisplayHdrInfo* out) {
    const HMONITOR hmon = hwnd ? MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST)
                               : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!hmon) {
        put(out->how, "MonitorFromWindow/MonitorFromPoint returned NULL");
        return false;
    }

    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    if (!GetMonitorInfoW(hmon, &info)) {
        put(out->how, "GetMonitorInfoW failed");
        return false;
    }
    narrow(info.szDevice, CCHDEVICENAME, out->monitor);

    // Both sources are read even if one fails, so the fields that were found are kept.
    bool adv_supported = false, adv_enabled = false;
    char ccd_note[48] = {};
    const bool ccd_ok = read_ccd(info.szDevice, &adv_supported, &adv_enabled, &out->sdr_white_nits, ccd_note, sizeof ccd_note);

    DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    char dxgi_note[48] = {};
    const bool dxgi_ok = read_dxgi(hmon, out, &color_space, dxgi_note, sizeof dxgi_note);

    out->valid = ccd_ok && dxgi_ok;
    out->hdr_enabled = out->valid && adv_supported && adv_enabled && color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

    // The notes are short enough for how[96] (two notes of at most 47 characters plus a separator).
    std::snprintf(out->how, sizeof out->how, "%s; %s", ccd_note, dxgi_note);
    return true;
}

}  // namespace

bool query_display_hdr(void* hwnd, DisplayHdrInfo* out) {
    if (!out) return false;
    *out = DisplayHdrInfo{};
    try {
        run(hwnd, out);
    } catch (...) {
        out->valid = false;
        out->hdr_enabled = false;
        put(out->how, "unexpected exception");
    }
    return out->valid;
}

}  // namespace nxrt::extras
#else
// Linux: the monitor's EDID sits in sysfs. It tells us whether the panel advertises HDR (a CTA-861 HDR Static Metadata block) and
// a content luminance - a conservative floor rather than a peak (the LG UltraGear here says 83 nits for a panel a PC driver
// reports at 302), so it only becomes max_nits when it is plausibly a peak. Undefined numbers keep their defaults, and whether
// HDR is *on* stays the compositor's answer: the renderer trusts the surface format list here, because Mutter and KWin only
// offer HDR10 on an output that is already in HDR mode.
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "extras/win_display.h"

namespace nxrt::extras {
namespace {

bool read_bytes(const std::filesystem::path& p, std::vector<uint8_t>* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !out->empty();
}

std::string read_text(const std::filesystem::path& p) {
    std::ifstream f(p);
    std::string s;
    std::getline(f, s);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

struct EdidInfo {
    bool ok = false;
    bool hdr = false;
    float content_max_nits = 0;   // CTA-861 HDR Static Metadata "desired content max luminance"
    char name[32] = {};
};

// EDID v1: header, descriptor blocks (0xFC is the monitor name) and CTA-861 extension blocks, whose HDR Static Metadata Data
// Block (extended tag 0x06) carries the luminance the content is mastered for.
EdidInfo parse_edid(const std::vector<uint8_t>& b) {
    EdidInfo r;
    static const uint8_t kHeader[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (b.size() < 128 || std::memcmp(b.data(), kHeader, 8) != 0) return r;
    r.ok = true;
    for (int off = 54; off <= 108; off += 18) {
        if (b[off] || b[off + 1]) continue;                       // not a display descriptor
        if (b[off + 3] != 0xFC) continue;                         // 0xFC: monitor name
        int n = 0;
        for (int i = 5; i < 18 && n < 31 && b[off + i] && b[off + i] != '\n'; ++i) r.name[n++] = static_cast<char>(b[off + i]);
    }
    const uint32_t ext = b[126];
    for (uint32_t e = 0; e < ext; ++e) {
        const size_t base = 128 * (e + 1);
        if (base + 128 > b.size() || b[base] != 0x02) continue;   // CTA-861 extension
        const size_t end = std::min<size_t>(base + 127, base + 4 + b[base + 2]);
        for (size_t pos = base + 4; pos + 1 < end;) {
            const uint8_t tag = static_cast<uint8_t>(b[pos] >> 5), len = static_cast<uint8_t>(b[pos] & 0x1f);
            if (pos + 1 + len > end) break;
            if (tag == 7 && b[pos + 1] == 0x06 && len >= 3) {     // extended tag 6: HDR static metadata
                const uint8_t v = b[pos + 4];                     // eotf, static_metadata_type, desired max luminance
                if (v) {
                    r.hdr = true;
                    r.content_max_nits = static_cast<float>(v);   // 0 = unknown; else cd/m2 (255 is a code point, not a level)
                }
            }
            pos += 1u + len;
        }
    }
    return r;
}

}  // namespace

bool query_display_hdr(void*, DisplayHdrInfo* out) {
    if (!out) return false;
    *out = DisplayHdrInfo{};
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
        const std::string node = entry.path().filename().string();
        if (node.compare(0, 4, "card") != 0 || node.find('-') == std::string::npos) continue;   // connector nodes only
        if (read_text(entry.path() / "status") != "connected") continue;
        std::vector<uint8_t> edid;
        if (!read_bytes(entry.path() / "edid", &edid)) continue;
        const EdidInfo e = parse_edid(edid);
        if (!e.ok) continue;
        out->valid = true;              // the monitor answered; the luminance may still be unknown
        out->hdr_enabled = e.hdr;       // the panel advertises HDR (the compositor decides whether it is on)
        if (e.name[0]) std::snprintf(out->monitor, sizeof out->monitor, "%s (%s)", e.name, node.c_str());
        else std::snprintf(out->monitor, sizeof out->monitor, "%s", node.c_str());
        if (e.content_max_nits >= 200.0f) out->max_nits = e.content_max_nits;
        out->sdr_white_nits = 203.0f;   // no standard for it on this host; the usual reference beats the 80-nit minimum by a lot
        std::snprintf(out->how, sizeof out->how, "EDID%s", e.hdr ? ", HDR static metadata" : "");
        return true;
    }
    std::snprintf(out->how, sizeof out->how, "no EDID under /sys/class/drm");
    return false;
}

}  // namespace nxrt::extras
#endif  // defined(_WIN32)
