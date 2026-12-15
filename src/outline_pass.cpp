#include "outline_pass.h"

#include <emmintrin.h>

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
    size_t W = size_t(w), H = size_t(h), N = W * H;
    thread_local std::vector<uint8_t> alpha, across, sides, row_max;
    if (alpha.size() < N) {
        alpha.resize(N);
        across.resize(N);
        sides.resize(N);
    }
    if (row_max.size() < W) row_max.resize(W);
    uint32_t table[256];
    uint8_t alpha_table[256];
    for (uint32_t v = 0; v < 256; v++) {
        table[v] = tinted(v, strength, color);
        alpha_table[v] = uint8_t(table[v] >> 24);
    }
    for (size_t j = 0; j < H; j++) {
        const uint32_t *row = base + at(pitch4, x0, y0 + int(j));
        uint8_t *dst = alpha.data() + j * W;
        size_t i = 0;
        for (; i + 16 <= W; i += 16) {
            __m128i p0 = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(row + i)), 24);
            __m128i p1 = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(row + i + 4)), 24);
            __m128i p2 = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(row + i + 8)), 24);
            __m128i p3 = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(row + i + 12)), 24);
            __m128i p01 = _mm_packs_epi32(p0, p1);
            __m128i p23 = _mm_packs_epi32(p2, p3);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_packus_epi16(p01, p23));
        }
        for (; i < W; i++) dst[i] = uint8_t(row[i] >> 24);
    }
    uint8_t *rm = row_max.data();
    for (int p = 0; p < passes; p++) {
        for (size_t j = 0; j < H; j++) {
            const uint8_t *a = alpha.data() + j * W;
            uint8_t *s = sides.data() + j * W, *c = across.data() + j * W;
            if (W == 1) {
                s[0] = 0;
                c[0] = a[0];
            } else {
                s[0] = a[1];
                c[0] = a[0] > a[1] ? a[0] : a[1];
                size_t i = 1;
                for (; i + 16 < W; i += 16) {
                    __m128i vl = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i - 1));
                    __m128i vc = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i));
                    __m128i vr = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i + 1));
                    __m128i vs = _mm_max_epu8(vl, vr);
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(s + i), vs);
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(c + i), _mm_max_epu8(vs, vc));
                }
                for (; i + 1 < W; i++) {
                    uint8_t mx = a[i - 1] > a[i + 1] ? a[i - 1] : a[i + 1];
                    s[i] = mx;
                    c[i] = mx > a[i] ? mx : a[i];
                }
                s[W - 1] = a[W - 2];
                c[W - 1] = a[W - 1] > a[W - 2] ? a[W - 1] : a[W - 2];
            }
        }
        bool last = p + 1 == passes;
        for (size_t j = 0; j < H; j++) {
            const uint8_t *up = j > 0 ? across.data() + (j - 1) * W : nullptr;
            const uint8_t *down = j + 1 < H ? across.data() + (j + 1) * W : nullptr;
            const uint8_t *s = sides.data() + j * W;
            const uint8_t *src = s;
            if (up && down) {
                size_t i = 0;
                for (; i + 16 <= W; i += 16) {
                    __m128i vs = _mm_loadu_si128(reinterpret_cast<const __m128i *>(s + i));
                    __m128i vu = _mm_loadu_si128(reinterpret_cast<const __m128i *>(up + i));
                    __m128i vd = _mm_loadu_si128(reinterpret_cast<const __m128i *>(down + i));
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(rm + i), _mm_max_epu8(_mm_max_epu8(vs, vu), vd));
                }
                for (; i < W; i++) {
                    uint8_t m = s[i];
                    if (up[i] > m) m = up[i];
                    if (down[i] > m) m = down[i];
                    rm[i] = m;
                }
                src = rm;
            } else if (up || down) {
                const uint8_t *nb = up ? up : down;
                size_t i = 0;
                for (; i + 16 <= W; i += 16) {
                    __m128i vs = _mm_loadu_si128(reinterpret_cast<const __m128i *>(s + i));
                    __m128i vn = _mm_loadu_si128(reinterpret_cast<const __m128i *>(nb + i));
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(rm + i), _mm_max_epu8(vs, vn));
                }
                for (; i < W; i++) rm[i] = s[i] > nb[i] ? s[i] : nb[i];
                src = rm;
            }
            if (last) {
                uint32_t *row = base + at(pitch4, x0, y0 + int(j));
                size_t i = 0;
                for (; i + 4 <= W; i += 4) {
                    row[i + 0] = table[src[i + 0]];
                    row[i + 1] = table[src[i + 1]];
                    row[i + 2] = table[src[i + 2]];
                    row[i + 3] = table[src[i + 3]];
                }
                for (; i < W; i++) row[i] = table[src[i]];
            } else {
                uint8_t *out = alpha.data() + j * W;
                size_t i = 0;
                for (; i + 4 <= W; i += 4) {
                    out[i + 0] = alpha_table[src[i + 0]];
                    out[i + 1] = alpha_table[src[i + 1]];
                    out[i + 2] = alpha_table[src[i + 2]];
                    out[i + 3] = alpha_table[src[i + 3]];
                }
                for (; i < W; i++) out[i] = alpha_table[src[i]];
            }
        }
    }
}
