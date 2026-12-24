#include "lzprefetch.h"

#include "memory_room.h"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <cstring>

enum : int { QUEUED, DECODING, READY, GONE };

static uint64_t key_of(const uint8_t *p) {
    uint64_t k;
    std::memcpy(&k, p, 8);
    return k;
}

std::vector<std::wstring> resolve_prefetch_paths(const std::wstring &root, const std::vector<std::string> &seed, bool &any_exists,
                                                 bool (*exists)(const std::wstring &)) {
    std::vector<std::wstring> paths;
    paths.reserve(seed.size());
    any_exists = false;
    for (auto &n : seed) {
        std::wstring w(n.begin(), n.end());
        for (auto &c : w)
            if (c == L'/') c = L'\\';
        std::wstring full = root + w;
        bool present = exists ? exists(full) : (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (present) {
            paths.push_back(std::move(full));
            any_exists = true;
        } else {
            paths.emplace_back();
        }
    }
    return paths;
}

LzPrefetch::LzPrefetch(int workers, uint64_t budget) : workers_(workers), budget_(budget) {}

LzPrefetch::~LzPrefetch() { stop(); }

void LzPrefetch::add(const uint8_t *comp, uint32_t comp_len, uint32_t dec_len, int group) {
    if (comp_len < 8 || dec_len == 0) return;
    {
        std::lock_guard<std::mutex> g(lock_);
        if (stopped_) return;
        entries_.push_back(Entry{});
        Entry &e = entries_.back();
        e.comp = comp;
        e.comp_len = comp_len;
        e.dec_len = dec_len;
        e.group = group;
        index_.emplace(key_of(comp), &e);
    }
    cv_.notify_all();
}

void LzPrefetch::start() {
    std::lock_guard<std::mutex> g(lock_);
    if (running_ || stopped_) return;
    running_ = true;
    for (int i = 0; i < workers_; i++) {
        try {
            threads_.emplace_back([this] { work(); });
        } catch (...) {
            break;
        }
    }
    if (threads_.empty()) running_ = false;
}

void LzPrefetch::stop() {
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> g(lock_);
        running_ = false;
        stopped_ = true;
        index_.clear();
        to_join.swap(threads_);
    }
    cv_.notify_all();
    for (auto &t : to_join)
        if (t.joinable()) t.join();
    std::lock_guard<std::mutex> g(lock_);
    for (auto &e : entries_) {
        if (!e.taken) {
            if (e.out) {
                free_high(e.out, e.dec_len);
                e.out = nullptr;
                outstanding_ -= e.dec_len;
            }
            e.state = GONE;
        }
    }
    cv_.notify_all();
}

void LzPrefetch::wait_drained() {
    std::unique_lock<std::mutex> lk(lock_);
    cv_.wait(lk, [&] { return active_taken_ == 0; });
}

void LzPrefetch::work() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Entry *e = nullptr;
        {
            std::unique_lock<std::mutex> lk(lock_);
            cv_.wait(lk, [&] {
                if (!running_) return true;
                if (next_ >= entries_.size()) return false;
                const Entry &n = entries_[next_];
                return n.state != QUEUED || outstanding_ == 0 || outstanding_ + n.dec_len <= budget_;
            });
            if (!running_) return;
            e = &entries_[next_++];
            if (e->state != QUEUED) continue;
            e->state = DECODING;
            outstanding_ += e->dec_len;
        }
        auto out = alloc_high(e->dec_len);
        bool ok = false;
        uint32_t trailing = 0;
        if (out) {
            auto z = static_cast<AvsLz *>(std::malloc(sizeof(AvsLz)));
            if (z) {
                avslz_init(*z);
                z->io = {out, const_cast<uint8_t *>(e->comp), e->dec_len, e->comp_len};
                ok = avslz_operate(*z) && z->io.out_size == 0;
                trailing = z->io.in_size;
                std::free(z);
            }
        }
        {
            std::lock_guard<std::mutex> g(lock_);
            if (ok && e->state == DECODING) {
                e->out = out;
                e->trailing = trailing;
                e->state = READY;
                stats_.decoded++;
            } else {
                free_high(out, e->dec_len);
                outstanding_ -= e->dec_len;
                e->state = GONE;
            }
        }
        cv_.notify_all();
    }
}

void LzPrefetch::drop(Entry *e) {
    if (e->out) {
        free_high(e->out, e->dec_len);
        e->out = nullptr;
        outstanding_ -= e->dec_len;
    }
    e->state = GONE;
}

void LzPrefetch::advance(int group) {
    {
        std::lock_guard<std::mutex> g(lock_);
        for (auto &e : entries_) {
            if (e.group >= group || e.taken) continue;
            if (e.state == QUEUED || e.state == READY) {
                drop(&e);
                stats_.evicted++;
            }
        }
    }
    cv_.notify_all();
}

LzPrefetch::Stats LzPrefetch::stats() {
    std::lock_guard<std::mutex> g(lock_);
    return stats_;
}

LzPrefetch::Entry *LzPrefetch::bind(const uint8_t *in, uint32_t in_size, uint32_t out_size) {
    if (in_size < 8) return nullptr;
    std::lock_guard<std::mutex> g(lock_);
    if (stopped_) return nullptr;
    auto range = index_.equal_range(key_of(in));
    for (auto it = range.first; it != range.second; ++it) {
        Entry *e = it->second;
        if (e->taken || e->state == GONE || e->comp_len < in_size) continue;
        if (in_size != e->comp_len && in_size != out_size) continue;
        if (std::memcmp(e->comp, in, in_size) != 0) continue;
        if (e->state == QUEUED) {
            e->state = GONE;
            continue;
        }
        e->taken = true;
        active_taken_++;
        return e;
    }
    return nullptr;
}

bool LzPrefetch::wait_ready(Entry *e) {
    std::unique_lock<std::mutex> lk(lock_);
    if (e->state == DECODING) {
        auto t0 = std::chrono::steady_clock::now();
        cv_.wait(lk, [&] { return e->state != DECODING; });
        stats_.waited_ms += uint64_t(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    return e->state == READY;
}

void LzPrefetch::release(Entry *e, bool replayed) {
    {
        std::lock_guard<std::mutex> g(lock_);
        drop(e);
        if (active_taken_ > 0) active_taken_--;
        if (replayed) stats_.replayed++;
        else stats_.fallbacks++;
    }
    cv_.notify_all();
}

LzStream::LzStream(LzPrefetch *pre, bool verify) : pre_(pre), verify_(verify) { avslz_init(z_); }

LzStream::~LzStream() { reset(); }

void LzStream::reset() {
    if (entry_) pre_->release(entry_, false);
    entry_ = nullptr;
    delete shadow_;
    shadow_ = nullptr;
    shadow_out_.clear();
    pending_.clear();
    pending_pos_ = 0;
    tried_ = false;
    bound_buf_ = nullptr;
    bound_len_ = 0;
    consumed_ = produced_ = 0;
    chunk_end_ = nullptr;
    avslz_init(z_);
}

bool LzStream::operate(CStreamData &io) {
    if (!tried_) {
        tried_ = true;
        if (pre_ && io.in_size) {
            entry_ = pre_->bind(io.in_buf, io.in_size, io.out_size);
            if (entry_) {
                bound_buf_ = io.in_buf;
                bound_len_ = io.in_size;
            }
        }
        if (entry_ && verify_) {
            shadow_ = new AvsLz;
            avslz_init(*shadow_);
            shadow_out_.assign(entry_->dec_len, 0);
            shadow_->io.out_buf = shadow_out_.data();
            shadow_->io.out_size = entry_->dec_len;
        }
    }
    if (entry_) {
        bool fell_back = false;
        bool r = replay(io, fell_back);
        if (!fell_back) return r;
    }
    return normal(io);
}

void LzStream::fall_back(uint32_t verified) {
    pending_.assign(entry_->comp, entry_->comp + verified);
    pending_pos_ = 0;
    pre_->release(entry_, false);
    entry_ = nullptr;
    delete shadow_;
    shadow_ = nullptr;
}

bool LzStream::replay(CStreamData &io, bool &fell_back) {
    LzPrefetch::Entry *e = entry_;
    if (consumed_ < e->comp_len) {
        uint32_t n = io.in_size < e->comp_len - consumed_ ? io.in_size : e->comp_len - consumed_;
        bool pre_checked = consumed_ == 0 && io.in_buf == bound_buf_ && n <= bound_len_;
        bound_buf_ = nullptr;
        bound_len_ = 0;
        if (!pre_checked && std::memcmp(io.in_buf, e->comp + consumed_, n) != 0) {
            fall_back(consumed_);
            fell_back = true;
            return false;
        }
        if (shadow_) {
            shadow_->io.in_buf = io.in_buf;
            shadow_->io.in_size = n;
            avslz_operate(*shadow_);
        }
        consumed_ += n;
        io.in_buf += n;
        io.in_size -= n;
        if (consumed_ < e->comp_len) return false;
        chunk_end_ = io.in_buf;
        if (!pre_->wait_ready(e)) {
            io.in_buf -= n;
            io.in_size += n;
            fall_back(consumed_ - n);
            fell_back = true;
            return false;
        }
    }
    uint32_t give = io.out_size < e->dec_len - produced_ ? io.out_size : e->dec_len - produced_;
    std::memcpy(io.out_buf, e->out + produced_, give);
    produced_ += give;
    io.out_buf += give;
    io.out_size -= give;
    if (produced_ < e->dec_len) {
        io.in_buf = chunk_end_ - 1;
        io.in_size = 1;
        return false;
    }
    if (shadow_ && std::memcmp(shadow_out_.data(), e->out, e->dec_len) != 0) verify_failures_++;
    io.in_buf = chunk_end_ - e->trailing;
    io.in_size = e->trailing;
    pre_->release(e, true);
    entry_ = nullptr;
    z_.state = 6;
    return true;
}

bool LzStream::normal(CStreamData &io) {
    if (pending_pos_ < pending_.size()) {
        z_.io = {io.out_buf, pending_.data() + pending_pos_, io.out_size, uint32_t(pending_.size() - pending_pos_)};
        bool end = avslz_operate(z_);
        pending_pos_ = pending_.size() - z_.io.in_size;
        io.out_buf = z_.io.out_buf;
        io.out_size = z_.io.out_size;
        if (end) return true;
        if (pending_pos_ < pending_.size()) return false;
    }
    if (z_.state == 6) return true;
    z_.io = io;
    bool end = avslz_operate(z_);
    io = z_.io;
    return end;
}
