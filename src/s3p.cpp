#include "s3p.h"

#include <cstring>

static uint32_t u32(const uint8_t *p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::vector<std::pair<const uint8_t *, uint32_t>> s3p_entries(const uint8_t *data, size_t size) {
    std::vector<std::pair<const uint8_t *, uint32_t>> out;
    if (!data || size < 8 || std::memcmp(data, "S3P0", 4) != 0) return out;
    uint64_t count = u32(data + 4);
    if (count * 8 + 0x14 > size) return out;
    for (uint64_t i = 0; i < count; i++) {
        int32_t off;
        std::memcpy(&off, data + 8 + i * 8, 4);
        if (off < 0 || uint64_t(off) + 0x20 > size) continue;
        const uint8_t *e = data + off;
        if (std::memcmp(e, "S3V0", 4) != 0) continue;
        uint64_t hdr = u32(e + 4), len = u32(e + 8);
        if (uint64_t(off) + hdr + len > size) continue;
        out.emplace_back(e + hdr, static_cast<uint32_t>(len));
    }
    return out;
}
