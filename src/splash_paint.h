#pragma once

#include <windows.h>

#include <cstdint>

#include "splash_layout.h"

struct SplashTheme {
    int design_w, design_h, bar_percent;
    uint32_t ground, shade, edge, track, from, to, head, caption;
    double fade;
};

const SplashTheme &vortex_theme();
const SplashTheme &iidx_theme();
void splash_set_theme(const SplashTheme &theme);
const SplashTheme &splash_theme();

struct SplashLayout {
    ArtBox box;
    RECT vis{};
    int bar_x = 0, bar_y = 0, bar_w = 0, bar_h = 0;
};

SplashLayout splash_layout(int w, int h);
RECT splash_bar_area(int w, int h);
void splash_paint_bar(uint32_t *px, int w, int h, double p);
RECT splash_status_area(int w, int h);
void splash_paint_status(uint32_t *px, int w, int h, double p, const wchar_t *text);
uint32_t splash_mix(uint32_t a, uint32_t b, double t);
void splash_fill(uint32_t *px, int w, int h, RECT r, uint32_t color);
