#include "outline_pass.h"

#include <algorithm>
#include <vector>

static int64_t at(int pitch4, int x, int y) { return int64_t(int32_t(uint32_t(pitch4) * uint32_t(y))) + int64_t(x); }

static uint32_t tinted(uint32_t v, uint32_t strength, uint32_t color) { return (((v * strength) / 255u) & 0xffu) << 24 | color; }

void outline_reference(uint32_t *base, int pitch, int x0, int y0, int w, int h, int passes, uint32_t strength, uint32_t color) {
    int pitch4 = pitch / 4;
    for (int p = 0; p < passes; p++) {
        for (unsigned j = 0; j < unsigned(h); j++)
            for (unsigned i = 0; i < unsigned(w); i++) {
                uint32_t m = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        if (!dx && !dy) continue;
                        if (unsigned(int(i) + dx) >= unsigned(w) || unsigned(int(j) + dy) >= unsigned(h)) continue;
                        uint32_t a = base[at(pitch4, x0 + int(i), y0 + int(j) + dy) + dx] >> 24;
                        m = std::max(m, a);
                    }
                auto &px = base[at(pitch4, x0 + int(i), y0 + int(j))];
                px = (px & 0xffffff00u) | m;
            }
        for (unsigned j = 0; j < unsigned(h); j++)
            for (unsigned i = 0; i < unsigned(w); i++) {
                auto &px = base[at(pitch4, x0 + int(i), y0 + int(j))];
                px &= 0xffu;
                px = tinted(px, strength, color);
            }
    }
}

void outline_fast(uint32_t *base, int pitch, int x0, int y0, int w, int h, int passes, uint32_t strength, uint32_t color) {
    if (w <= 0 || h <= 0 || passes <= 0) return;
    int pitch4 = pitch / 4;
    size_t W = size_t(w), H = size_t(h);
    std::vector<uint8_t> alpha(W * H), across(W * H), sides(W * H);
    uint32_t table[256];
    for (uint32_t v = 0; v < 256; v++) table[v] = tinted(v, strength, color);
    for (size_t j = 0; j < H; j++) {
        const uint32_t *row = base + at(pitch4, x0, y0 + int(j));
        for (size_t i = 0; i < W; i++) alpha[j * W + i] = uint8_t(row[i] >> 24);
    }
    for (int p = 0; p < passes; p++) {
        for (size_t j = 0; j < H; j++) {
            const uint8_t *a = &alpha[j * W];
            uint8_t *s = &sides[j * W], *c = &across[j * W];
            for (size_t i = 0; i < W; i++) {
                uint8_t l = i > 0 ? a[i - 1] : 0, r = i + 1 < W ? a[i + 1] : 0;
                s[i] = std::max(l, r);
                c[i] = std::max(s[i], a[i]);
            }
        }
        for (size_t j = 0; j < H; j++) {
            uint8_t *out = &alpha[j * W];
            const uint8_t *up = j > 0 ? &across[(j - 1) * W] : nullptr, *down = j + 1 < H ? &across[(j + 1) * W] : nullptr, *s = &sides[j * W];
            for (size_t i = 0; i < W; i++) {
                uint8_t m = s[i];
                if (up) m = std::max(m, up[i]);
                if (down) m = std::max(m, down[i]);
                out[i] = uint8_t(table[m] >> 24);
                sides[j * W + i] = m;
            }
        }
        if (p + 1 == passes)
            for (size_t j = 0; j < H; j++) {
                uint32_t *row = base + at(pitch4, x0, y0 + int(j));
                for (size_t i = 0; i < W; i++) row[i] = table[sides[j * W + i]];
            }
    }
}
