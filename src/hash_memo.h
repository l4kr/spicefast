#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

inline uint64_t fnv_mix(uint64_t h, const void *p, size_t n) {
    auto b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

inline uint64_t quick_hash(const void *p, size_t n) {
    constexpr uint64_t p1 = 0x9E3779B185EBCA87ull, p2 = 0xC2B2AE3D27D4EB4Full, p3 = 0x165667B19E3779F9ull;
    auto b = static_cast<const uint8_t *>(p);
    auto rotl = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    auto round = [&](uint64_t acc, uint64_t in) { return rotl(acc + in * p2, 31) * p1; };
    uint64_t v[4] = {p1 + p2, p2, 0, 0 - p1};
    size_t i = 0;
    for (; i + 32 <= n; i += 32)
        for (int k = 0; k < 4; k++) {
            uint64_t w;
            std::memcpy(&w, b + i + 8 * k, 8);
            v[k] = round(v[k], w);
        }
    uint64_t h = rotl(v[0], 1) + rotl(v[1], 7) + rotl(v[2], 12) + rotl(v[3], 18) + uint64_t(n);
    for (int k = 0; k < 4; k++) h = (h ^ round(0, v[k])) * p1 + p3;
    for (; i < n; i++) h = rotl(h ^ (b[i] * p3), 11) * p1;
    h ^= h >> 33;
    h *= p2;
    h ^= h >> 29;
    h *= p3;
    return h ^ (h >> 32);
}

class MixMemo {
public:
    static constexpr size_t max_rows = 256;
    static constexpr uint64_t magic = 0x314F4D4548584D53ull;

    void adopt(const std::vector<uint8_t> &blob) {
        rows_.clear();
        dirty_ = false;
        if (blob.size() < 16 || (blob.size() - 16) % sizeof(Row)) return;
        uint64_t head, sum;
        std::memcpy(&head, &blob[0], 8);
        std::memcpy(&sum, &blob[8], 8);
        size_t n = (blob.size() - 16) / sizeof(Row);
        if (head != magic || n > max_rows || sum != fnv_mix(1469598103934665603ull, blob.data() + 16, blob.size() - 16)) return;
        rows_.resize(n);
        if (n) std::memcpy(rows_.data(), blob.data() + 16, n * sizeof(Row));
    }

    uint64_t mix(uint64_t h, const void *p, size_t n) {
        uint64_t q = quick_hash(p, n);
        for (auto &r : rows_)
            if (r.in == h && r.size == n && r.quick == q) return r.out;
        uint64_t out = fnv_mix(h, p, n);
        if (rows_.size() >= max_rows) rows_.erase(rows_.begin(), rows_.begin() + (rows_.size() - max_rows + 1));
        rows_.push_back({h, uint64_t(n), q, out});
        dirty_ = true;
        return out;
    }

    bool dirty() const { return dirty_; }

    std::vector<uint8_t> blob() {
        std::vector<uint8_t> out(16 + rows_.size() * sizeof(Row));
        if (!rows_.empty()) std::memcpy(out.data() + 16, rows_.data(), rows_.size() * sizeof(Row));
        uint64_t sum = fnv_mix(1469598103934665603ull, out.data() + 16, out.size() - 16);
        std::memcpy(out.data(), &magic, 8);
        std::memcpy(out.data() + 8, &sum, 8);
        dirty_ = false;
        return out;
    }

private:
    struct Row {
        uint64_t in, size, quick, out;
    };
    std::vector<Row> rows_;
    bool dirty_ = false;
};
