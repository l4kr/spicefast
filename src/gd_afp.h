#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

std::string afp_key(const char *path);


class AfpStore {
public:
    void add(std::string key, uint64_t size);
    int next();
    bool done(int index, void *buf);
    const std::string &key(int index) const { return entries_[size_t(index)].key; }
    uint64_t size(int index) const { return entries_[size_t(index)].size; }
    void *take(const std::string &key, uint64_t size);
    bool handed(void *buf);
    bool consume(void *buf);
    std::vector<void *> leftovers();
    void stop();
    size_t count() const { return entries_.size(); }

private:
    enum State { Queued, Reading, Ready, Failed, Taken, Skipped };
    struct Entry {
        std::string key;
        uint64_t size = 0;
        State state = Queued;
        void *buf = nullptr;
    };
    std::mutex lock_;
    std::condition_variable cv_;
    std::vector<Entry> entries_;
    std::unordered_map<std::string, size_t> index_;
    std::set<void *> handed_;
    size_t cursor_ = 0;
    bool stopped_ = false;
};
