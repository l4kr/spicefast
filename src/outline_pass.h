#pragma once

#include <cstdint>

void outline_reference(uint32_t *base, int pitch, int x0, int y0, int w, int h, int passes, uint32_t strength, uint32_t color);
void outline_fast(uint32_t *base, int pitch, int x0, int y0, int w, int h, int passes, uint32_t strength, uint32_t color);
