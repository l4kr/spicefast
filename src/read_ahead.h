#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct ReadAheadEntry {
    std::wstring rel_path;
    uint64_t bytes = 0;
};

std::wstring relative_game_path(const std::wstring &root, const std::wstring &full_path);
std::vector<ReadAheadEntry> parse_read_ahead(const std::string &text, const std::wstring &root, uint64_t min_bytes, uint64_t max_bytes = 1536ull << 20);
std::string format_read_ahead(const std::vector<ReadAheadEntry> &entries);

class ReadLog {
public:
    ReadLog(std::wstring root, uint64_t min_bytes, uint64_t budget);
    void on_open(void *handle, const std::wstring &full_path);
    void on_read(void *handle, uint64_t bytes);
    void on_close(void *handle);
    void finish();
    std::vector<ReadAheadEntry> entries() const;

private:
    struct OpenFile {
        std::wstring rel;
        std::wstring key;
    };

    std::wstring root_;
    uint64_t min_bytes_;
    uint64_t budget_;
    mutable std::mutex lock_;
    bool finished_ = false;
    std::unordered_map<void *, OpenFile> handles_;
    std::unordered_map<std::wstring, size_t> index_;
    std::vector<ReadAheadEntry> order_;
};
