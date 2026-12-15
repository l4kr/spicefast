#include <windows.h>

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "fixes.h"
#include "gd_afp.h"
#include "scan.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using AllocFn = void *(__cdecl *)(size_t, size_t);
using FreeFn = void(__cdecl *)(void *);
using SetFn = void *(__cdecl *)(void *, int, size_t);
using StatFn = uint64_t(__cdecl *)(const char *, void *);
using ReadFn = int(__cdecl *)(int, void *, uint32_t);
using OpenFn = int(__cdecl *)(const char *, uint16_t, int);

const char *const what = "afp archives read ahead";
AllocFn game_alloc;
FreeFn game_free;
SetFn game_set;
StatFn real_stat;
ReadFn real_read;
OpenFn real_open;
AfpStore store;
std::wstring folder;
thread_local std::string current;
thread_local void *pending = nullptr;
std::atomic<uint64_t> handed_files{0}, handed_bytes{0};
std::atomic<int> readers{0};
double read_from = 0;
std::atomic<double> read_until{0};

bool list_archives(const std::wstring &dir);

std::atomic<bool> urgent{false};

void set_priority(HANDLE f, PRIORITY_HINT hint) {
    FILE_IO_PRIORITY_HINT_INFO info{hint};
    SetFileInformationByHandle(f, FileIoPriorityHintInfo, &info, sizeof(info));
}

bool read_whole(const std::wstring &path, void *buf, uint64_t size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool low = !urgent;
    if (low) set_priority(f, IoPriorityHintLow);
    LARGE_INTEGER real{};
    bool ok = GetFileSizeEx(f, &real) && uint64_t(real.QuadPart) == size;
    uint64_t done = 0;
    while (ok && done < size) {
        if (low && urgent) {
            set_priority(f, IoPriorityHintNormal);
            low = false;
        }
        DWORD want = DWORD(size - done < (8u << 20) ? size - done : (8u << 20)), got = 0;
        ok = ReadFile(f, static_cast<uint8_t *>(buf) + done, want, &got, nullptr) && got == want;
        done += got;
    }
    CloseHandle(f);
    return ok;
}

void reader() {
    for (int i; (i = store.next()) >= 0;) {
        uint64_t size = store.size(i);
        void *buf = game_alloc(size_t(size), 16);
        const std::string &key = store.key(i);
        if (buf && !read_whole(folder + std::wstring(key.begin(), key.end()), buf, size)) {
            game_free(buf);
            buf = nullptr;
        }
        if (!store.done(i, buf) && buf) game_free(buf);
    }
    if (readers.fetch_sub(1) == 1) read_until = fb_uptime();
}

void drop_pending() {
    if (pending) store.consume(pending);
    pending = nullptr;
}

uint64_t __cdecl afp_stat(const char *path, void *st) {
    urgent = true;
    drop_pending();
    current = afp_key(path);
    return real_stat(path, st);
}

void *__cdecl afp_alloc(size_t size, size_t align) {
    if (align == 16)
        if (void *buf = store.take(current, size)) {
            handed_files++;
            handed_bytes += size;
            pending = buf;
            return buf;
        }
    return game_alloc(size, align);
}

void *__cdecl afp_set(void *dst, int value, size_t n) {
    if (value == 0 && store.handed(dst)) return dst;
    return game_set(dst, value, n);
}

int __cdecl afp_open(const char *path, uint16_t mode, int flags) {
    int fd = real_open(path, mode, flags);
    if (fd <= 0) drop_pending();
    return fd;
}

int __cdecl afp_read(int fd, void *buf, uint32_t n) {
    if (buf == pending) pending = nullptr;
    if (store.consume(buf)) return int(n);
    return real_read(fd, buf, n);
}

std::wstring game_root() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut + 1);
}

bool modded(const std::wstring &root) {
    return GetFileAttributesW((root + L"data_mods").c_str()) != INVALID_FILE_ATTRIBUTES || GetModuleHandleW(L"ifs_hook.dll");
}

volatile LONG started = 0, warming = 0;
std::vector<std::wstring> warm_list;
std::atomic<size_t> warm_next{0};
std::atomic<int> warmers{0};
std::atomic<double> warm_until{0};

void warmer() {
    std::vector<uint8_t> scratch(4u << 20);
    for (size_t i; (i = warm_next.fetch_add(1)) < warm_list.size();) {
        HANDLE f = CreateFileW(warm_list[i].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        DWORD got = 0;
        while (ReadFile(f, scratch.data(), DWORD(scratch.size()), &got, nullptr) && got) {
        }
        CloseHandle(f);
    }
    if (warmers.fetch_sub(1) == 1) warm_until = fb_uptime();
}

void start_warming() {
    if (InterlockedExchange(&warming, 1)) return;
    auto root = game_root();
    if (root.empty() || modded(root)) return;
    for (std::wstring dir : {root + L"data\\product\\afp\\", root + L"data\\product\\afp\\language\\"}) {
        WIN32_FIND_DATAW fd;
        HANDLE find = FindFirstFileW((dir + L"*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) warm_list.push_back(dir + fd.cFileName);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (warm_list.empty()) return;
    warmers = 2;
    for (int i = 0; i < 2; i++) std::thread(warmer).detach();
}

void start_reading() {
    if (InterlockedExchange(&started, 1)) return;
    auto root = game_root();
    if (root.empty() || modded(root)) return;
    folder = root + L"data\\product\\afp\\";
    if (!list_archives(folder)) return;
    read_from = fb_uptime();
    readers = 2;
    for (int i = 0; i < 2; i++) std::thread(reader).detach();
}

bool list_archives(const std::wstring &dir) {
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        uint64_t size = uint64_t(fd.nFileSizeHigh) << 32 | fd.nFileSizeLow;
        if (!size || size >= (1ull << 31)) continue;
        bool plain = true;
        for (const wchar_t *c = fd.cFileName; *c; c++) plain &= *c > 0x20 && *c < 0x7F;
        if (!plain) continue;
        std::string name;
        for (const wchar_t *c = fd.cFileName; *c; c++) name.push_back(char(*c));
        store.add(afp_key(name.c_str()), size);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return store.count() > 0;
}

const uint8_t *game_free_fn(const Module &game) {
    Pattern p;
    parse_pattern("BA 10 00 00 00 E8 ?? ?? ?? ?? 48 8B F8 44 8B C3 48 8B D0 8B CD FF 15 ?? ?? ?? ?? 8B CD FF 15 ?? ?? ?? ?? "
                  "44 89 74 24 ?? 4C 8D 4C 24 ?? 45 33 C0 8B D3 48 8B CF FF 15 ?? ?? ?? ?? 4A 89 04 26 48 8B CF E8",
                  p);
    auto hit = find_unique(game.text, game.text_size, p);
    if (!hit || rel32_target(hit + 5, 1, 5) != reinterpret_cast<const uint8_t *>(game_alloc)) return nullptr;
    auto fn = rel32_target(hit + 66, 1, 5);
    return in_text(game, fn, 1) ? fn : nullptr;
}

bool apply(const Module &game) {
    Pattern core, alloc, stat;
    parse_pattern("4C 8B C3 33 D2 48 8B C8 E8 ?? ?? ?? ?? 48 8D 4D ?? E8 ?? ?? ?? ?? BA 01 00 00 00 41 B8 A4 01 00 00 48 8B C8 "
                  "FF 15 ?? ?? ?? ?? 8B F0 85 C0 7E ?? 44 8B C3 48 8B D7 8B C8 FF 15",
                  core);
    parse_pattern("BA 10 00 00 00 48 8B CB E8", alloc);
    parse_pattern("48 8B C8 FF 15 ?? ?? ?? ?? 84 C0 0F 84", stat);
    auto c = find_unique(game.text, game.text_size, core);
    const uint8_t *fn = nullptr, *a = nullptr, *s = nullptr;
    size_t len = 0;
    if (c && function_span(c, fn, len)) {
        a = find_unique(fn, len, alloc);
        s = find_unique(fn, len, stat);
    }
    if (!c || !a || !s) return patch_bytes(what, nullptr, nullptr, 0);
    const uint8_t *set_site = c + 8, *open_site = c + 36, *read_site = c + 56, *alloc_site = a + 8, *stat_site = s + 3;
    game_alloc = reinterpret_cast<AllocFn>(const_cast<uint8_t *>(rel32_target(alloc_site, 1, 5)));
    game_set = reinterpret_cast<SetFn>(const_cast<uint8_t *>(rel32_target(set_site, 1, 5)));
    auto free_fn = game_free_fn(game);
    auto stat_slot = reinterpret_cast<void *const *>(rel32_target(stat_site, 2, 6));
    auto read_slot = reinterpret_cast<void *const *>(rel32_target(read_site, 2, 6));
    auto open_slot = reinterpret_cast<void *const *>(rel32_target(open_site, 2, 6));
    if (!free_fn || !in_text(game, reinterpret_cast<const uint8_t *>(game_alloc), 1) || !in_text(game, reinterpret_cast<const uint8_t *>(game_set), 1) ||
        !in_rdata(game, reinterpret_cast<const uint8_t *>(stat_slot), 8) || !in_rdata(game, reinterpret_cast<const uint8_t *>(read_slot), 8) ||
        !in_rdata(game, reinterpret_cast<const uint8_t *>(open_slot), 8))
        return patch_bytes(what, nullptr, nullptr, 0);
    game_free = reinterpret_cast<FreeFn>(const_cast<uint8_t *>(free_fn));
    real_stat = reinterpret_cast<StatFn>(*stat_slot);
    real_read = reinterpret_cast<ReadFn>(*read_slot);
    real_open = reinterpret_cast<OpenFn>(*open_slot);
    bool ok = redirect_call(what, alloc_site, reinterpret_cast<const void *>(&afp_alloc)) &&
              redirect_call(what, set_site, reinterpret_cast<const void *>(&afp_set)) &&
              redirect_call6(what, stat_site, reinterpret_cast<const void *>(&afp_stat)) &&
              redirect_call6(what, open_site, reinterpret_cast<const void *>(&afp_open)) &&
              redirect_call6(what, read_site, reinterpret_cast<const void *>(&afp_read));
    if (!ok || g_dry_run) return ok;
    start_warming();
    start_reading();
    return true;
}

}

void gd_afp_early() { start_warming(); }

void afp_finished() {
    store.stop();
    auto left = store.leftovers();
    for (void *buf : left) game_free(buf);
    if (!store.count()) return;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "afp archives: %llu of %zu (%llu MB) read ahead, %.2fs to %.2fs, cached by %.2fs, %zu unused", (unsigned long long)handed_files.load(),
           store.count(), (unsigned long long)(handed_bytes.load() >> 20), read_from, read_until.load(), warm_until.load(), left.size());
}

Fix fix_gdafp() { return {what, apply}; }
