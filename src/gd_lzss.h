#pragma once
#include <cstdint>

uint64_t gd_lzss_decode(uint8_t *dst, const uint8_t *src, int cap);
