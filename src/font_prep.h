#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct FontSeen {
    uint64_t size = 0;
    uint64_t hash = 0;
    std::wstring path;
};

uint64_t font_hash(const void *data, size_t size);
std::string save_fonts(const std::vector<FontSeen> &list);
std::vector<FontSeen> load_fonts(const std::string &text);

class FontPrep {
public:
    void expect(const std::vector<FontSeen> &list);
    bool provide(size_t index, std::vector<uint8_t> bytes, void *handle, uint32_t count);
    void *claim(const void *data, uint32_t size, uint32_t *count, unsigned wait_ms, uint64_t *hash = nullptr);
    std::vector<void *> unclaimed();
    void seen(const void *data, uint32_t size, uint64_t known = 0);
    std::vector<FontSeen> calls();

private:
    enum State { Pending, Ready, Claimed, Gone };
    struct Entry {
        FontSeen font;
        State state = Pending;
        std::vector<uint8_t> bytes;
        void *handle = nullptr;
        uint32_t count = 0;
    };
    std::mutex lock_;
    std::condition_variable changed_;
    std::vector<Entry> entries_;
    std::vector<FontSeen> calls_;
};
