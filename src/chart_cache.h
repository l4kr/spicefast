#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct ChartStat {
    int32_t rc;
    uint32_t size;
    uint64_t mtime;
};

uint64_t chart_key(uint64_t build, const uint8_t *song, size_t song_len, const ChartStat *stats, size_t n);

class ChartCache {
public:
    explicit ChartCache(size_t entry_size, size_t cap = 20000);
    size_t load(const std::string &file, uint64_t build);
    const uint8_t *find(uint64_t key);
    void put(uint64_t key, const uint8_t *data);
    bool dirty() const;
    size_t size() const;
    std::string save(uint64_t build) const;

private:
    size_t entry_, cap_;
    size_t loaded_ = 0;
    bool added_ = false;
    std::map<uint64_t, std::vector<uint8_t>> entries_;
    std::set<uint64_t> used_;
};

std::vector<int> sound_ids(const std::vector<std::wstring> &names);

class ChangeIndex {
public:
    bool load(const std::wstring &dir);
    uint64_t change(const std::wstring &name);
    std::vector<std::wstring> names();

private:
    std::wstring dir_;
    std::unordered_map<std::wstring, std::unique_ptr<std::unordered_set<std::wstring>>> folders_;
    std::unordered_set<std::wstring> *list(const std::wstring &sub);
};
