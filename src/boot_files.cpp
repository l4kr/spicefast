#include "boot_files.h"

#include <windows.h>

#include <atomic>
#include <thread>

static std::wstring fold(const std::wstring &s) {
    std::wstring out = s;
    for (auto &c : out) c = towupper(c);
    for (auto &c : out)
        if (c == L'/') c = L'\\';
    return out;
}

bool is_game_file(const std::wstring &root, const std::wstring &path) {
    if (root.empty() || path.size() <= root.size() + 1) return false;
    std::wstring r = fold(root), p = fold(path);
    if (r.back() != L'\\') r += L'\\';
    if (p.compare(0, r.size(), r) != 0 || p.size() == r.size()) return false;
    for (wchar_t c : p)
        if (c < 0x20) return false;
    size_t at = r.size();
    while (at <= p.size()) {
        size_t end = p.find(L'\\', at);
        if (end == std::wstring::npos) end = p.size();
        std::wstring part = p.substr(at, end - at);
        if (part.empty() || part == L"." || part == L"..") return false;
        at = end + 1;
    }
    return p.find(L':', 2) == std::wstring::npos;
}

BootFiles::BootFiles(std::wstring root, size_t cap) : root_(std::move(root)), cap_(cap) {}

bool BootFiles::record(const std::wstring &full_path) {
    if (!is_game_file(root_, full_path)) return false;
    std::lock_guard<std::mutex> g(lock_);
    if (finished_ || order_.size() >= cap_) return false;
    if (!keys_.insert(fold(full_path)).second) return false;
    order_.push_back(full_path);
    return true;
}

void BootFiles::finish() {
    std::lock_guard<std::mutex> g(lock_);
    finished_ = true;
}

size_t BootFiles::size() const {
    std::lock_guard<std::mutex> g(lock_);
    return order_.size();
}

std::string BootFiles::text() const {
    std::lock_guard<std::mutex> g(lock_);
    std::string out;
    for (auto &w : order_) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) continue;
        size_t at = out.size();
        out.resize(at + n);
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[at], n, nullptr, nullptr);
        out += "\r\n";
    }
    return out;
}

std::vector<std::wstring> parse_boot_files(const std::string &text, const std::wstring &root) {
    std::vector<std::wstring> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        size_t len = end - at;
        if (len && text[at + len - 1] == '\r') len--;
        if (len) {
            int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data() + at, static_cast<int>(len), nullptr, 0);
            if (n > 0) {
                std::wstring w(n, L'\0');
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data() + at, static_cast<int>(len), w.data(), n);
                if (is_game_file(root, w)) out.push_back(std::move(w));
            }
        }
        at = end + 1;
    }
    return out;
}

size_t warm_files(const std::vector<std::wstring> &paths, unsigned threads, bool (*open)(const std::wstring &)) {
    if (paths.empty()) return 0;
    std::atomic<size_t> next{0}, ok{0};
    auto work = [&] {
        for (size_t i; (i = next.fetch_add(1)) < paths.size();)
            if (open(paths[i])) ok++;
    };
    unsigned n = threads ? threads : 1;
    if (n > paths.size()) n = static_cast<unsigned>(paths.size());
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < n; t++) {
        try {
            pool.emplace_back(work);
        } catch (...) {
            break;
        }
    }
    work();
    for (auto &t : pool) t.join();
    return ok;
}

HANDLE open_retrying(const std::function<HANDLE()> &open, const std::function<bool()> &busy, DWORD max_ms) {
    HANDLE h = open();
    if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION || !busy()) return h;
    ULONGLONG until = GetTickCount64() + max_ms;
    do {
        Sleep(1);
        h = open();
    } while (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && GetTickCount64() < until);
    return h;
}
