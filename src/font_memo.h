#pragma once

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

struct FontIdentity {
    uint32_t size;
    uint32_t check;
};

class FontMemo {
public:
    template <class Probe>
    bool get(const void *font, const LOGFONTA &lf, FontIdentity &out, Probe &&probe) {
        uint64_t seen;
        {
            std::lock_guard<std::mutex> g(lock_);
            seen = generation_;
            for (auto &r : rows_) {
                if (r.font == font && std::memcmp(&r.lf, &lf, sizeof(LOGFONTA)) == 0) {
                    out = r.id;
                    return true;
                }
            }
        }
        FontIdentity id{};
        if (!probe(id)) return false;
        std::lock_guard<std::mutex> g(lock_);
        if (generation_ == seen) rows_.push_back({font, lf, id});
        out = id;
        return true;
    }

    void clear() {
        std::lock_guard<std::mutex> g(lock_);
        generation_++;
        rows_.clear();
    }

    void forget(const void *font) {
        std::lock_guard<std::mutex> g(lock_);
        generation_++;
        for (size_t i = 0; i < rows_.size();) {
            if (rows_[i].font == font) {
                rows_[i] = rows_.back();
                rows_.pop_back();
            } else {
                i++;
            }
        }
    }

private:
    struct Row {
        const void *font;
        LOGFONTA lf;
        FontIdentity id;
    };
    std::mutex lock_;
    std::vector<Row> rows_;
    uint64_t generation_ = 0;
};
