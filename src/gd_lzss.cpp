#include "gd_lzss.h"

#include <cstring>

namespace {

uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

}

uint64_t gd_lzss_decode(uint8_t *dst, const uint8_t *src, int cap) {
    uint32_t size = be32(src), packed = be32(src + 4);
    if (int(size) > cap) return 0xFFFFFFFFu;
    const uint8_t *in = src + 8;
    if (packed == 0) {
        if (int(size) > 0) std::memcpy(dst, in, size);
        return 0;
    }
    const uint8_t *end = in + packed;
    uint8_t *out = dst;
    uint8_t *const out_end = dst + size;
    uint32_t flags = 0;
    for (;;) {
        flags >>= 1;
        if (!(flags & 0x100)) {
            if (in >= end) return 0;
            flags = *in++ | 0xFF00u;
        }
        if (flags & 1) {
            if (in >= end) return 0;
            if (out >= out_end) return 0xFFFFFFFFu;
            *out++ = *in++;
            continue;
        }
        if (in >= end - 1) return 0;
        size_t n = size_t(in[1] & 0xF) + 3;
        size_t pos = size_t(in[1] & 0xF0) << 4 | in[0];
        in += 2;
        if (size_t(out_end - out) < n) return 0xFFFFFFFFu;
        size_t written = size_t(out - dst);
        size_t dist = (0xFEE + written - pos) & 0xFFF;
        if (dist == 0) dist = 0x1000;
        if (dist > written) {
            for (size_t k = 0; k < n; k++, out++) *out = dist > written + k ? 0 : out[-ptrdiff_t(dist)];
        } else if (dist >= n) {
            std::memcpy(out, out - dist, n);
            out += n;
        } else if (dist == 1) {
            std::memset(out, out[-1], n);
            out += n;
        } else {
            const uint8_t *from = out - dist;
            for (size_t k = 0; k < n; k++) out[k] = from[k];
            out += n;
        }
    }
}
