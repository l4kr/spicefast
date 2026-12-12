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
        {
            std::lock_guard<std::mutex> g(lock_);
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
        rows_.push_back({font, lf, id});
        out = id;
        return true;
    }

    void clear() {
        std::lock_guard<std::mutex> g(lock_);
        rows_.clear();
    }

private:
    struct Row {
        const void *font;
        LOGFONTA lf;
        FontIdentity id;
    };
    std::mutex lock_;
    std::vector<Row> rows_;
};
