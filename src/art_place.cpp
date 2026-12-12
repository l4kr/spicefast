#include "art_place.h"

#include <algorithm>
#include <cmath>

static uint32_t sample(const Art &src, int pad, double u, double v) {
    int iw = src.w - 2 * pad, ih = src.h - 2 * pad;
    double x = std::clamp(u - 0.5, 0.0, double(iw - 1)), y = std::clamp(v - 0.5, 0.0, double(ih - 1));
    int x0 = int(x), y0 = int(y), x1 = std::min(x0 + 1, iw - 1), y1 = std::min(y0 + 1, ih - 1);
    double fx = x - x0, fy = y - y0;
    auto at = [&](int xx, int yy) { return src.px[size_t(yy + pad) * src.w + xx + pad]; };
    uint32_t p00 = at(x0, y0), p10 = at(x1, y0), p01 = at(x0, y1), p11 = at(x1, y1);
    uint32_t out = 0;
    for (int s = 0; s < 32; s += 8) {
        double c = ((p00 >> s) & 255) * (1 - fx) * (1 - fy) + ((p10 >> s) & 255) * fx * (1 - fy) + ((p01 >> s) & 255) * (1 - fx) * fy + ((p11 >> s) & 255) * fx * fy;
        out |= uint32_t(std::min(255.0, c + 0.5)) << s;
    }
    return out;
}

void art_place(Art &dst, const Art &src, const Affine &m, ArtBlend blend, double alpha, int top, int bottom, int pad) {
    int iw = src.w - 2 * pad, ih = src.h - 2 * pad;
    double det = m.a * m.d - m.b * m.c;
    if (iw <= 0 || ih <= 0 || std::abs(det) < 1e-12 || alpha <= 0) return;
    double xs[4] = {0, double(iw), 0, double(iw)}, ys[4] = {0, 0, double(ih), double(ih)};
    double lx = 1e18, hx = -1e18, ly = 1e18, hy = -1e18;
    for (int i = 0; i < 4; i++) {
        double x = m.a * xs[i] + m.c * ys[i] + m.tx, y = m.b * xs[i] + m.d * ys[i] + m.ty;
        lx = std::min(lx, x);
        hx = std::max(hx, x);
        ly = std::min(ly, y);
        hy = std::max(hy, y);
    }
    int x0 = std::max(0, int(std::floor(lx))), x1 = std::min(dst.w, int(std::ceil(hx)));
    int y0 = std::max({0, top, int(std::floor(ly))}), y1 = std::min({dst.h, bottom, int(std::ceil(hy))});
    double sx = std::hypot(m.a, m.b), sy = std::hypot(m.c, m.d);
    int nx = sx < 1 ? std::min(5, int(std::ceil(1 / sx - 1e-9))) : 1, ny = sy < 1 ? std::min(5, int(std::ceil(1 / sy - 1e-9))) : 1;
    uint32_t k = uint32_t(std::clamp(alpha, 0.0, 1.0) * 256 + 0.5);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            uint32_t sum[4] = {};
            int hits = 0;
            for (int j = 0; j < ny; j++)
                for (int i = 0; i < nx; i++) {
                    double px = x + (i + 0.5) / nx - m.tx, py = y + (j + 0.5) / ny - m.ty;
                    double u = (m.d * px - m.c * py) / det, v = (-m.b * px + m.a * py) / det;
                    if (u < 0 || u >= iw || v < 0 || v >= ih) continue;
                    uint32_t c = sample(src, pad, u, v);
                    for (int q = 0; q < 4; q++) sum[q] += (c >> (q * 8)) & 255;
                    hits++;
                }
            if (!hits) continue;
            uint32_t n = uint32_t(nx * ny), s = 0;
            for (int q = 0; q < 4; q++) s |= ((sum[q] + n / 2) / n) << (q * 8);
            uint32_t sa = ((s >> 24) * k) >> 8;
            if (!sa && blend == ArtBlend::Normal) continue;
            uint32_t &d = dst.px[size_t(y) * dst.w + x], out = d & 0xff000000u;
            for (int c = 0; c < 24; c += 8) {
                uint32_t sc = (((s >> c) & 255) * k) >> 8, dc = (d >> c) & 255;
                uint32_t v2 = blend == ArtBlend::Add ? std::min<uint32_t>(255, dc + sc) : std::min<uint32_t>(255, sc + (dc * (255 - sa) + 127) / 255);
                out |= v2 << c;
            }
            d = out;
        }
}

static double hue_part(double p, double q, double t) {
    if (t < 0) t += 1;
    if (t > 1) t -= 1;
    if (t < 1.0 / 6) return p + (q - p) * 6 * t;
    if (t < 0.5) return q;
    if (t < 2.0 / 3) return p + (q - p) * (2.0 / 3 - t) * 6;
    return p;
}

Art art_hue(const Art &src, double turns, double sat) {
    Art out = src;
    for (auto &px : out.px) {
        uint32_t a = px >> 24;
        if (!a) continue;
        double r = std::min(1.0, double((px >> 16) & 255) / a), g = std::min(1.0, double((px >> 8) & 255) / a), b = std::min(1.0, double(px & 255) / a);
        double hi = std::max({r, g, b}), lo = std::min({r, g, b}), l = (hi + lo) / 2;
        double d = hi - lo, s = 0, h = 0;
        if (d < 1e-9) {
            if (sat <= 0) continue;
        } else {
            s = l > 0.5 ? d / (2 - hi - lo) : d / (hi + lo);
            if (hi == r) h = (g - b) / d + (g < b ? 6 : 0);
            else if (hi == g) h = (b - r) / d + 2;
            else h = (r - g) / d + 4;
            h /= 6;
        }
        s = std::clamp(s + sat, 0.0, 1.0);
        h += turns;
        h -= std::floor(h);
        double q = l < 0.5 ? l * (1 + s) : l + s - l * s, p = 2 * l - q;
        double rgb[3] = {hue_part(p, q, h + 1.0 / 3), hue_part(p, q, h), hue_part(p, q, h - 1.0 / 3)};
        uint32_t c = a << 24;
        for (int i = 0; i < 3; i++) c |= uint32_t(std::clamp(rgb[i], 0.0, 1.0) * a + 0.5) << (16 - i * 8);
        px = c;
    }
    return out;
}

void art_shade(Art &dst, int top, int bottom, uint32_t color, double alpha) {
    top = std::max(0, top);
    bottom = std::min(dst.h, bottom);
    double t = std::clamp(alpha, 0.0, 1.0);
    for (int y = top; y < bottom; y++)
        for (int x = 0; x < dst.w; x++) {
            uint32_t &d = dst.px[size_t(y) * dst.w + x], out = d & 0xff000000u;
            for (int c = 0; c < 24; c += 8) out |= uint32_t(((d >> c) & 255) * (1 - t) + ((color >> c) & 255) * t + 0.5) << c;
            d = out;
        }
}
