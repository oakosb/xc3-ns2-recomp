// SPDX-License-Identifier: GPL-3.0-or-later
// Live Xbox / PlayStation / Switch button prompt icon swapping for Xenoblade Chronicles 3 (Switch 2 Edition).
//
// XC3 NS2 draws its face-button prompts from two HD BC7 atlases:
//   - /menu/image/icon_button.wilay   (1024x512 BC7, 128x128 cells: white discs with dark cutout glyphs)
//   - /menu/image/icon_button_y.wilay (1152x576 BC7, 144x144 cells: cream discs with brown glyphs & warm glow)
// Row 0, columns 4..7 hold X (North), Y (West), A (East), B (South).
//
// Each atlas is identified live in GPU texture memory by (NVN_FORMAT_BPTC_UNORM, width, height) + FNV-1a 64 hash
// of its first 4096 bytes of tiled storage (no game data shipped). Original Switch BC7 blocks are snapshotted across
// all mip levels before patching so F1 Settings -> Controls -> Controller / Prompts hot-swaps cleanly at runtime.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

#include <nxrt/input.h>
#include <nxrt/log.h>
#include <nxrt/play.h>
#include <nxrt/tex_patch.h>

namespace xc3::prompts {

namespace detail {

constexpr const char *kTag = "xc3.prompts";
constexpr int kNvnFormatBptcUnorm = 0x4d;  // NVN_FORMAT_BPTC_UNORM (77)
constexpr int kBc7FastQuality = 2;

enum Style : int {
    kStyleSwitch = 0,
    kStyleXbox = 1,
    kStylePlayStation = 2,
};

enum PsGlyph : int {
    kPsTriangle = 0,
    kPsSquare = 1,
    kPsCircle = 2,
    kPsCross = 3,
};

struct AtlasSpec {
    const char *name;
    uint32_t width;
    uint32_t height;
    uint32_t cell;
    uint64_t prefix_hash;
    bool warm_glow;
};

constexpr AtlasSpec kAtlases[2] = {
    {"icon_button.wilay",   1024, 512, 128, 0xa5eeb559b9f2c026ull, false},
    {"icon_button_y.wilay", 1152, 576, 144, 0x16d7685c30d45f95ull, true},
};

struct TrackedAtlas {
    uint32_t tex_id = 0;
    int applied_style = -1;
    bool applied_label_abxy = false;
    int applied_confirm = -1;
    bool saved = false;
    int fails = 0;
    std::array<std::vector<uint8_t>, 4> orig_blocks{};  // row 0, cols 4..7 = X, Y, A, B
};

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

inline float smoothstep(float e0, float e1, float x) {
    const float t = clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    const float pax = px - ax, pay = py - ay;
    const float bax = bx - ax, bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = denom > 1e-8f ? clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    return std::hypot(pax - bax * h, pay - bay * h);
}

// Signed distance to a PlayStation face symbol in normalized cell coords [-0.5, +0.5].
inline float sd_ps_symbol(PsGlyph g, float px, float py) {
    constexpr float t = 0.044f;
    switch (g) {
        case kPsCross: {
            constexpr float s = 0.165f;
            return std::min(sd_segment(px, py, -s, -s, s, s), sd_segment(px, py, -s, s, s, -s)) - t;
        }
        case kPsCircle: {
            return std::fabs(std::hypot(px, py) - 0.175f) - t;
        }
        case kPsSquare: {
            constexpr float s = 0.155f;
            const float dx = std::fabs(px) - s;
            const float dy = std::fabs(py) - s;
            const float outer = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f);
            return std::fabs(outer) - t;
        }
        case kPsTriangle: {
            const float ax = 0.0f, ay = -0.185f;
            const float bx = 0.185f, by = 0.145f;
            const float cx = -0.185f, cy = 0.145f;
            const float d0 = sd_segment(px, py, ax, ay, bx, by);
            const float d1 = sd_segment(px, py, bx, by, cx, cy);
            const float d2 = sd_segment(px, py, cx, cy, ax, ay);
            return std::min(d0, std::min(d1, d2)) - t;
        }
    }
    return 1.0f;
}

// Render one 4x-supersampled PlayStation face-button cell matching XC3's button atlas style.
inline std::vector<uint8_t> render_ps_cell(uint32_t cell, PsGlyph glyph, bool warm_glow) {
    std::vector<uint8_t> rgba(static_cast<size_t>(cell) * cell * 4, 0);
    const float inv = 1.0f / static_cast<float>(cell);
    const float disc_r = warm_glow ? 0.345f : 0.395f;
    const float aa = 1.15f * inv;

    for (uint32_t y = 0; y < cell; ++y) {
        for (uint32_t x = 0; x < cell; ++x) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    const float u = (static_cast<float>(x) + (sx ? 0.75f : 0.25f)) * inv - 0.5f;
                    const float v = (static_cast<float>(y) + (sy ? 0.75f : 0.25f)) * inv - 0.5f;
                    const float r = std::hypot(u, v);
                    const float disc = 1.0f - smoothstep(disc_r - aa, disc_r + aa, r);
                    const float sym = 1.0f - smoothstep(-aa, aa, sd_ps_symbol(glyph, u, v));

                    float cr = 0.0f, cg = 0.0f, cb = 0.0f, ca = 0.0f;
                    if (!warm_glow) {
                        // icon_button.wilay: crisp white disc with dark/transparent cutout symbol.
                        const float ring = disc * (1.0f - sym * 0.92f);
                        cr = 0.96f;
                        cg = 0.96f;
                        cb = 0.96f;
                        ca = ring;
                    } else {
                        // icon_button_y.wilay: warm amber outer glow + cream disc + deep brown symbol.
                        const float glow = (1.0f - smoothstep(disc_r - 0.02f, 0.485f, r)) * 0.78f;
                        const float bg_r = 0.95f, bg_g = 0.55f, bg_b = 0.14f;
                        const float d_r = 0.98f * (1.0f - sym) + 0.28f * sym;
                        const float d_g = 0.95f * (1.0f - sym) + 0.16f * sym;
                        const float d_b = 0.85f * (1.0f - sym) + 0.07f * sym;
                        ca = std::max(glow, disc);
                        if (ca > 1e-4f) {
                            const float w = disc;
                            cr = d_r * w + bg_r * (1.0f - w);
                            cg = d_g * w + bg_g * (1.0f - w);
                            cb = d_b * w + bg_b * (1.0f - w);
                        }
                    }
                    acc_r += cr * ca;
                    acc_g += cg * ca;
                    acc_b += cb * ca;
                    acc_a += ca;
                }
            }
            const float a = acc_a * 0.25f;
            uint8_t *dst = rgba.data() + (static_cast<size_t>(y) * cell + x) * 4;
            if (a > 1e-4f) {
                dst[0] = static_cast<uint8_t>(std::clamp(std::lround((acc_r / acc_a) * 255.0f), 0l, 255l));
                dst[1] = static_cast<uint8_t>(std::clamp(std::lround((acc_g / acc_a) * 255.0f), 0l, 255l));
                dst[2] = static_cast<uint8_t>(std::clamp(std::lround((acc_b / acc_a) * 255.0f), 0l, 255l));
                dst[3] = static_cast<uint8_t>(std::clamp(std::lround(a * 255.0f), 0l, 255l));
            }
        }
    }
    return rgba;
}

inline Style resolve_style(const nxrt::play::LivePadConfig &pcfg) {
    switch (pcfg.prompt_style) {
        case 0: return kStyleSwitch;
        case 1: return kStyleXbox;
        case 2: return kStylePlayStation;
        case 3: return kStyleSwitch;  // Keyboard: keep Switch face icons on atlas
        default: break;               // Auto (4)
    }
    // Auto: match the first connected gamepad (PlayStation -> PlayStation, Switch -> Switch, Xbox/Other -> Xbox).
    nxrt::input::GamepadInfo infos[8];
    const size_t n = nxrt::input::gamepad_list(infos, 8);
    for (size_t i = 0; i < n; ++i) {
        const nxrt::input::PadKind k = infos[i].kind;
        if (k == nxrt::input::PadKind::PlayStation) return kStylePlayStation;
        if (k == nxrt::input::PadKind::Switch) return kStyleSwitch;
        if (k == nxrt::input::PadKind::Xbox || k == nxrt::input::PadKind::Other) return kStyleXbox;
    }
    return kStyleSwitch;
}

inline const char *style_name(Style s) {
    switch (s) {
        case kStyleXbox: return "Xbox";
        case kStylePlayStation: return "PlayStation";
        default: return "Switch";
    }
}

// Self-contained BC7 Mode 6 encoder (1 subset, 7-bit RGBA endpoints + p-bit, 4-bit indices) so PlayStation
// prompt glyphs work identically even when NXRT_ASTC2BC7=OFF.
inline void encode_bc7_mode6_block(const uint8_t *rgba, uint32_t stride_px, uint8_t out[16]) {
    uint8_t px[16][4];
    int e0[4] = {255, 255, 255, 255};
    int e1[4] = {0, 0, 0, 0};
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) {
            const uint8_t *p = rgba + (static_cast<size_t>(y) * stride_px + x) * 4;
            const int i = static_cast<int>(y * 4 + x);
            for (int c = 0; c < 4; ++c) {
                px[i][c] = p[c];
                if (p[c] < e0[c]) e0[c] = p[c];
                if (p[c] > e1[c]) e1[c] = p[c];
            }
        }
    }
    int p0 = 0, p1 = 0;
    for (int c = 0; c < 4; ++c) {
        p0 += (e0[c] & 1);
        p1 += (e1[c] & 1);
    }
    p0 = (p0 >= 2) ? 1 : 0;
    p1 = (p1 >= 2) ? 1 : 0;
    int q0[4], q1[4];
    for (int c = 0; c < 4; ++c) {
        q0[c] = (e0[c] & 0xfe) | p0;
        q1[c] = (e1[c] & 0xfe) | p1;
    }
    static constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    uint8_t idx[16];
    for (int i = 0; i < 16; ++i) {
        int best_k = 0, best_err = 0x7fffffff;
        for (int k = 0; k < 16; ++k) {
            const int w = kW4[k];
            int err = 0;
            for (int c = 0; c < 4; ++c) {
                const int v = ((64 - w) * q0[c] + w * q1[c] + 32) >> 6;
                const int d = static_cast<int>(px[i][c]) - v;
                err += d * d;
            }
            if (err < best_err) {
                best_err = err;
                best_k = k;
            }
        }
        idx[i] = static_cast<uint8_t>(best_k);
    }
    if (idx[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(q0[c], q1[c]);
        std::swap(p0, p1);
        for (int i = 0; i < 16; ++i) idx[i] = static_cast<uint8_t>(15 - idx[i]);
    }
    std::fill(out, out + 16, uint8_t{0});
    unsigned bitpos = 0;
    auto put = [&](unsigned val, unsigned n) {
        for (unsigned b = 0; b < n; ++b, ++bitpos) {
            if ((val >> b) & 1u) out[bitpos >> 3] |= static_cast<uint8_t>(1u << (bitpos & 7));
        }
    };
    put(0x40u, 7);  // mode 6
    for (int c = 0; c < 4; ++c) {
        put(static_cast<unsigned>(q0[c] >> 1), 7);
        put(static_cast<unsigned>(q1[c] >> 1), 7);
    }
    put(static_cast<unsigned>(p0), 1);
    put(static_cast<unsigned>(p1), 1);
    put(idx[0], 3);
    for (int i = 1; i < 16; ++i) put(idx[i], 4);
}

inline std::vector<uint8_t> encode_bc7_mip_chain(const std::vector<uint8_t> &rgba0, uint32_t cell) {
    std::vector<uint8_t> img = rgba0;
    std::vector<uint8_t> blocks;
    uint32_t dim = cell;
    while (dim >= 4 && (dim & 3u) == 0) {
        const uint32_t nb = dim / 4;
        const size_t base = blocks.size();
        blocks.resize(base + static_cast<size_t>(nb) * nb * 16);
        for (uint32_t by = 0; by < nb; ++by) {
            for (uint32_t bx = 0; bx < nb; ++bx) {
                encode_bc7_mode6_block(img.data() + (static_cast<size_t>(by * 4) * dim + bx * 4) * 4, dim,
                                       blocks.data() + base + (static_cast<size_t>(by) * nb + bx) * 16);
            }
        }
        if ((dim & 7u) != 0) break;
        const uint32_t hdim = dim / 2;
        std::vector<uint8_t> next(static_cast<size_t>(hdim) * hdim * 4, 0);
        for (uint32_t y = 0; y < hdim; ++y) {
            for (uint32_t x = 0; x < hdim; ++x) {
                float a = 0.0f, rgb[3] = {0.0f, 0.0f, 0.0f};
                for (uint32_t dy = 0; dy < 2; ++dy) {
                    for (uint32_t dx = 0; dx < 2; ++dx) {
                        const uint8_t *p = img.data() + (static_cast<size_t>(y * 2 + dy) * dim + x * 2 + dx) * 4;
                        const float pa = static_cast<float>(p[3]);
                        a += pa;
                        for (int c = 0; c < 3; ++c) rgb[c] += static_cast<float>(p[c]) * pa;
                    }
                }
                uint8_t *dst = next.data() + (static_cast<size_t>(y) * hdim + x) * 4;
                for (int c = 0; c < 3; ++c) dst[c] = static_cast<uint8_t>(a > 0.0f ? std::min(255.0f, rgb[c] / a + 0.5f) : 0.0f);
                dst[3] = static_cast<uint8_t>(a * 0.25f + 0.5f);
            }
        }
        img = std::move(next);
        dim = hdim;
    }
    return blocks;
}

inline bool apply_atlas(const AtlasSpec &spec, TrackedAtlas &tr, Style style, bool label_abxy, int prompt_confirm) {
    if (!tr.saved) {
        for (int k = 0; k < 4; ++k) {
            const uint32_t cx = static_cast<uint32_t>(4 + k) * spec.cell;
            if (!nxrt::gfx::texture_read_bc7_mip_blocks(tr.tex_id, cx, 0, spec.cell, spec.cell, &tr.orig_blocks[k])) {
                return false;
            }
        }
        tr.saved = true;
    }

    const bool south_confirms = (prompt_confirm == 0);
    bool ok = true;
    if (style == kStyleSwitch || (style == kStyleXbox && label_abxy)) {
        // Restore native Switch letters (X, Y, A, B): also matches Xbox when label_abxy=true.
        for (int k = 0; k < 4 && ok; ++k) {
            const uint32_t cx = static_cast<uint32_t>(4 + k) * spec.cell;
            ok = nxrt::gfx::texture_write_bc7_mip_blocks(tr.tex_id, cx, 0, spec.cell, spec.cell,
                                                         tr.orig_blocks[k].data(), tr.orig_blocks[k].size());
        }
    } else if (style == kStyleXbox) {
        // Xbox glyphs: North(X)->Y(1), West(Y)->X(0); East(A/Confirm) & South(B/Cancel) follow ConfirmButton.
        constexpr int kSwapEast[4]  = {1, 0, 3, 2};  // East confirms: A->B, B->A
        constexpr int kSwapSouth[4] = {1, 0, 2, 3};  // South confirms: A->A, B->B
        const int *swap = south_confirms ? kSwapSouth : kSwapEast;
        for (int k = 0; k < 4 && ok; ++k) {
            const uint32_t cx = static_cast<uint32_t>(4 + k) * spec.cell;
            const auto &src = tr.orig_blocks[swap[k]];
            ok = nxrt::gfx::texture_write_bc7_mip_blocks(tr.tex_id, cx, 0, spec.cell, spec.cell, src.data(), src.size());
        }
    } else {
        // PlayStation glyphs: East confirms [Triangle, Square, Circle, Cross], South confirms [Triangle, Square, Cross, Circle],
        // or label-matched [Square, Triangle, Cross, Circle].
        constexpr PsGlyph kPosEast[4]  = {kPsTriangle, kPsSquare, kPsCircle, kPsCross};
        constexpr PsGlyph kPosSouth[4] = {kPsTriangle, kPsSquare, kPsCross, kPsCircle};
        constexpr PsGlyph kLab[4]      = {kPsSquare, kPsTriangle, kPsCross, kPsCircle};
        const PsGlyph *map = label_abxy ? kLab : (south_confirms ? kPosSouth : kPosEast);
        for (int k = 0; k < 4 && ok; ++k) {
            const uint32_t cx = static_cast<uint32_t>(4 + k) * spec.cell;
            const std::vector<uint8_t> rgba = render_ps_cell(spec.cell, map[k], spec.warm_glow);
            const std::vector<uint8_t> blocks = encode_bc7_mip_chain(rgba, spec.cell);
            ok = nxrt::gfx::texture_write_bc7_mip_blocks(tr.tex_id, cx, 0, spec.cell, spec.cell, blocks.data(), blocks.size());
        }
    }

    if (ok) {
        tr.applied_style = static_cast<int>(style);
        tr.applied_label_abxy = label_abxy;
        tr.applied_confirm = prompt_confirm;
        NXLOG_I(kTag, "patched %s (tex %u) -> %s%s (confirm=%s)", spec.name, tr.tex_id, style_name(style),
                label_abxy ? " (label_abxy)" : "", south_confirms ? "south" : "east");
    }
    return ok;
}

}  // namespace detail

inline void start_watcher() {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return;
    std::thread([] {
        std::array<std::vector<detail::TrackedAtlas>, 2> tracked;
        std::array<std::vector<uint32_t>, 2> seen_ids;
        int last_logged_style = -1;
        uint32_t tick = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            ++tick;
            const nxrt::play::LivePadConfig pcfg = nxrt::play::live_pad_config();
            const detail::Style style = detail::resolve_style(pcfg);
            const bool label_abxy = pcfg.label_abxy;
            const int prompt_confirm = pcfg.prompt_confirm;
            if (static_cast<int>(style) != last_logged_style) {
                last_logged_style = static_cast<int>(style);
                NXLOG_I(detail::kTag, "active prompt style -> %s (req=%d, label_abxy=%d, confirm=%d)",
                        detail::style_name(style), pcfg.prompt_style, label_abxy ? 1 : 0, prompt_confirm);
            }
            // Scan once a second for newly loaded button atlases (the game can free and reload UI textures under a new id).
            const bool do_scan = (tick % 4u == 0u);
            for (size_t i = 0; i < 2; ++i) {
                const auto &spec = detail::kAtlases[i];
                if (do_scan) {
                    const std::vector<uint32_t> found = nxrt::gfx::texture_find_by_hash(
                        detail::kNvnFormatBptcUnorm, spec.width, spec.height, spec.prefix_hash, 4096, &seen_ids[i]);
                    for (uint32_t id : found) {
                        seen_ids[i].push_back(id);
                        detail::TrackedAtlas tr;
                        tr.tex_id = id;
                        tracked[i].push_back(std::move(tr));
                        NXLOG_I(detail::kTag, "tracked %s as live texture %u (%ux%u)", spec.name, id, spec.width, spec.height);
                    }
                }
                for (size_t j = 0; j < tracked[i].size();) {
                    auto &tr = tracked[i][j];
                    if (tr.applied_style == static_cast<int>(style) && tr.applied_label_abxy == label_abxy &&
                        tr.applied_confirm == prompt_confirm) {
                        ++j;
                        continue;
                    }
                    // Avoid writing untouched Switch blocks on initial discovery when Switch is selected.
                    if (tr.applied_style == -1 && style == detail::kStyleSwitch) {
                        tr.applied_style = static_cast<int>(style);
                        tr.applied_label_abxy = label_abxy;
                        tr.applied_confirm = prompt_confirm;
                        ++j;
                        continue;
                    }
                    if (detail::apply_atlas(spec, tr, style, label_abxy, prompt_confirm)) {
                        tr.fails = 0;
                        ++j;
                    } else if (++tr.fails >= 3) {
                        tracked[i].erase(tracked[i].begin() + static_cast<ptrdiff_t>(j));
                    } else {
                        ++j;
                    }
                }
            }
        }
    }).detach();
}

}  // namespace xc3::prompts
