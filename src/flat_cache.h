#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

inline uint64_t fast_hash64(const void *data, size_t len) {
    auto p = static_cast<const uint8_t *>(data);
    uint64_t h = 0x9e3779b97f4a7c15ull ^ (uint64_t(len) * 0xbf58476d1ce4e5b9ull);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h ^= v * 0x94d049bb133111ebull;
        h = (h << 31) | (h >> 33);
        h *= 0xbf58476d1ce4e5b9ull;
    }
    if (i < len) {
        uint64_t tail = 0;
        std::memcpy(&tail, p + i, len - i);
        h ^= tail * 0x94d049bb133111ebull;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h ? h : 1;
}

struct FlatIndex {
    struct Slot {
        uint64_t hash = 0;
        uint32_t offset = 0;
    };

    std::vector<Slot> slots;
    size_t mask = 0;
    size_t count = 0;

    void reset(size_t expected) {
        size_t cap = 64;
        while (cap < (SIZE_MAX >> 1) && cap / 2 < expected) cap <<= 1;
        slots.assign(cap, Slot{});
        mask = cap - 1;
        count = 0;
    }

    void grow() {
        size_t next_cap = slots.empty() ? 64 : slots.size() * 2;
        std::vector<Slot> next(next_cap);
        size_t next_mask = next_cap - 1;
        for (const auto &s : slots) {
            if (!s.hash) continue;
            size_t idx = size_t(s.hash) & next_mask;
            while (next[idx].hash) idx = (idx + 1) & next_mask;
            next[idx] = s;
        }
        slots.swap(next);
        mask = next_mask;
    }

    template <typename Equal>
    bool put(uint64_t hash, uint32_t offset, Equal &&equal) {
        if (!hash) hash = 1;
        if (slots.empty() || (count + 1) * 2 > slots.size()) grow();
        size_t idx = size_t(hash) & mask;
        while (slots[idx].hash) {
            if (slots[idx].hash == hash && equal(slots[idx].offset)) {
                slots[idx].offset = offset;
                return false;
            }
            idx = (idx + 1) & mask;
        }
        slots[idx] = {hash, offset};
        count++;
        return true;
    }

    template <typename Equal>
    bool find(uint64_t hash, uint32_t &offset, Equal &&equal) const {
        if (slots.empty()) return false;
        if (!hash) hash = 1;
        size_t idx = size_t(hash) & mask;
        while (slots[idx].hash) {
            if (slots[idx].hash == hash && equal(slots[idx].offset)) {
                offset = slots[idx].offset;
                return true;
            }
            idx = (idx + 1) & mask;
        }
        return false;
    }
};
