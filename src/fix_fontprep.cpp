#include <windows.h>

#include <string>
#include <thread>
#include <vector>

#include "fixes.h"
#include "font_prep.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using AddFontFn = HANDLE(WINAPI *)(PVOID, DWORD, PVOID, DWORD *);

AddFontFn real_add;
FontPrep prep;
std::vector<FontSeen> expected;
std::wstring root;
volatile LONG claimed = 0, by_game = 0, done = 0;
double ready_at = 0;

std::wstring list_path() { return cache_dir() + L"fonts.txt"; }

bool read_file(const std::wstring &path, std::vector<uint8_t> &out, uint64_t limit) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && uint64_t(size.QuadPart) <= limit;
    if (ok) {
        out.resize(size_t(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(f);
    return ok;
}

std::string read_text(const std::wstring &path) {
    std::vector<uint8_t> bytes;
    return read_file(path, bytes, 1 << 20) ? std::string(bytes.begin(), bytes.end()) : std::string();
}

void write_text(const std::wstring &target, const std::string &text) {
    std::wstring tmp = target + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = WriteFile(f, text.data(), DWORD(text.size()), &put, nullptr) && put == text.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}

DWORD WINAPI prepare(void *) {
    for (size_t i = 0; i < expected.size(); i++) {
        std::vector<uint8_t> bytes;
        HANDLE h = nullptr;
        DWORD count = 0;
        auto &want = expected[i];
        if (read_file(root + L"\\" + want.path, bytes, want.size) && bytes.size() == want.size && font_hash(bytes.data(), bytes.size()) == want.hash)
            h = real_add(bytes.data(), DWORD(bytes.size()), nullptr, &count);
        if (!prep.provide(i, std::move(bytes), h, count) && h) RemoveFontMemResourceEx(h);
    }
    ready_at = fb_uptime();
    return 0;
}

HANDLE WINAPI add_font(PVOID data, DWORD size, PVOID reserved, DWORD *count) {
    if (data && size && !done) {
        prep.seen(data, size);
        uint32_t n = 0;
        if (void *h = reserved ? nullptr : prep.claim(data, size, &n, 3000)) {
            InterlockedIncrement(&claimed);
            if (count) *count = n;
            return h;
        }
        InterlockedIncrement(&by_game);
    }
    return real_add(data, size, reserved, count);
}

std::wstring where_is(const FontSeen &call) {
    for (auto &f : expected)
        if (f.size == call.size && f.hash == call.hash) return f.path;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((root + L"\\data\\font\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if ((uint64_t(fd.nFileSizeHigh) << 32 | fd.nFileSizeLow) != call.size) continue;
        std::wstring rel = std::wstring(L"data\\font\\") + fd.cFileName;
        std::vector<uint8_t> bytes;
        if (read_file(root + L"\\" + rel, bytes, call.size) && font_hash(bytes.data(), bytes.size()) == call.hash) found = rel;
    } while (found.empty() && FindNextFileW(find, &fd));
    FindClose(find);
    return found;
}

void remember(std::vector<FontSeen> calls) {
    std::vector<FontSeen> list;
    for (auto &c : calls) {
        c.path = where_is(c);
        if (!c.path.empty()) list.push_back(c);
    }
    std::string text = save_fonts(list);
    if (text != save_fonts(expected)) write_text(list_path(), text);
}

std::wstring game_root() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut);
}

bool apply(const Module &game) {
    const char *what = "font registration ahead of the game";
    void **slot = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    root = game_root();
    if (!slot || root.empty()) return hook(what, nullptr, nullptr, nullptr);
    if (g_dry_run) return patch_iat(slot, nullptr, nullptr);
    expected = load_fonts(read_text(list_path()));
    prep.expect(expected);
    if (!patch_iat(slot, reinterpret_cast<void *>(add_font), reinterpret_cast<void **>(&real_add))) return false;
    if (expected.empty()) splash_caching("the game's fonts");
    if (!expected.empty()) {
        HANDLE t = CreateThread(nullptr, 0, prepare, nullptr, 0, nullptr);
        if (t)
            CloseHandle(t);
        else
            prep.unclaimed();
    }
    return true;
}

}

void fonts_finished() {
    if (!real_add || InterlockedExchange(&done, 1)) return;
    auto left = prep.unclaimed();
    for (void *h : left) RemoveFontMemResourceEx(h);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "fonts: %ld registered ahead of the game (ready at %.2fs), %ld by the game, %zu unused released", claimed, ready_at, by_game, left.size());
    std::thread(remember, prep.calls()).detach();
}

Fix fix_fontprep() { return {"register the game's fonts ahead of time", apply}; }
