#include "font_prep.h"

#include <windows.h>

#include <chrono>
#include <cstring>
#include <sstream>

uint64_t font_hash(const void *data, size_t size) {
    auto p = static_cast<const uint8_t *>(data);
    uint64_t h = 0xcbf29ce484222325ull ^ size;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < size; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 31);
}

std::string save_fonts(const std::vector<FontSeen> &list) {
    std::string out;
    for (auto &f : list) {
        int n = WideCharToMultiByte(CP_UTF8, 0, f.path.c_str(), int(f.path.size()), nullptr, 0, nullptr, nullptr);
        std::string path(size_t(n > 0 ? n : 0), '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, f.path.c_str(), int(f.path.size()), path.data(), n, nullptr, nullptr);
        char head[64];
        std::snprintf(head, sizeof(head), "%llu %016llx ", (unsigned long long)f.size, (unsigned long long)f.hash);
        out += head + path + "\n";
    }
    return out;
}

std::vector<FontSeen> load_fonts(const std::string &text) {
    std::vector<FontSeen> list;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        unsigned long long size = 0, hash = 0;
        int used = 0;
        if (std::sscanf(line.c_str(), "%llu %16llx %n", &size, &hash, &used) != 2 || used <= 0 || size_t(used) >= line.size() || !size) return {};
        std::string path = line.substr(size_t(used));
        int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), int(path.size()), nullptr, 0);
        if (n <= 0) return {};
        std::wstring wide(size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), int(path.size()), wide.data(), n);
        list.push_back({size, hash, wide});
    }
    return list;
}

void FontPrep::expect(const std::vector<FontSeen> &list) {
    std::lock_guard<std::mutex> g(lock_);
    entries_.clear();
    for (auto &f : list) entries_.push_back({f});
}

bool FontPrep::provide(size_t index, std::vector<uint8_t> bytes, void *handle, uint32_t count) {
    {
        std::lock_guard<std::mutex> g(lock_);
        if (index >= entries_.size() || entries_[index].state != Pending) return false;
        auto &e = entries_[index];
        e.state = handle ? Ready : Gone;
        e.bytes = handle ? std::move(bytes) : std::vector<uint8_t>();
        e.handle = handle;
        e.count = count;
    }
    changed_.notify_all();
    return true;
}

void *FontPrep::claim(const void *data, uint32_t size, uint32_t *count, unsigned wait_ms, uint64_t *hash) {
    std::unique_lock<std::mutex> g(lock_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (size_t i = 0; i < entries_.size(); i++) {
        auto &e = entries_[i];
        if (e.font.size != size || e.state == Claimed || e.state == Gone) continue;
        if (!changed_.wait_until(g, deadline, [&] { return entries_[i].state != Pending; })) return nullptr;
        if (e.state != Ready || e.bytes.size() != size || std::memcmp(e.bytes.data(), data, size) != 0) continue;
        e.state = Claimed;
        e.bytes = {};
        if (count) *count = e.count;
        if (hash) *hash = e.font.hash;
        return e.handle;
    }
    return nullptr;
}

std::vector<void *> FontPrep::unclaimed() {
    std::lock_guard<std::mutex> g(lock_);
    std::vector<void *> out;
    for (auto &e : entries_) {
        if (e.state == Ready) out.push_back(e.handle);
        if (e.state == Ready || e.state == Pending) e.state = Gone;
        e.bytes = {};
    }
    return out;
}

void FontPrep::seen(const void *data, uint32_t size, uint64_t known) {
    uint64_t h = known ? known : font_hash(data, size);
    std::lock_guard<std::mutex> g(lock_);
    calls_.push_back({size, h, {}});
}

std::vector<FontSeen> FontPrep::calls() {
    std::lock_guard<std::mutex> g(lock_);
    return calls_;
}
