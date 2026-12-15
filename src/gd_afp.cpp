#include "gd_afp.h"

std::string afp_key(const char *path) {
    if (!path) return {};
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    std::string out(name);
    for (char &c : out)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}

void AfpStore::add(std::string key, uint64_t size) {
    std::lock_guard<std::mutex> g(lock_);
    if (key.empty() || index_.count(key)) return;
    index_[key] = entries_.size();
    entries_.push_back({std::move(key), size, Queued, nullptr});
}

int AfpStore::next() {
    std::lock_guard<std::mutex> g(lock_);
    while (cursor_ < entries_.size() && entries_[cursor_].state != Queued) cursor_++;
    if (cursor_ >= entries_.size()) return -1;
    entries_[cursor_].state = Reading;
    return int(cursor_++);
}

bool AfpStore::done(int index, void *buf) {
    bool kept;
    {
        std::lock_guard<std::mutex> g(lock_);
        Entry &e = entries_[size_t(index)];
        kept = buf && !stopped_;
        e.buf = kept ? buf : nullptr;
        e.state = kept ? Ready : Failed;
    }
    cv_.notify_all();
    return kept;
}

void *AfpStore::take(const std::string &key, uint64_t size) {
    std::unique_lock<std::mutex> g(lock_);
    auto it = index_.find(key);
    if (stopped_ || it == index_.end()) return nullptr;
    Entry &e = entries_[it->second];
    if (e.state == Queued) {
        e.state = Skipped;
        return nullptr;
    }
    cv_.wait(g, [&] { return e.state != Reading || stopped_; });
    if (stopped_ || e.state != Ready || e.size != size) return nullptr;
    e.state = Taken;
    handed_.insert(e.buf);
    return e.buf;
}

bool AfpStore::handed(void *buf) {
    std::lock_guard<std::mutex> g(lock_);
    return handed_.count(buf) != 0;
}

bool AfpStore::consume(void *buf) {
    std::lock_guard<std::mutex> g(lock_);
    return handed_.erase(buf) != 0;
}

std::vector<void *> AfpStore::leftovers() {
    std::lock_guard<std::mutex> g(lock_);
    std::vector<void *> out;
    for (auto &e : entries_)
        if (e.state == Ready) {
            out.push_back(e.buf);
            e.state = Taken;
        }
    return out;
}

void AfpStore::stop() {
    {
        std::lock_guard<std::mutex> g(lock_);
        stopped_ = true;
        for (auto &e : entries_)
            if (e.state == Queued) e.state = Skipped;
    }
    cv_.notify_all();
}
