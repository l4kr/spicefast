#pragma once

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

template <size_t KeySize, size_t MetricsSize>
class GlyphStore {
public:
    using HashFn = uint64_t (*)(const void *key);

    static constexpr size_t head = KeySize + 4 + 4 + MetricsSize + 4;
    static constexpr size_t unknown = SIZE_MAX;

    explicit GlyphStore(HashFn hash) : hash_(hash) {}

    static uint32_t result(const uint8_t *rec) { return read32(rec + KeySize); }
    static uint32_t touched(const uint8_t *rec) { return read32(rec + KeySize + 4); }
    static const uint8_t *metrics(const uint8_t *rec) { return rec + KeySize + 8; }
    static uint32_t size(const uint8_t *rec) { return read32(rec + KeySize + 8 + MetricsSize); }
    static const uint8_t *data(const uint8_t *rec) { return rec + head; }

    void adopt(std::vector<uint8_t> blob, bool known = true) {
        blob_ = std::move(blob);
        owned_.clear();
        unsaved_.clear();
        count_ = 0;
        size_t records = 0;
        size_t p = 0;
        while (p + head <= blob_.size()) {
            uint32_t n = size(&blob_[p]);
            if (n > blob_.size() - p - head) break;
            records++;
            p += head + n;
        }
        saved_ = known ? p : unknown;
        slots_.assign(capacity_for(records), Slot{});
        p = 0;
        for (size_t i = 0; i < records; i++) {
            const uint8_t *rec = &blob_[p];
            place(hash_(rec), rec);
            p += head + size(rec);
        }
    }

    const uint8_t *find(uint64_t h, const void *key) const {
        if (slots_.empty()) return nullptr;
        size_t mask = slots_.size() - 1;
        for (size_t i = size_t(h) & mask;; i = (i + 1) & mask) {
            const Slot &s = slots_[i];
            if (!s.rec) return nullptr;
            if (s.h == h && std::memcmp(s.rec, key, KeySize) == 0) return s.rec;
        }
    }

    const uint8_t *add(const void *key, uint32_t result, uint32_t touched, const void *metrics, const void *data, uint32_t n) {
        std::vector<uint8_t> rec(head + n);
        std::memcpy(rec.data(), key, KeySize);
        write32(&rec[KeySize], result);
        write32(&rec[KeySize + 4], touched);
        std::memcpy(&rec[KeySize + 8], metrics, MetricsSize);
        write32(&rec[KeySize + 8 + MetricsSize], n);
        if (n) std::memcpy(&rec[head], data, n);
        owned_.push_back(std::move(rec));
        const uint8_t *p = owned_.back().data();
        if ((count_ + 1) * 2 > slots_.size()) grow();
        place(hash_(p), p);
        unsaved_.push_back(p);
        return p;
    }

    std::vector<uint8_t> take_unsaved() {
        std::vector<uint8_t> out;
        for (const uint8_t *rec : unsaved_) out.insert(out.end(), rec, rec + head + size(rec));
        unsaved_.clear();
        return out;
    }

    size_t count() const { return count_; }
    size_t saved() const { return saved_; }
    void mark_saved(size_t bytes) { saved_ = bytes; }

private:
    struct Slot {
        uint64_t h = 0;
        const uint8_t *rec = nullptr;
    };

    static uint32_t read32(const uint8_t *p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }

    static void write32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }

    static size_t capacity_for(size_t n) {
        size_t cap = 16;
        while (cap < n * 2) cap *= 2;
        return cap;
    }

    void place(uint64_t h, const uint8_t *rec) {
        size_t mask = slots_.size() - 1;
        for (size_t i = size_t(h) & mask;; i = (i + 1) & mask) {
            Slot &s = slots_[i];
            if (!s.rec) {
                s = {h, rec};
                count_++;
                return;
            }
            if (s.h == h && std::memcmp(s.rec, rec, KeySize) == 0) {
                s.rec = rec;
                return;
            }
        }
    }

    void grow() {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(capacity_for(count_ + 1), Slot{});
        count_ = 0;
        for (const Slot &s : old)
            if (s.rec) place(s.h, s.rec);
    }

    HashFn hash_;
    std::vector<uint8_t> blob_;
    std::deque<std::vector<uint8_t>> owned_;
    std::vector<const uint8_t *> unsaved_;
    std::vector<Slot> slots_;
    size_t count_ = 0;
    size_t saved_ = 0;
};

inline size_t append_records(const wchar_t *path, size_t keep, const std::vector<uint8_t> &data) {
    if (keep == SIZE_MAX) return SIZE_MAX;
    if (data.empty()) return keep;
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return SIZE_MAX;
    LARGE_INTEGER size{}, at{};
    bool ok = GetFileSizeEx(f, &size) != 0;
    if (ok) {
        at.QuadPart = uint64_t(size.QuadPart) >= keep ? LONGLONG(keep) : 0;
        ok = SetFilePointerEx(f, at, nullptr, FILE_BEGIN) && (at.QuadPart == size.QuadPart || SetEndOfFile(f));
    }
    DWORD put = 0;
    ok = ok && WriteFile(f, data.data(), DWORD(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(f);
    return ok ? size_t(at.QuadPart) + data.size() : SIZE_MAX;
}
