// SPDX-FileCopyrightText: Copyright 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

// OpenPak HOME screen live tile compositor and NACP title banner helper.
//
// Pure freestanding C++17 (no exceptions, no RTTI, no stdio):
//   - Top-left online player pill (emerald normally, cyan when OpenPak friends are playing)
//   - Top-left subtle OpenPak twin-dot mark on supported games when 0 players online (opt-in)
//   - Top-right coral-gold "EVENT" pill during active live events & Splatfests
//   - Bottom-right amber upward-arrow update badge when an installed title is behind latest
//   - qlaunch-only NACP hovered title banner suffix (" · 1 friend · 12 online · Event Live!")
//
// Strictly fail-soft: any unexpected dimensions or bounds leave the input untouched.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace OpenPak::HomeBadgesCore {

inline constexpr std::size_t MaxCountEntries = 256;
inline constexpr std::uint32_t MaxDisplayCount = 999;

inline constexpr std::uint32_t FeatureBadgePill = 1u << 0;
inline constexpr std::uint32_t FeatureTitleBanner = 1u << 1;
inline constexpr std::uint32_t FeatureEventTag = 1u << 2;
inline constexpr std::uint32_t FeatureUpdateBadge = 1u << 3;
inline constexpr std::uint32_t FeatureSupportedMark = 1u << 4;
inline constexpr std::uint32_t FeatureFriendsAccent = 1u << 5;
inline constexpr std::uint32_t DefaultFeatureFlags = FeatureBadgePill | FeatureTitleBanner |
                                                     FeatureEventTag | FeatureUpdateBadge |
                                                     FeatureFriendsAccent;

inline constexpr std::uint8_t TileFlagEventLive = 1u << 0;
inline constexpr std::uint8_t TileFlagUpdateReady = 1u << 1;
inline constexpr std::uint8_t TileFlagSupported = 1u << 2;

struct OnlineCountEntry {
    std::uint64_t title_id{};
    std::uint32_t players{};
    std::uint8_t friends{};
    std::uint8_t flags{};
    std::uint16_t min_ver{};
};
static_assert(sizeof(OnlineCountEntry) == 16);

struct TileRenderSpec {
    std::uint32_t players{};
    std::uint8_t friends{};
    std::uint8_t flags{};
    bool has_update{};
    std::uint32_t features{};
};

/// Packs "major.minor.patch" (e.g. "0.7.1", "3.0.4") into 16 bits:
/// bits 15..10 = major (0..63), bits 9..4 = minor (0..63), bits 3..0 = patch (0..15).
inline std::uint16_t ParsePackedVersion(const char* s, std::size_t max_len) {
    if (s == nullptr || max_len == 0) {
        return 0;
    }
    std::size_t i = 0;
    while (i < max_len && s[i] != '\0' && (s[i] == ' ' || s[i] == 'v' || s[i] == 'V')) {
        ++i;
    }
    if (i >= max_len || s[i] < '0' || s[i] > '9') {
        return 0;
    }

    std::uint32_t parts[3] = {0, 0, 0};
    int p = 0;
    while (i < max_len && s[i] != '\0' && p < 3) {
        if (s[i] < '0' || s[i] > '9') {
            break;
        }
        std::uint32_t val = 0;
        while (i < max_len && s[i] >= '0' && s[i] <= '9') {
            val = val * 10u + static_cast<std::uint32_t>(s[i] - '0');
            if (val > 999u) {
                val = 999u;
            }
            ++i;
        }
        parts[p++] = val;
        if (i < max_len && s[i] == '.') {
            ++i;
        } else {
            break;
        }
    }
    const std::uint32_t maj = parts[0] > 63u ? 63u : parts[0];
    const std::uint32_t min = parts[1] > 63u ? 63u : parts[1];
    const std::uint32_t pat = parts[2] > 15u ? 15u : parts[2];
    return static_cast<std::uint16_t>((maj << 10) | (min << 4) | pat);
}

inline bool NeedsIconComposite(const TileRenderSpec& spec) {
    if (spec.players > 0 && (spec.features & FeatureBadgePill) != 0) {
        return true;
    }
    if ((spec.flags & TileFlagEventLive) != 0 && (spec.features & FeatureEventTag) != 0) {
        return true;
    }
    if (spec.has_update && (spec.features & FeatureUpdateBadge) != 0) {
        return true;
    }
    if (spec.players == 0 && (spec.flags & TileFlagSupported) != 0 &&
        (spec.features & FeatureSupportedMark) != 0) {
        return true;
    }
    return false;
}

namespace detail {

inline float ClampF(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float SmoothStep(float e0, float e1, float x) {
    const float t = ClampF((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float SdRoundBox(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::fabs(px - cx) - (hx - r);
    const float qy = std::fabs(py - cy) - (hy - r);
    const float ox = qx > 0.0f ? qx : 0.0f;
    const float oy = qy > 0.0f ? qy : 0.0f;
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return std::sqrt(ox * ox + oy * oy) + inside - r;
}

inline float DistSeg(float px, float py, float ax, float ay, float bx, float by) {
    const float vx = bx - ax;
    const float vy = by - ay;
    const float wx = px - ax;
    const float wy = py - ay;
    const float len2 = vx * vx + vy * vy;
    const float t = len2 > 1e-6f ? ClampF((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
    const float dx = wx - vx * t;
    const float dy = wy - vy * t;
    return std::sqrt(dx * dx + dy * dy);
}

inline float DistArc(float px, float py, float cx, float cy, float rad, float a0, float a1) {
    const float dx = px - cx;
    const float dy = py - cy;
    float ang = std::atan2(dy, dx);
    constexpr float TwoPi = 6.28318530718f;
    while (ang < a0) {
        ang += TwoPi;
    }
    while (ang > a0 + TwoPi) {
        ang -= TwoPi;
    }
    if (ang <= a1) {
        return std::fabs(std::sqrt(dx * dx + dy * dy) - rad);
    }
    const float x0 = cx + rad * std::cos(a0);
    const float y0 = cy + rad * std::sin(a0);
    const float x1 = cx + rad * std::cos(a1);
    const float y1 = cy + rad * std::sin(a1);
    const float d0 = std::sqrt((px - x0) * (px - x0) + (py - y0) * (py - y0));
    const float d1 = std::sqrt((px - x1) * (px - x1) + (py - y1) * (py - y1));
    return d0 < d1 ? d0 : d1;
}

inline float GlyphDist(char ch, float u, float v) {
    constexpr float Pi = 3.14159265359f;
    float d = 1e6f;
    const float x = u * 0.62f;
    const float y = v;
    auto segA = [&](float ax, float ay, float bx, float by) {
        const float s = DistSeg(x, y, ax, ay, bx, by);
        if (s < d) {
            d = s;
        }
    };
    auto arcA = [&](float cx, float cy, float r, float a0, float a1) {
        const float s = DistArc(x, y, cx, cy, r, a0, a1);
        if (s < d) {
            d = s;
        }
    };

    switch (ch) {
    case '0':
        d = std::fabs(SdRoundBox(x, y, 0.31f, 0.50f, 0.23f, 0.42f, 0.22f));
        break;
    case '1':
        segA(0.35f, 0.09f, 0.35f, 0.91f);
        segA(0.14f, 0.23f, 0.35f, 0.09f);
        segA(0.16f, 0.91f, 0.52f, 0.91f);
        break;
    case '2':
        arcA(0.31f, 0.29f, 0.21f, -0.92f * Pi, 0.14f * Pi);
        segA(0.50f, 0.38f, 0.10f, 0.91f);
        segA(0.10f, 0.91f, 0.54f, 0.91f);
        break;
    case '3':
        arcA(0.30f, 0.29f, 0.20f, -0.88f * Pi, 0.50f * Pi);
        arcA(0.30f, 0.70f, 0.21f, -0.50f * Pi, 0.90f * Pi);
        break;
    case '4':
        segA(0.42f, 0.09f, 0.08f, 0.65f);
        segA(0.08f, 0.65f, 0.56f, 0.65f);
        segA(0.42f, 0.09f, 0.42f, 0.91f);
        break;
    case '5':
        segA(0.50f, 0.09f, 0.13f, 0.09f);
        segA(0.13f, 0.09f, 0.12f, 0.44f);
        segA(0.12f, 0.44f, 0.31f, 0.44f);
        arcA(0.30f, 0.675f, 0.235f, -0.50f * Pi, 0.86f * Pi);
        break;
    case '6':
        arcA(0.31f, 0.68f, 0.22f, 0.0f, 2.0f * Pi);
        arcA(0.38f, 0.38f, 0.29f, 1.0f * Pi, 1.48f * Pi);
        segA(0.09f, 0.38f, 0.09f, 0.68f);
        break;
    case '7':
        segA(0.09f, 0.09f, 0.54f, 0.09f);
        segA(0.54f, 0.09f, 0.23f, 0.91f);
        break;
    case '8':
        arcA(0.31f, 0.28f, 0.19f, 0.0f, 2.0f * Pi);
        arcA(0.31f, 0.70f, 0.21f, 0.0f, 2.0f * Pi);
        break;
    case '9':
        arcA(0.31f, 0.31f, 0.22f, 0.0f, 2.0f * Pi);
        arcA(0.24f, 0.61f, 0.29f, 0.0f, 0.48f * Pi);
        segA(0.53f, 0.31f, 0.53f, 0.61f);
        break;
    case '+':
        segA(0.11f, 0.52f, 0.51f, 0.52f);
        segA(0.31f, 0.30f, 0.31f, 0.74f);
        break;
    case 'E':
        segA(0.11f, 0.10f, 0.11f, 0.90f);
        segA(0.11f, 0.10f, 0.53f, 0.10f);
        segA(0.11f, 0.50f, 0.46f, 0.50f);
        segA(0.11f, 0.90f, 0.53f, 0.90f);
        break;
    case 'V':
        segA(0.08f, 0.10f, 0.31f, 0.90f);
        segA(0.54f, 0.10f, 0.31f, 0.90f);
        break;
    case 'N':
        segA(0.10f, 0.90f, 0.10f, 0.10f);
        segA(0.10f, 0.10f, 0.52f, 0.90f);
        segA(0.52f, 0.90f, 0.52f, 0.10f);
        break;
    case 'T':
        segA(0.07f, 0.10f, 0.55f, 0.10f);
        segA(0.31f, 0.10f, 0.31f, 0.90f);
        break;
    default:
        break;
    }
    return d;
}

inline void BlendPixel(std::uint8_t* px, float r, float g, float b, float a) {
    if (a <= 0.001f) {
        return;
    }
    if (a >= 0.999f) {
        px[0] = static_cast<std::uint8_t>(ClampF(r, 0.0f, 255.0f) + 0.5f);
        px[1] = static_cast<std::uint8_t>(ClampF(g, 0.0f, 255.0f) + 0.5f);
        px[2] = static_cast<std::uint8_t>(ClampF(b, 0.0f, 255.0f) + 0.5f);
        return;
    }
    const float inv = 1.0f - a;
    px[0] = static_cast<std::uint8_t>(ClampF(px[0] * inv + r * a, 0.0f, 255.0f) + 0.5f);
    px[1] = static_cast<std::uint8_t>(ClampF(px[1] * inv + g * a, 0.0f, 255.0f) + 0.5f);
    px[2] = static_cast<std::uint8_t>(ClampF(px[2] * inv + b * a, 0.0f, 255.0f) + 0.5f);
}

inline int FormatCount(std::uint32_t players, char out[8]) {
    if (players == 0) {
        out[0] = '\0';
        return 0;
    }
    if (players > MaxDisplayCount) {
        out[0] = '9';
        out[1] = '9';
        out[2] = '9';
        out[3] = '+';
        out[4] = '\0';
        return 4;
    }
    char tmp[8];
    int n = 0;
    std::uint32_t v = players;
    while (v > 0 && n < 7) {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
    for (int i = 0; i < n; ++i) {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
    return n;
}

inline void DrawPlayerPill(std::uint8_t* rgb, int w, int h, float s, std::uint32_t players,
                           bool friends_accent) {
    char text[8];
    const int len = FormatCount(players, text);
    if (len <= 0) {
        return;
    }

    const float pill_x = 11.0f * s;
    const float pill_y = 11.0f * s;
    const float pill_h = 40.0f * s;
    const float pill_r = pill_h * 0.5f;

    const float dot_cx = pill_x + 20.0f * s;
    const float dot_cy = pill_y + pill_h * 0.5f;
    const float dot_r = 6.4f * s;
    const float glow_r = 11.5f * s;

    const float glyph_h = 21.0f * s;
    const float glyph_w = glyph_h * 0.62f;
    const float glyph_gap = 2.6f * s;
    const float stroke_r = 1.65f * s;

    const float text_x0 = pill_x + 35.0f * s;
    const float text_y0 = pill_y + (pill_h - glyph_h) * 0.5f;
    const float text_w =
        static_cast<float>(len) * glyph_w + static_cast<float>(len - 1) * glyph_gap;

    const float pill_w = (text_x0 - pill_x) + text_w + 14.0f * s;
    const float pill_cx = pill_x + pill_w * 0.5f;
    const float pill_cy = pill_y + pill_h * 0.5f;
    const float pill_hx = pill_w * 0.5f;
    const float pill_hy = pill_h * 0.5f;

    const float dot_R = friends_accent ? 56.0f : 46.0f;
    const float dot_G = friends_accent ? 189.0f : 232.0f;
    const float dot_B = friends_accent ? 248.0f : 124.0f;
    const float rim_R = friends_accent ? 83.0f : 255.0f;
    const float rim_G = friends_accent ? 211.0f : 255.0f;
    const float rim_B = friends_accent ? 255.0f : 255.0f;
    const float rim_A = friends_accent ? 0.55f : 0.26f;

    const int x_min = std::max(0, static_cast<int>(std::floor(pill_x - 6.0f * s)));
    const int y_min = std::max(0, static_cast<int>(std::floor(pill_y - 4.0f * s)));
    const int x_max = std::min(w - 1, static_cast<int>(std::ceil(pill_x + pill_w + 6.0f * s)));
    const int y_max = std::min(h - 1, static_cast<int>(std::ceil(pill_y + pill_h + 8.0f * s)));

    const float aa = 1.0f;
    for (int y = y_min; y <= y_max; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = x_min; x <= x_max; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            std::uint8_t* dst =
                rgb + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                       static_cast<std::size_t>(x)) *
                          3;

            const float sd_shadow =
                SdRoundBox(px, py, pill_cx, pill_cy + 2.2f * s, pill_hx + 0.5f * s,
                           pill_hy + 0.5f * s, pill_r);
            if (sd_shadow < 4.5f * s) {
                const float sh_a = (1.0f - SmoothStep(-0.5f * s, 4.5f * s, sd_shadow)) * 0.34f;
                BlendPixel(dst, 0.0f, 0.0f, 0.0f, sh_a);
            }

            const float sd_pill = SdRoundBox(px, py, pill_cx, pill_cy, pill_hx, pill_hy, pill_r);
            if (sd_pill < aa) {
                const float fill_a = (1.0f - SmoothStep(-aa * 0.5f, aa * 0.5f, sd_pill)) * 0.86f;
                BlendPixel(dst, 14.0f, 19.0f, 27.0f, fill_a);

                const float rim_dist = std::fabs(sd_pill + 0.85f * s);
                if (rim_dist < 0.85f * s + aa * 0.5f) {
                    const float ra =
                        (1.0f - SmoothStep(0.60f * s, 0.60f * s + aa, rim_dist)) * rim_A;
                    BlendPixel(dst, rim_R, rim_G, rim_B, ra);
                }
            }

            const float ddx = px - dot_cx;
            const float ddy = py - dot_cy;
            const float dot_d = std::sqrt(ddx * ddx + ddy * ddy);
            if (dot_d < glow_r) {
                const float glow_a = (1.0f - SmoothStep(dot_r * 0.6f, glow_r, dot_d)) * 0.36f;
                BlendPixel(dst, dot_R, dot_G, dot_B, glow_a);
            }
            if (dot_d < dot_r + aa) {
                const float core_a = 1.0f - SmoothStep(dot_r - aa * 0.5f, dot_r + aa * 0.5f, dot_d);
                BlendPixel(dst, dot_R, dot_G, dot_B, core_a);
            }

            if (py >= text_y0 - stroke_r - aa && py <= text_y0 + glyph_h + stroke_r + aa &&
                px >= text_x0 - stroke_r - aa && px <= text_x0 + text_w + stroke_r + aa) {
                float min_d = 1e6f;
                const float v = (py - text_y0) / glyph_h;
                for (int i = 0; i < len; ++i) {
                    const float gx = text_x0 + static_cast<float>(i) * (glyph_w + glyph_gap);
                    if (px < gx - stroke_r - aa || px > gx + glyph_w + stroke_r + aa) {
                        continue;
                    }
                    const float u = (px - gx) / glyph_w;
                    const float gd = GlyphDist(text[i], u, v) * glyph_h;
                    if (gd < min_d) {
                        min_d = gd;
                    }
                }
                if (min_d < stroke_r + aa) {
                    const float glyph_a =
                        1.0f - SmoothStep(stroke_r - aa * 0.55f, stroke_r + aa * 0.55f, min_d);
                    BlendPixel(dst, 255.0f, 255.0f, 255.0f, glyph_a);
                }
            }
        }
    }
}

inline void DrawSupportedMark(std::uint8_t* rgb, int w, int h, float s) {
    const float pill_x = 11.0f * s;
    const float pill_y = 11.0f * s;
    const float pill_h = 28.0f * s;
    const float pill_w = 46.0f * s;
    const float pill_r = pill_h * 0.5f;
    const float pill_cx = pill_x + pill_w * 0.5f;
    const float pill_cy = pill_y + pill_h * 0.5f;
    const float dot_r = 4.6f * s;
    const float d1x = pill_cx - 8.2f * s;
    const float d2x = pill_cx + 8.2f * s;
    const float aa = 1.0f;

    const int x_min = std::max(0, static_cast<int>(std::floor(pill_x - 4.0f * s)));
    const int y_min = std::max(0, static_cast<int>(std::floor(pill_y - 3.0f * s)));
    const int x_max = std::min(w - 1, static_cast<int>(std::ceil(pill_x + pill_w + 4.0f * s)));
    const int y_max = std::min(h - 1, static_cast<int>(std::ceil(pill_y + pill_h + 6.0f * s)));

    for (int y = y_min; y <= y_max; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = x_min; x <= x_max; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            std::uint8_t* dst =
                rgb + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                       static_cast<std::size_t>(x)) *
                          3;

            const float sd_sh = SdRoundBox(px, py, pill_cx, pill_cy + 1.8f * s, pill_w * 0.5f,
                                           pill_h * 0.5f, pill_r);
            if (sd_sh < 3.5f * s) {
                BlendPixel(dst, 0.0f, 0.0f, 0.0f,
                           (1.0f - SmoothStep(-0.5f * s, 3.5f * s, sd_sh)) * 0.28f);
            }

            const float sd =
                SdRoundBox(px, py, pill_cx, pill_cy, pill_w * 0.5f, pill_h * 0.5f, pill_r);
            if (sd < aa) {
                BlendPixel(dst, 16.0f, 40.0f, 58.0f,
                           (1.0f - SmoothStep(-aa * 0.5f, aa * 0.5f, sd)) * 0.80f);
                const float rd = std::fabs(sd + 0.8f * s);
                if (rd < 0.8f * s + aa * 0.5f) {
                    BlendPixel(dst, 83.0f, 211.0f, 196.0f,
                               (1.0f - SmoothStep(0.55f * s, 0.55f * s + aa, rd)) * 0.45f);
                }
            }

            const float d1 =
                std::sqrt((px - d1x) * (px - d1x) + (py - pill_cy) * (py - pill_cy));
            if (d1 < dot_r + aa) {
                BlendPixel(dst, 83.0f, 211.0f, 196.0f,
                           1.0f - SmoothStep(dot_r - aa * 0.5f, dot_r + aa * 0.5f, d1));
            }
            const float d2 =
                std::sqrt((px - d2x) * (px - d2x) + (py - pill_cy) * (py - pill_cy));
            if (d2 < dot_r + aa) {
                BlendPixel(dst, 255.0f, 255.0f, 255.0f,
                           1.0f - SmoothStep(dot_r - aa * 0.5f, dot_r + aa * 0.5f, d2));
            }
        }
    }
}

inline void DrawEventPill(std::uint8_t* rgb, int w, int h, float s) {
    constexpr const char kWord[] = "EVENT";
    constexpr int kLen = 5;

    const float pill_h = 32.0f * s;
    const float pill_r = pill_h * 0.5f;
    const float glyph_h = 15.0f * s;
    const float glyph_w = glyph_h * 0.62f;
    const float glyph_gap = 2.6f * s;
    const float stroke_r = 1.45f * s;
    const float text_w = kLen * glyph_w + (kLen - 1) * glyph_gap;
    const float pill_w = text_w + 22.0f * s;
    const float pill_x = static_cast<float>(w) - 11.0f * s - pill_w;
    const float pill_y = 11.0f * s;
    const float pill_cx = pill_x + pill_w * 0.5f;
    const float pill_cy = pill_y + pill_h * 0.5f;
    const float text_x0 = pill_x + (pill_w - text_w) * 0.5f;
    const float text_y0 = pill_y + (pill_h - glyph_h) * 0.5f;
    const float aa = 1.0f;

    const int x_min = std::max(0, static_cast<int>(std::floor(pill_x - 5.0f * s)));
    const int y_min = std::max(0, static_cast<int>(std::floor(pill_y - 4.0f * s)));
    const int x_max = std::min(w - 1, static_cast<int>(std::ceil(pill_x + pill_w + 5.0f * s)));
    const int y_max = std::min(h - 1, static_cast<int>(std::ceil(pill_y + pill_h + 7.0f * s)));

    for (int y = y_min; y <= y_max; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = x_min; x <= x_max; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            std::uint8_t* dst =
                rgb + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                       static_cast<std::size_t>(x)) *
                          3;

            const float sd_sh = SdRoundBox(px, py, pill_cx, pill_cy + 2.0f * s, pill_w * 0.5f,
                                           pill_h * 0.5f, pill_r);
            if (sd_sh < 4.0f * s) {
                BlendPixel(dst, 0.0f, 0.0f, 0.0f,
                           (1.0f - SmoothStep(-0.5f * s, 4.0f * s, sd_sh)) * 0.36f);
            }

            const float sd =
                SdRoundBox(px, py, pill_cx, pill_cy, pill_w * 0.5f, pill_h * 0.5f, pill_r);
            if (sd < aa) {
                const float t = ClampF((px - pill_x) / pill_w, 0.0f, 1.0f);
                const float cr = 232.0f + (245.0f - 232.0f) * t;
                const float cg = 82.0f + (135.0f - 82.0f) * t;
                const float cb = 24.0f + (32.0f - 24.0f) * t;
                BlendPixel(dst, cr, cg, cb,
                           (1.0f - SmoothStep(-aa * 0.5f, aa * 0.5f, sd)) * 0.94f);

                const float rd = std::fabs(sd + 0.8f * s);
                if (rd < 0.8f * s + aa * 0.5f) {
                    BlendPixel(dst, 255.0f, 240.0f, 210.0f,
                               (1.0f - SmoothStep(0.55f * s, 0.55f * s + aa, rd)) * 0.40f);
                }
            }

            if (py >= text_y0 - stroke_r - aa && py <= text_y0 + glyph_h + stroke_r + aa &&
                px >= text_x0 - stroke_r - aa && px <= text_x0 + text_w + stroke_r + aa) {
                float min_d = 1e6f;
                const float v = (py - text_y0) / glyph_h;
                for (int i = 0; i < kLen; ++i) {
                    const float gx = text_x0 + static_cast<float>(i) * (glyph_w + glyph_gap);
                    if (px < gx - stroke_r - aa || px > gx + glyph_w + stroke_r + aa) {
                        continue;
                    }
                    const float u = (px - gx) / glyph_w;
                    const float gd = GlyphDist(kWord[i], u, v) * glyph_h;
                    if (gd < min_d) {
                        min_d = gd;
                    }
                }
                if (min_d < stroke_r + aa) {
                    BlendPixel(dst, 255.0f, 255.0f, 255.0f,
                               1.0f - SmoothStep(stroke_r - aa * 0.55f, stroke_r + aa * 0.55f,
                                                 min_d));
                }
            }
        }
    }
}

inline void DrawUpdateBadge(std::uint8_t* rgb, int w, int h, float s) {
    const float rad = 18.0f * s;
    const float cx = static_cast<float>(w) - 12.0f * s - rad;
    const float cy = static_cast<float>(h) - 12.0f * s - rad;
    const float sr = 2.1f * s;
    const float aa = 1.0f;

    const int x_min = std::max(0, static_cast<int>(std::floor(cx - rad - 5.0f * s)));
    const int y_min = std::max(0, static_cast<int>(std::floor(cy - rad - 4.0f * s)));
    const int x_max = std::min(w - 1, static_cast<int>(std::ceil(cx + rad + 5.0f * s)));
    const int y_max = std::min(h - 1, static_cast<int>(std::ceil(cy + rad + 7.0f * s)));

    for (int y = y_min; y <= y_max; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = x_min; x <= x_max; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            std::uint8_t* dst =
                rgb + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                       static_cast<std::size_t>(x)) *
                          3;

            const float sh_d = std::sqrt((px - cx) * (px - cx) +
                                         (py - (cy + 2.0f * s)) * (py - (cy + 2.0f * s))) -
                               rad;
            if (sh_d < 4.0f * s) {
                BlendPixel(dst, 0.0f, 0.0f, 0.0f,
                           (1.0f - SmoothStep(-0.5f * s, 4.0f * s, sh_d)) * 0.38f);
            }

            const float cd = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy)) - rad;
            if (cd < aa) {
                BlendPixel(dst, 245.0f, 158.0f, 11.0f,
                           (1.0f - SmoothStep(-aa * 0.5f, aa * 0.5f, cd)) * 0.95f);
                const float rd = std::fabs(cd + 0.9f * s);
                if (rd < 0.9f * s + aa * 0.5f) {
                    BlendPixel(dst, 255.0f, 245.0f, 200.0f,
                               (1.0f - SmoothStep(0.6f * s, 0.6f * s + aa, rd)) * 0.45f);
                }
            }

            const float d_stem = DistSeg(px, py, cx, cy - 7.5f * s, cx, cy + 8.0f * s);
            const float d_left = DistSeg(px, py, cx, cy - 7.5f * s, cx - 6.8f * s, cy - 0.5f * s);
            const float d_rgt = DistSeg(px, py, cx, cy - 7.5f * s, cx + 6.8f * s, cy - 0.5f * s);
            const float ad = std::min(d_stem, std::min(d_left, d_rgt));
            if (ad < sr + aa) {
                BlendPixel(dst, 16.0f, 21.0f, 31.0f,
                           1.0f - SmoothStep(sr - aa * 0.5f, sr + aa * 0.5f, ad));
            }
        }
    }
}

inline void AppendStr(char* dst, std::size_t cap, std::size_t* pos, const char* s) {
    if (!dst || !pos || !s) {
        return;
    }
    while (*s != '\0' && *pos + 1 < cap) {
        dst[(*pos)++] = *s++;
    }
    if (*pos < cap) {
        dst[*pos] = '\0';
    }
}

inline void AppendU32(char* dst, std::size_t cap, std::size_t* pos, std::uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < 11) {
            tmp[n++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    for (int i = n - 1; i >= 0 && *pos + 1 < cap; --i) {
        dst[(*pos)++] = tmp[i];
    }
    if (*pos < cap) {
        dst[*pos] = '\0';
    }
}

} // namespace detail

/// Composites all enabled HOME tile badges onto an RGB24 icon buffer in-place.
inline void CompositeHomeBadgesRgb(std::uint8_t* rgb, int w, int h, const TileRenderSpec& spec) {
    if (rgb == nullptr || w < 64 || h < 64) {
        return;
    }
    const float s = static_cast<float>(w < h ? w : h) / 256.0f;

    if (spec.players > 0 && (spec.features & FeatureBadgePill) != 0) {
        const bool friends_hl = (spec.friends > 0) && ((spec.features & FeatureFriendsAccent) != 0);
        detail::DrawPlayerPill(rgb, w, h, s, spec.players, friends_hl);
    } else if (spec.players == 0 && (spec.flags & TileFlagSupported) != 0 &&
               (spec.features & FeatureSupportedMark) != 0) {
        detail::DrawSupportedMark(rgb, w, h, s);
    }

    if ((spec.flags & TileFlagEventLive) != 0 && (spec.features & FeatureEventTag) != 0) {
        detail::DrawEventPill(rgb, w, h, s);
    }

    if (spec.has_update && (spec.features & FeatureUpdateBadge) != 0) {
        detail::DrawUpdateBadge(rgb, w, h, s);
    }
}

/// Appends live OpenPak status to every non-empty NACP title slot (strictly qlaunch-only).
inline void DecorateNacpTitleBanner(std::uint8_t* nacp, std::size_t nacp_size,
                                    const TileRenderSpec& spec) {
    if (nacp == nullptr || nacp_size < 0x3000 || (spec.features & FeatureTitleBanner) == 0) {
        return;
    }

    char suffix[96];
    std::size_t slen = 0;
    suffix[0] = '\0';

    if (spec.friends > 0 && (spec.features & FeatureFriendsAccent) != 0) {
        detail::AppendStr(suffix, sizeof(suffix), &slen, " \xC2\xB7 ");
        detail::AppendU32(suffix, sizeof(suffix), &slen, spec.friends);
        detail::AppendStr(suffix, sizeof(suffix), &slen,
                          spec.friends == 1 ? " friend" : " friends");
    }
    if (spec.players > 0) {
        detail::AppendStr(suffix, sizeof(suffix), &slen, " \xC2\xB7 ");
        detail::AppendU32(suffix, sizeof(suffix), &slen, spec.players);
        detail::AppendStr(suffix, sizeof(suffix), &slen, " online");
    }
    if ((spec.flags & TileFlagEventLive) != 0 && (spec.features & FeatureEventTag) != 0) {
        detail::AppendStr(suffix, sizeof(suffix), &slen, " \xC2\xB7 Event Live!");
    }
    if (spec.has_update && (spec.features & FeatureUpdateBadge) != 0) {
        detail::AppendStr(suffix, sizeof(suffix), &slen, " \xC2\xB7 Update available");
    }

    if (slen == 0) {
        return;
    }

    for (std::size_t lang = 0; lang < 16; ++lang) {
        char* name = reinterpret_cast<char*>(nacp + lang * 0x300);
        if (name[0] == '\0') {
            continue;
        }
        std::size_t nlen = 0;
        while (nlen < 511 && name[nlen] != '\0') {
            ++nlen;
        }
        if (nlen == 0 || nlen + slen >= 511) {
            continue;
        }
        std::memcpy(name + nlen, suffix, slen + 1);
    }
}

} // namespace OpenPak::HomeBadgesCore
