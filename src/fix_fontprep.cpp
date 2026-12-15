#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fixes.h"
#include "font_prep.h"
#include "scan.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using AddFontFn = HANDLE(WINAPI *)(PVOID, DWORD, PVOID, DWORD *);

AddFontFn real_add;
FontPrep prep;
std::vector<FontSeen> expected;
std::wstring root;
std::mutex prep_lock;
bool prep_started = false;
volatile LONG claimed = 0, by_game = 0, done = 0;
std::atomic<double> ready_at{0.0};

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
    std::vector<std::vector<uint8_t>> files(expected.size());
    std::vector<uint8_t> ok(expected.size(), 0);
    std::atomic<size_t> next{0};
    auto read_work = [&] {
        for (size_t i; !done && (i = next.fetch_add(1)) < expected.size();) {
            auto &want = expected[i];
            std::vector<uint8_t> bytes;
            if (read_file(root + L"\\" + want.path, bytes, want.size) && bytes.size() == want.size &&
                (want.hash == 0 || font_hash(bytes.data(), bytes.size()) == want.hash)) {
                files[i] = std::move(bytes);
                ok[i] = 1;
            }
        }
    };
    unsigned workers = expected.size() > 1 ? 2 : 1;
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < workers; t++) {
        try {
            pool.emplace_back(read_work);
        } catch (...) {
            break;
        }
    }
    read_work();
    for (auto &t : pool)
        if (t.joinable()) t.join();
    for (size_t i = 0; i < expected.size() && !done; i++) {
        HANDLE h = nullptr;
        DWORD count = 0;
        if (ok[i]) h = ::AddFontMemResourceEx(files[i].data(), DWORD(files[i].size()), nullptr, &count);
        if (h) glyph_fonts_changed();
        if (!prep.provide(i, std::move(files[i]), h, count) && h) {
            RemoveFontMemResourceEx(h);
            glyph_fonts_changed();
        }
    }
    ready_at.store(fb_uptime(), std::memory_order_release);
    return 0;
}

void start_prep_early(const std::wstring &dir) {
    if (dir.empty()) return;
    std::lock_guard<std::mutex> g(prep_lock);
    if (prep_started) return;
    auto list = load_fonts(read_text(list_path()));
    if (list.empty()) return;
    root = dir;
    expected = std::move(list);
    prep.expect(expected);
    prep_started = true;
    HANDLE t = CreateThread(nullptr, 0, prepare, nullptr, 0, nullptr);
    if (t)
        CloseHandle(t);
    else
        prep.unclaimed();
}

HANDLE WINAPI add_font(PVOID data, DWORD size, PVOID reserved, DWORD *count) {
    if (data && size && !done) {
        uint32_t n = 0;
        uint64_t known = 0;
        if (void *h = reserved ? nullptr : prep.claim(data, size, &n, 3000, &known)) {
            prep.seen(data, size, known);
            InterlockedIncrement(&claimed);
            if (count) *count = n;
            return h;
        }
        prep.seen(data, size);
        InterlockedIncrement(&by_game);
    }
    return real_add(data, size, reserved, count);
}

std::wstring where_is(const FontSeen &call) {
    for (auto &f : expected)
        if (f.size == call.size && f.hash == call.hash) return f.path;
    std::wstring found;
    const wchar_t *dirs[] = {L"data\\font\\", L"data\\graphics\\font\\", L"data\\others\\", L"data\\product\\font\\"};
    for (const wchar_t *sub : dirs) {
        if (!found.empty()) break;
        WIN32_FIND_DATAW fd;
        HANDLE find = FindFirstFileW((root + L"\\" + sub + L"*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if ((uint64_t(fd.nFileSizeHigh) << 32 | fd.nFileSizeLow) != call.size) continue;
            std::wstring rel = std::wstring(sub) + fd.cFileName;
            std::vector<uint8_t> bytes;
            if (read_file(root + L"\\" + rel, bytes, call.size) && font_hash(bytes.data(), bytes.size()) == call.hash) found = rel;
        } while (found.empty() && FindNextFileW(find, &fd));
        FindClose(find);
    }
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

std::vector<FontSeen> discover_fonts(const Module &game, void **slot) {
    std::vector<FontSeen> out;
    auto target = reinterpret_cast<const uint8_t *>(slot);
    const uint8_t *fn = nullptr;
    size_t fn_len = 0;
    for (size_t i = 0; i + 6 <= game.text_size; i++) {
        if (game.text[i] == 0xFF && game.text[i + 1] == 0x15 && rel32_target(game.text + i, 2, 6) == target) {
            if (function_of(game.text + i, fn, fn_len)) break;
        }
    }
    if (!fn || fn_len < 32) return out;
    uint32_t table_rva = 0, lea_rva = 0;
    size_t count = 0;
    for (size_t i = 0; i + 8 <= fn_len; i++) {
        if (fn[i] == 0x48 && fn[i + 1] == 0x8B && fn[i + 2] == 0x8C && fn[i + 3] == 0x2B) {
            std::memcpy(&table_rva, fn + i + 4, 4);
        }
        if (fn[i] == 0x4C && fn[i + 1] == 0x8D && (fn[i + 2] & 0xC7) == 0x05) {
            auto at = rel32_target(fn + i, 3, 7);
            if (in_rdata(game, at, 8)) lea_rva = uint32_t(at - game.base);
        }
        if (fn[i] == 0x48 && fn[i + 1] == 0x83 && (fn[i + 2] == 0xFB || fn[i + 2] == 0xFE) && fn[i + 3] >= 8 && (fn[i + 3] % 8) == 0) {
            count = fn[i + 3] / 8;
        }
    }
    if (!table_rva) table_rva = lea_rva;
    if (!table_rva || !count || count > 64) return out;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(game.base + reinterpret_cast<const IMAGE_DOS_HEADER *>(game.base)->e_lfanew);
    if (uint64_t(table_rva) + count * sizeof(void *) > nt->OptionalHeader.SizeOfImage) return out;
    auto table = reinterpret_cast<const char *const *>(game.base + table_rva);
    for (size_t i = 0; i < count; i++) {
        const char *p = table[i];
        if (!p || !in_rdata(game, reinterpret_cast<const uint8_t *>(p), 12)) return {};
        if (std::strncmp(p, "/data/font/", 11) != 0 && std::strncmp(p, "/data/product/font/", 19) != 0) return {};
        std::string rel_utf8(p + 1);
        for (char &c : rel_utf8)
            if (c == '/') c = '\\';
        int wn = MultiByteToWideChar(CP_UTF8, 0, rel_utf8.c_str(), int(rel_utf8.size()), nullptr, 0);
        if (wn <= 0) continue;
        std::wstring rel(size_t(wn), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, rel_utf8.c_str(), int(rel_utf8.size()), rel.data(), wn);
        WIN32_FILE_ATTRIBUTE_DATA st{};
        if (!GetFileAttributesExW((root + L"\\" + rel).c_str(), GetFileExInfoStandard, &st)) continue;
        uint64_t fsz = (uint64_t(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
        if (fsz > 0 && fsz < (128ull << 20)) out.push_back({fsz, 0, std::move(rel)});
    }
    return out;
}

bool apply(const Module &game) {
    const char *what = "font registration ahead of the game";
    void **slot = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    std::wstring dir = game_root();
    if (!slot || dir.empty()) return hook(what, nullptr, nullptr, nullptr);
    if (g_dry_run) return patch_iat(slot, nullptr, nullptr);
    if (!patch_iat(slot, reinterpret_cast<void *>(add_font), reinterpret_cast<void **>(&real_add))) return false;
    bool need_caching_msg = false;
    {
        std::lock_guard<std::mutex> g(prep_lock);
        if (!prep_started) {
            root = dir;
            expected = load_fonts(read_text(list_path()));
            if (expected.empty()) expected = discover_fonts(game, slot);
            prep.expect(expected);
            prep_started = true;
            if (expected.empty()) {
                need_caching_msg = true;
            } else {
                HANDLE t = CreateThread(nullptr, 0, prepare, nullptr, 0, nullptr);
                if (t)
                    CloseHandle(t);
                else
                    prep.unclaimed();
            }
        }
    }
    if (need_caching_msg) splash_caching("the game's fonts");
    return true;
}

}

void font_prep_early(const std::wstring &dir) { start_prep_early(dir); }

size_t fontprep_discovered(const Module &game, const std::wstring &game_dir) {
    void **slot = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    root = game_dir;
    return slot && !root.empty() ? discover_fonts(game, slot).size() : 0;
}

void fonts_finished() {
    if (!real_add || InterlockedExchange(&done, 1)) return;
    auto left = prep.unclaimed();
    for (void *h : left) RemoveFontMemResourceEx(h);
    if (!left.empty()) glyph_fonts_changed();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "fonts: %ld registered ahead of the game (ready at %.2fs), %ld by the game, %zu unused released", claimed, ready_at.load(std::memory_order_acquire), by_game, left.size());
    if (!boot_was_incomplete()) std::thread(remember, prep.calls()).detach();
}

Fix fix_fontprep() { return {"register the game's fonts ahead of time", apply}; }
