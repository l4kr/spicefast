#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

struct AdpcmFormat {
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t block_align = 0;
    uint16_t samples_per_block = 0;
    std::vector<std::pair<int16_t, int16_t>> coefs;
};

bool adpcm_parse_format(const void *wfx, AdpcmFormat &out);
bool adpcm_pcm_compatible(const AdpcmFormat &src, const void *dst_wfx);
uint32_t adpcm_dst_size(const AdpcmFormat &fmt, uint32_t src_bytes);
uint32_t adpcm_src_size(const AdpcmFormat &fmt, uint32_t dst_bytes);
bool adpcm_decode(const AdpcmFormat &fmt, const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len, uint32_t &src_used, uint32_t &dst_used);
