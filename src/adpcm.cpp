#include "adpcm.h"

#include <windows.h>
#include <mmreg.h>

#include <algorithm>
#include <cstring>

namespace {

const int32_t kAdapt[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    768, 614, 512, 409, 307, 230, 230, 230,
};

const int32_t kErr[16] = {
    0, 1, 2, 3, 4, 5, 6, 7,
    -8, -7, -6, -5, -4, -3, -2, -1,
};

inline int32_t clamp16(int32_t v) {
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return v;
}

inline int16_t step_nibble(uint32_t nibble, int32_t c1, int32_t c2, int32_t &delta, int32_t &s1, int32_t &s2) {
    int32_t pred = int32_t(uint32_t(int32_t(uint32_t(s1 * c1) + uint32_t(s2 * c2)) >> 8) + uint32_t(kErr[nibble]) * uint32_t(delta));
    int32_t sample = clamp16(pred);
    s2 = s1;
    s1 = sample;
    delta = int32_t(uint32_t(delta) * uint32_t(kAdapt[nibble])) >> 8;
    if (delta < 16) delta = 16;
    return int16_t(sample);
}

}

bool adpcm_parse_format(const void *raw, AdpcmFormat &out) {
    if (!raw) return false;
    auto wfx = static_cast<const WAVEFORMATEX *>(raw);
    if (wfx->wFormatTag != WAVE_FORMAT_ADPCM) return false;
    if (wfx->nChannels != 1 && wfx->nChannels != 2) return false;
    if (wfx->wBitsPerSample != 4 || wfx->nSamplesPerSec == 0) return false;
    if (wfx->cbSize < 4) return false;
    auto adpcm = static_cast<const ADPCMWAVEFORMAT *>(raw);
    uint16_t spb = adpcm->wSamplesPerBlock;
    uint16_t ncoef = adpcm->wNumCoef;
    if (ncoef == 0 || ncoef > 32 || wfx->cbSize < 4 + ncoef * 4) return false;
    uint16_t hdr_bytes = uint16_t(7 * wfx->nChannels);
    if (wfx->nBlockAlign < hdr_bytes || spb < 2) return false;
    uint32_t max_spb = uint32_t(wfx->nBlockAlign - hdr_bytes) * 2 / wfx->nChannels + 2;
    if (spb > max_spb) return false;
    out.channels = wfx->nChannels;
    out.sample_rate = wfx->nSamplesPerSec;
    out.block_align = wfx->nBlockAlign;
    out.samples_per_block = spb;
    out.coefs.resize(ncoef);
    for (uint16_t i = 0; i < ncoef; i++) {
        out.coefs[i] = {adpcm->aCoef[i].iCoef1, adpcm->aCoef[i].iCoef2};
    }
    return true;
}

bool adpcm_pcm_compatible(const AdpcmFormat &src, const void *dst_raw) {
    if (!dst_raw) return false;
    auto dst = static_cast<const WAVEFORMATEX *>(dst_raw);
    return dst->wFormatTag == WAVE_FORMAT_PCM && dst->nChannels == src.channels &&
           dst->nSamplesPerSec == src.sample_rate && dst->wBitsPerSample == 16 &&
           dst->nBlockAlign == src.channels * 2;
}

uint32_t adpcm_dst_size(const AdpcmFormat &fmt, uint32_t src_bytes) {
    if (fmt.block_align == 0 || fmt.channels == 0 || src_bytes < fmt.block_align) return 0;
    uint64_t blocks = (uint64_t(src_bytes) + fmt.block_align - 1) / fmt.block_align;
    uint64_t bytes = blocks * fmt.samples_per_block * fmt.channels * 2u;
    return bytes > 0xFFFFFFFFull ? 0 : uint32_t(bytes);
}

uint32_t adpcm_src_size(const AdpcmFormat &fmt, uint32_t dst_bytes) {
    if (fmt.samples_per_block == 0 || fmt.channels == 0) return 0;
    uint64_t block_pcm = uint64_t(fmt.samples_per_block) * fmt.channels * 2u;
    if (dst_bytes < block_pcm) return 0;
    uint64_t blocks = dst_bytes / block_pcm;
    uint64_t bytes = blocks * fmt.block_align;
    return bytes > 0xFFFFFFFFull ? 0 : uint32_t(bytes);
}

bool adpcm_decode(const AdpcmFormat &fmt, const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len, uint32_t &src_used, uint32_t &dst_used) {
    src_used = 0;
    dst_used = 0;
    if (fmt.channels != 1 && fmt.channels != 2) return false;
    if (!src || !dst) return src_len == 0;
    const uint32_t ch = fmt.channels;
    const uint32_t hdr_bytes = 7u * ch;
    const uint32_t block_align = fmt.block_align;
    const uint32_t spb = fmt.samples_per_block;
    const uint32_t ncoef = uint32_t(fmt.coefs.size());
    auto out = reinterpret_cast<int16_t *>(dst);
    uint32_t out_cap_frames = dst_len / (ch * 2u);
    uint32_t out_frames = 0;
    uint32_t pos = 0;
    while (pos + hdr_bytes <= src_len) {
        uint32_t avail = std::min(block_align, src_len - pos);
        if (avail < block_align) break;
        if (out_frames + spb > out_cap_frames) break;
        const uint8_t *b = src + pos;
        if (ch == 1) {
            uint8_t pred = b[0];
            if (pred >= ncoef) return false;
            int32_t c1 = fmt.coefs[pred].first;
            int32_t c2 = fmt.coefs[pred].second;
            int16_t d16, s1_16, s2_16;
            std::memcpy(&d16, b + 1, 2);
            std::memcpy(&s1_16, b + 3, 2);
            std::memcpy(&s2_16, b + 5, 2);
            int32_t delta = d16, s1 = s1_16, s2 = s2_16;
            int16_t *op = out + out_frames;
            op[0] = s2_16;
            op[1] = s1_16;
            op += 2;
            uint32_t left = spb - 2;
            const uint8_t *p = b + 7;
            while (left >= 4) {
                uint32_t b0 = p[0], b1 = p[1];
                p += 2;
                op[0] = step_nibble(b0 >> 4, c1, c2, delta, s1, s2);
                op[1] = step_nibble(b0 & 0xFu, c1, c2, delta, s1, s2);
                op[2] = step_nibble(b1 >> 4, c1, c2, delta, s1, s2);
                op[3] = step_nibble(b1 & 0xFu, c1, c2, delta, s1, s2);
                op += 4;
                left -= 4;
            }
            while (left >= 2) {
                uint32_t byte = *p++;
                op[0] = step_nibble(byte >> 4, c1, c2, delta, s1, s2);
                op[1] = step_nibble(byte & 0xFu, c1, c2, delta, s1, s2);
                op += 2;
                left -= 2;
            }
            if (left == 1) {
                op[0] = step_nibble((*p) >> 4, c1, c2, delta, s1, s2);
            }
            out_frames += spb;
        } else {
            uint8_t p0 = b[0], p1 = b[1];
            if (p0 >= ncoef || p1 >= ncoef) return false;
            int32_t c10 = fmt.coefs[p0].first, c20 = fmt.coefs[p0].second;
            int32_t c11 = fmt.coefs[p1].first, c21 = fmt.coefs[p1].second;
            int16_t d0, d1, s10_16, s11_16, s20_16, s21_16;
            std::memcpy(&d0, b + 2, 2);
            std::memcpy(&d1, b + 4, 2);
            std::memcpy(&s10_16, b + 6, 2);
            std::memcpy(&s11_16, b + 8, 2);
            std::memcpy(&s20_16, b + 10, 2);
            std::memcpy(&s21_16, b + 12, 2);
            int32_t delta0 = d0, delta1 = d1;
            int32_t s10 = s10_16, s11 = s11_16, s20 = s20_16, s21 = s21_16;
            int16_t *op = out + size_t(out_frames) * 2;
            op[0] = s20_16;
            op[1] = s21_16;
            op[2] = s10_16;
            op[3] = s11_16;
            op += 4;
            const uint8_t *p = b + 14;
            uint32_t left = spb - 2;
            while (left >= 2) {
                uint32_t b0 = p[0], b1 = p[1];
                p += 2;
                op[0] = step_nibble(b0 >> 4, c10, c20, delta0, s10, s20);
                op[1] = step_nibble(b0 & 0xFu, c11, c21, delta1, s11, s21);
                op[2] = step_nibble(b1 >> 4, c10, c20, delta0, s10, s20);
                op[3] = step_nibble(b1 & 0xFu, c11, c21, delta1, s11, s21);
                op += 4;
                left -= 2;
            }
            if (left) {
                uint32_t byte = *p++;
                op[0] = step_nibble(byte >> 4, c10, c20, delta0, s10, s20);
                op[1] = step_nibble(byte & 0xFu, c11, c21, delta1, s11, s21);
            }
            out_frames += spb;
        }
        pos += block_align;
    }
    src_used = pos;
    dst_used = out_frames * ch * 2u;
    return true;
}
