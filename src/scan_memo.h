#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include "hash_memo.h"

class ScanMemo {
public:
    struct Key {
        uint64_t identity, offset, size, pattern;
        bool operator<(const Key &o) const { return std::tie(identity, offset, size, pattern) < std::tie(o.identity, o.offset, o.size, o.pattern); }
    };

    using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

    static constexpr size_t max_hits = 4096;
    static constexpr size_t max_ranges = 4096;
    static constexpr uint32_t max_age = 8;
    static constexpr uint64_t magic = 0x32534D454D4E4353ull;

    bool get(const Key &k, std::vector<uint64_t> &hits, Ranges &unknown) {
        auto it = rows_.find(k);
        if (it == rows_.end()) return false;
        hits = it->second.hits;
        unknown = it->second.unknown;
        it->second.used = true;
        return true;
    }

    void put(const Key &k, const std::vector<uint64_t> &hits, const Ranges &unknown) {
        if (hits.size() > max_hits || unknown.size() > max_ranges) return;
        rows_[k] = {hits, unknown, true, 0};
        dirty_ = true;
    }

    bool dirty() const {
        if (dirty_) return true;
        for (auto &r : rows_)
            if (!r.second.used) return true;
        return false;
    }

    void adopt(const std::vector<uint8_t> &blob) {
        rows_.clear();
        dirty_ = false;
        if (blob.size() < 24) return;
        uint64_t head, count, sum;
        std::memcpy(&head, &blob[0], 8);
        std::memcpy(&count, &blob[8], 8);
        std::memcpy(&sum, &blob[16], 8);
        if (head != magic || sum != fnv_mix(1469598103934665603ull, blob.data() + 24, blob.size() - 24)) return;
        std::map<Key, Row> rows;
        size_t p = 24;
        for (uint64_t r = 0; r < count; r++) {
            Key k;
            uint32_t field, nu;
            if (blob.size() - p < sizeof(Key) + 8) return;
            std::memcpy(&k, &blob[p], sizeof(Key));
            std::memcpy(&field, &blob[p + sizeof(Key)], 4);
            std::memcpy(&nu, &blob[p + sizeof(Key) + 4], 4);
            p += sizeof(Key) + 8;
            uint32_t age = field >> 24, n = field & 0xffffff;
            if (n > max_hits || nu > max_ranges || age >= max_age || (size_t(nu) * 16 + size_t(n) * 8) > blob.size() - p) return;
            Row row;
            row.age = age;
            row.unknown.resize(nu);
            for (auto &u : row.unknown) {
                std::memcpy(&u.first, &blob[p], 8);
                std::memcpy(&u.second, &blob[p + 8], 8);
                p += 16;
            }
            row.hits.resize(n);
            if (n) std::memcpy(row.hits.data(), &blob[p], size_t(n) * 8);
            p += size_t(n) * 8;
            rows[k] = std::move(row);
        }
        if (p != blob.size()) return;
        rows_ = std::move(rows);
    }

    std::vector<uint8_t> blob() const {
        std::vector<uint8_t> out(24);
        uint64_t count = 0;
        auto put = [&](const void *p, size_t n) { out.insert(out.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n); };
        for (auto &[k, row] : rows_) {
            uint32_t age = row.used ? 0 : row.age + 1;
            if (age >= max_age) continue;
            uint32_t field = uint32_t(row.hits.size()) | (age << 24), nu = uint32_t(row.unknown.size());
            put(&k, sizeof(Key));
            put(&field, 4);
            put(&nu, 4);
            for (auto &u : row.unknown) {
                put(&u.first, 8);
                put(&u.second, 8);
            }
            if (!row.hits.empty()) put(row.hits.data(), row.hits.size() * 8);
            count++;
        }
        if (!count) return {};
        uint64_t sum = fnv_mix(1469598103934665603ull, out.data() + 24, out.size() - 24);
        std::memcpy(&out[0], &magic, 8);
        std::memcpy(&out[8], &count, 8);
        std::memcpy(&out[16], &sum, 8);
        return out;
    }

private:
    struct Row {
        std::vector<uint64_t> hits;
        Ranges unknown;
        bool used = false;
        uint32_t age = 0;
    };
    std::map<Key, Row> rows_;
    bool dirty_ = false;
};

struct ScanMemoStats {
    size_t hits = 0, misses = 0;
};
