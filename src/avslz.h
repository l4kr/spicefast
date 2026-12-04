#pragma once
#include <cstddef>
#include <cstdint>

struct CStreamData {
    uint8_t *out_buf;
    uint8_t *in_buf;
    uint32_t out_size;
    uint32_t in_size;
};

struct AvsLz {
    static constexpr uint32_t kWindow = 4096;
    CStreamData io;
    uint8_t hist[2 * kWindow];
    uint64_t total;
    uint32_t flags;
    uint32_t copy_len;
    uint32_t copy_dist;
    uint8_t state;
    uint8_t held;
};

void avslz_init(AvsLz &z);
bool avslz_operate(AvsLz &z);
