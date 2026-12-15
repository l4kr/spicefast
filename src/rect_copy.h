#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

struct PixelRect {
    int x, y, w, h;
};

size_t copy_rects(const uint8_t *src, size_t src_pitch, uint8_t *dst, size_t dst_pitch, int width, int height, const std::vector<PixelRect> &rects);
size_t pixels_outside(const uint8_t *src, size_t pitch, int width, int height, const std::vector<PixelRect> &rects);

struct ShadowAtlas {
    void *texture = nullptr;
    uint8_t *shadow = nullptr;
    size_t pitch = 0;
    unsigned w = 0, h = 0;
    std::vector<PixelRect> pending;
    size_t placed = 0;
    bool sent = false;
};

template <typename Lock, typename Unlock>
size_t send_atlases(ShadowAtlas *atlases, size_t n, Lock lock, Unlock unlock) {
    size_t failed = 0;
    for (size_t i = 0; i < n; i++) {
        ShadowAtlas &a = atlases[i];
        if (a.pending.empty() || a.sent) continue;
        uint8_t *bits = nullptr;
        size_t pitch = 0;
        if (!lock(a.texture, bits, pitch)) {
            failed++;
            continue;
        }
        size_t placed = copy_rects(a.shadow, a.pitch, bits, pitch, int(a.w), int(a.h), a.pending);
        if (unlock(a.texture)) {
            a.placed = placed;
            a.sent = true;
        } else {
            failed++;
        }
    }
    return failed;
}
