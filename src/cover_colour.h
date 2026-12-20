#pragma once

#include <algorithm>
#include <cstdint>

namespace ui {

// Sample the packed RGB565 cover once per change. Keep red, green and blue
// families separate so opposing colours don't cancel to grey. Prefer colour
// over black borders or white lettering, but retain monochrome covers.
inline uint32_t cover_colour(const uint8_t *data, int width, int height) {
    if (!data || width <= 0 || height <= 0) return 0x304A63;
    struct Bucket { unsigned r{}, g{}, b{}, weight{}; };
    Bucket buckets[4]{};
    const int dx = std::max(1, (width + 21) / 22), dy = std::max(1, (height + 21) / 22);
    for (int y = dy / 2; y < height; y += dy) {
        for (int x = dx / 2; x < width; x += dx) {
            const auto *pixel = data + 2 * (y * width + x);
            const unsigned rgb = pixel[0] | (pixel[1] << 8);
            const unsigned r = (rgb >> 11) * 255 / 31;
            const unsigned g = ((rgb >> 5) & 63) * 255 / 63;
            const unsigned b = (rgb & 31) * 255 / 31;
            const unsigned peak = std::max({r, g, b});
            const unsigned chroma = peak - std::min({r, g, b});
            auto &bin = buckets[chroma < 20 ? 3 : peak == r ? 0 : peak == g ? 1 : 2];
            const unsigned weight = 12 + chroma;
            bin.r += r * weight;
            bin.g += g * weight;
            bin.b += b * weight;
            bin.weight += weight;
        }
    }
    const auto &best = *std::max_element(buckets, buckets + 4,
        [](const Bucket &a, const Bucket &b) { return a.weight < b.weight; });
    // Limit even a pure white sleeve to a dark backdrop for white text.
    const unsigned scale = std::max({best.r, best.g, best.b, 110 * best.weight});
    return ((14 + best.r * 90 / scale) << 16) |
           ((16 + best.g * 90 / scale) << 8) | (21 + best.b * 90 / scale);
}
} // namespace ui
