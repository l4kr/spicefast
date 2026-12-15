#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "avslz.h"

std::vector<std::wstring> resolve_prefetch_paths(const std::wstring &root, const std::vector<std::string> &seed, bool &any_exists,
                                                 bool (*exists)(const std::wstring &) = nullptr);

class LzPrefetch {
public:
    struct Entry {
        const uint8_t *comp = nullptr;
        uint32_t comp_len = 0, dec_len = 0, trailing = 0;
        int group = 0;
        int state = 0;
        bool taken = false;
        uint8_t *out = nullptr;
    };
    struct Stats {
        uint64_t replayed = 0, fallbacks = 0, decoded = 0, evicted = 0, waited_ms = 0;
    };

    LzPrefetch(int workers, uint64_t budget);
    ~LzPrefetch();
    void add(const uint8_t *comp, uint32_t comp_len, uint32_t dec_len, int group);
    void start();
    void stop();
    void wait_drained();
    void advance(int group);
    Stats stats();

    Entry *bind(const uint8_t *in, uint32_t in_size, uint32_t out_size);
    bool wait_ready(Entry *e);
    void release(Entry *e, bool replayed);

private:
    void work();
    void drop(Entry *e);
    int workers_;
    uint64_t budget_, outstanding_ = 0;
    std::mutex lock_;
    std::condition_variable cv_;
    std::deque<Entry> entries_;
    std::unordered_multimap<uint64_t, Entry *> index_;
    size_t next_ = 0;
    size_t active_taken_ = 0;
    bool running_ = false;
    bool stopped_ = false;
    std::vector<std::thread> threads_;
    Stats stats_;
};

class LzStream {
public:
    LzStream(LzPrefetch *pre, bool verify);
    ~LzStream();
    bool operate(CStreamData &io);
    void reset();
    uint64_t verify_failures() const { return verify_failures_; }

private:
    bool replay(CStreamData &io, bool &fell_back);
    void fall_back(uint32_t verified);
    bool normal(CStreamData &io);
    LzPrefetch *pre_;
    bool verify_;
    bool tried_ = false;
    LzPrefetch::Entry *entry_ = nullptr;
    const uint8_t *bound_buf_ = nullptr;
    uint32_t bound_len_ = 0;
    uint32_t consumed_ = 0, produced_ = 0;
    uint8_t *chunk_end_ = nullptr;
    std::vector<uint8_t> pending_;
    size_t pending_pos_ = 0;
    AvsLz z_;
    AvsLz *shadow_ = nullptr;
    std::vector<uint8_t> shadow_out_;
    uint64_t verify_failures_ = 0;
};
