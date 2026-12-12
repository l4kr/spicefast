#pragma once

#include <windows.h>

#include <cstddef>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

class BootFiles {
public:
    explicit BootFiles(std::wstring root, size_t cap = 50000);
    bool record(const std::wstring &full_path);
    void finish();
    size_t size() const;
    std::string text() const;

private:
    std::wstring root_;
    size_t cap_;
    bool finished_ = false;
    mutable std::mutex lock_;
    std::set<std::wstring> keys_;
    std::vector<std::wstring> order_;
};

bool is_game_file(const std::wstring &root, const std::wstring &path);
std::vector<std::wstring> parse_boot_files(const std::string &text, const std::wstring &root);
HANDLE open_retrying(const std::function<HANDLE()> &open, const std::function<bool()> &busy, DWORD max_ms);
size_t warm_files(const std::vector<std::wstring> &paths, unsigned threads, bool (*open)(const std::wstring &));
