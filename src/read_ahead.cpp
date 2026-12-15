#include "read_ahead.h"

#include <windows.h>

#include <cstdio>
#include <cwctype>
#include <unordered_set>

#include "boot_files.h"

static std::wstring fold(const std::wstring &s) {
    std::wstring out = s;
    for (auto &c : out) c = towupper(c);
    for (auto &c : out)
        if (c == L'/') c = L'\\';
    return out;
}

std::wstring relative_game_path(const std::wstring &root, const std::wstring &full_path) {
    if (!is_game_file(root, full_path)) return {};
    size_t skip = root.size();
    while (skip < full_path.size() && (full_path[skip] == L'\\' || full_path[skip] == L'/')) skip++;
    std::wstring rel = full_path.substr(skip);
    for (auto &c : rel)
        if (c == L'/') c = L'\\';
    return rel;
}

static std::string to_utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

static std::wstring from_utf8(const char *s, size_t len) {
    if (!len) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, int(len), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, int(len), out.data(), n);
    return out;
}

std::vector<ReadAheadEntry> parse_read_ahead(const std::string &text, const std::wstring &root, uint64_t min_bytes, uint64_t max_bytes) {
    std::vector<ReadAheadEntry> out;
    std::unordered_set<std::wstring> seen;
    uint64_t total = 0;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        size_t len = end - at;
        if (len && text[at + len - 1] == '\r') len--;
        if (len) {
            std::string line(text.data() + at, len);
            size_t sp = line.find(' ');
            if (sp != std::string::npos && sp > 0 && sp + 1 < line.size()) {
                uint64_t bytes = 0;
                bool ok_num = true;
                for (size_t i = 0; i < sp; i++) {
                    char ch = line[i];
                    if (ch < '0' || ch > '9') {
                        ok_num = false;
                        break;
                    }
                    uint64_t digit = uint64_t(ch - '0');
                    if (bytes > (UINT64_MAX - digit) / 10) {
                        ok_num = false;
                        break;
                    }
                    bytes = bytes * 10 + digit;
                }
                if (ok_num && bytes >= min_bytes && bytes <= max_bytes && bytes <= max_bytes - total) {
                    size_t pstart = sp + 1;
                    while (pstart < line.size() && line[pstart] == ' ') pstart++;
                    if (pstart < line.size()) {
                        std::wstring rel = from_utf8(line.data() + pstart, line.size() - pstart);
                        if (!rel.empty()) {
                            std::wstring full = root + L"\\" + rel;
                            if (is_game_file(root, full) && seen.insert(fold(rel)).second) {
                                total += bytes;
                                out.push_back({std::move(rel), bytes});
                            }
                        }
                    }
                }
            }
        }
        at = end + 1;
    }
    return out;
}

std::string format_read_ahead(const std::vector<ReadAheadEntry> &entries) {
    std::string out;
    for (const auto &e : entries) {
        char head[32];
        std::snprintf(head, sizeof(head), "%llu ", (unsigned long long)e.bytes);
        out += head;
        out += to_utf8(e.rel_path);
        out += "\r\n";
    }
    return out;
}

ReadLog::ReadLog(std::wstring root, uint64_t min_bytes, uint64_t budget) : root_(std::move(root)), min_bytes_(min_bytes), budget_(budget) {}

void ReadLog::on_open(void *handle, const std::wstring &full_path) {
    std::wstring rel = relative_game_path(root_, full_path);
    std::wstring key = rel.empty() ? std::wstring() : fold(rel);
    std::lock_guard<std::mutex> g(lock_);
    if (finished_) return;
    if (rel.empty()) {
        handles_.erase(handle);
        return;
    }
    handles_[handle] = {std::move(rel), std::move(key)};
}

void ReadLog::on_read(void *handle, uint64_t bytes) {
    if (!bytes) return;
    std::lock_guard<std::mutex> g(lock_);
    if (finished_) return;
    auto it = handles_.find(handle);
    if (it == handles_.end()) return;
    auto ix = index_.find(it->second.key);
    if (ix == index_.end()) {
        index_[it->second.key] = order_.size();
        order_.push_back({it->second.rel, bytes});
    } else {
        order_[ix->second].bytes += bytes;
    }
}

void ReadLog::on_close(void *handle) {
    std::lock_guard<std::mutex> g(lock_);
    handles_.erase(handle);
}

void ReadLog::finish() {
    std::lock_guard<std::mutex> g(lock_);
    finished_ = true;
    handles_.clear();
}

std::vector<ReadAheadEntry> ReadLog::entries() const {
    std::lock_guard<std::mutex> g(lock_);
    std::vector<ReadAheadEntry> out;
    uint64_t total = 0;
    for (const auto &e : order_) {
        if (e.bytes < min_bytes_) continue;
        if (e.bytes > budget_ || e.bytes > budget_ - total) continue;
        total += e.bytes;
        out.push_back(e);
    }
    return out;
}
