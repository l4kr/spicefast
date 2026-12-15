#include "rect_copy.h"

#include <algorithm>
#include <cstring>

size_t copy_rects(const uint8_t *src, size_t src_pitch, uint8_t *dst, size_t dst_pitch, int width, int height, const std::vector<PixelRect> &rects) {
    size_t copied = 0;
    for (auto &r : rects) {
        int x0 = std::max(r.x, 0), y0 = std::max(r.y, 0);
        int x1 = std::min(r.x + std::max(r.w, 0), width), y1 = std::min(r.y + std::max(r.h, 0), height);
        if (x0 >= x1 || y0 >= y1) continue;
        size_t bytes = size_t(x1 - x0) * 4;
        for (int y = y0; y < y1; y++) std::memcpy(dst + y * dst_pitch + size_t(x0) * 4, src + y * src_pitch + size_t(x0) * 4, bytes);
        copied++;
    }
    return copied;
}

size_t pixels_outside(const uint8_t *src, size_t pitch, int width, int height, const std::vector<PixelRect> &rects) {
    if (width <= 0 || height <= 0) return 0;
    std::vector<uint8_t> covered(size_t(width) * size_t(height), 0);
    for (auto &r : rects) {
        int x0 = std::max(r.x, 0), y0 = std::max(r.y, 0);
        int x1 = std::min(r.x + std::max(r.w, 0), width), y1 = std::min(r.y + std::max(r.h, 0), height);
        for (int y = y0; y < y1; y++)
            if (x0 < x1) std::memset(covered.data() + size_t(y) * width + x0, 1, size_t(x1 - x0));
    }
    size_t outside = 0;
    for (int y = 0; y < height; y++) {
        auto row = reinterpret_cast<const uint32_t *>(src + y * pitch);
        auto cov = covered.data() + size_t(y) * width;
        for (int x = 0; x < width; x++) outside += row[x] != 0 && !cov[x];
    }
    return outside;
}
