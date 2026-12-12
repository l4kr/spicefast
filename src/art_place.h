#pragma once

#include <cstdint>
#include <vector>

struct Art {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
};

struct Affine {
    double a, b, c, d, tx, ty;
};

enum class ArtBlend { Normal, Add };

void art_place(Art &dst, const Art &src, const Affine &m, ArtBlend blend, double alpha, int top, int bottom, int pad);
Art art_hue(const Art &src, double turns, double sat = 0);
void art_shade(Art &dst, int top, int bottom, uint32_t color, double alpha);
