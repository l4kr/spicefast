#include <windows.h>

#include <intrin.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

#include "chart_cache.h"
#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

using ChartsFn = bool (*)(void *ctx, const uint8_t *song, uint8_t *stats, bool flag);
using LstatFn = bool(__cdecl *)(const char *path, void *stat);

struct AvsStat {
    uint64_t atime, mtime, ctime;
    uint32_t unk, filesize;
    uint8_t padding[64];
};

ChartsFn original;
LstatFn lstat;
std::unique_ptr<ChartCache> cache;
uint64_t build;
size_t id_offset, stats_size;
bool verify;
volatile LONG done;
size_t hits, misses, differ;
LONGLONG key_ticks, miss_ticks;
ChangeIndex index;
bool index_ready, index_ok;
size_t unkeyed;

std::wstring cache_path() { return cache_dir() + L"chart-stats.bin"; }

LONGLONG ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double ms(LONGLONG t) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return t * 1000.0 / f.QuadPart;
}

bool file_stats(int id, ChangeIndex &idx, ChartStat st[7]) {
    char path[3][64];
    std::snprintf(path[0], sizeof(path[0]), "/data/sound/%05d-p0.ifs", id);
    std::snprintf(path[1], sizeof(path[1]), "/data/sound/%05d.ifs", id);
    std::snprintf(path[2], sizeof(path[2]), "/data/sound/%05d/%05d.1", id, id);
    wchar_t host[3][32];
    std::swprintf(host[0], 32, L"%05d-p0.ifs", id);
    std::swprintf(host[1], 32, L"%05d.ifs", id);
    std::swprintf(host[2], 32, L"%05d\\%05d.1", id, id);
    for (int i = 0; i < 3; i++) {
        AvsStat s{};
        bool found = lstat(path[i], &s);
        uint16_t kind;
        std::memcpy(&kind, s.padding + 4, sizeof(kind));
        st[i] = {int32_t((found ? 1u : 0u) | (uint32_t(kind) << 16)), s.filesize, s.mtime};
        uint64_t changed = idx.change(host[i]);
        if (found != (changed != 0)) return false;
        st[4 + i] = {found ? 1 : 0, 0, changed};
    }
    return true;
}

std::wstring sound_dir() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring root(exe, n);
    return root.substr(0, root.find_last_of(L"\\/") + 1) + L"data\\sound\\";
}

struct Early {
    bool ok;
    ChartStat st[7];
};
std::unordered_map<int, Early> early;
volatile LONG early_ready;
size_t early_used;
double early_ms;

DWORD WINAPI prefetch(void *) {
    LONGLONG t0 = ticks();
    ChangeIndex idx;
    std::wstring dir = sound_dir();
    if (dir.empty() || !idx.load(dir)) return 0;
    auto ids = sound_ids(idx.names());
    if (ids.empty()) return 0;
    char probe[64];
    wchar_t host[32];
    std::swprintf(host, 32, L"%05d.ifs", ids[0]);
    std::snprintf(probe, sizeof(probe), "/data/sound/%05d.ifs", ids[0]);
    if (!idx.change(host)) {
        std::swprintf(host, 32, L"%05d-p0.ifs", ids[0]);
        std::snprintf(probe, sizeof(probe), "/data/sound/%05d-p0.ifs", ids[0]);
    }
    if (!idx.change(host)) return 0;
    AvsStat s{};
    for (int tries = 0; !lstat(probe, &s); tries++) {
        if (tries >= 250) return 0;
        Sleep(20);
    }
    std::unordered_map<int, Early> found;
    found.reserve(ids.size());
    for (int id : ids) {
        if (done) return 0;
        Early e{};
        e.ok = file_stats(id, idx, e.st);
        found.emplace(id, e);
    }
    early = std::move(found);
    early_ms = ms(ticks() - t0);
    InterlockedExchange(&early_ready, 1);
    return 0;
}

bool key_for(const uint8_t *song, bool flag, uint64_t &key) {
    int32_t id;
    std::memcpy(&id, song + id_offset, sizeof(id));
    if (id < 0 || id > 99999) return false;
    ChartStat st[7]{};
    const Early *pre = nullptr;
    if (InterlockedCompareExchange(&early_ready, 1, 1)) {
        auto it = early.find(id);
        if (it != early.end()) pre = &it->second;
    }
    if (pre) {
        if (!pre->ok) return false;
        std::memcpy(st, pre->st, sizeof(st));
        early_used++;
    } else {
        if (!index_ready) {
            index_ready = true;
            std::wstring dir = sound_dir();
            index_ok = !dir.empty() && index.load(dir);
            if (!index_ok) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "chart stats: the sound folder could not be listed, reading charts as usual");
        }
        if (!index_ok || !file_stats(id, index, st)) return false;
    }
    st[3] = {flag ? 1 : 0, 0, 0};
    key = chart_key(build, song, id_offset + sizeof(id), st, 7);
    return true;
}

bool charts(void *ctx, const uint8_t *song, uint8_t *stats, bool flag) {
    if (done || !song) return original(ctx, song, stats, flag);
    LONGLONG t0 = ticks();
    uint64_t key;
    bool keyed = key_for(song, flag, key);
    key_ticks += ticks() - t0;
    if (!keyed) {
        unkeyed++;
        return original(ctx, song, stats, flag);
    }
    const uint8_t *hit = cache->find(key);
    if (hit && !verify) {
        std::memcpy(stats, hit, stats_size);
        hits++;
        return true;
    }
    if (!hit) splash_caching("chart stats");
    LONGLONG t1 = ticks();
    bool r = original(ctx, song, stats, flag);
    miss_ticks += ticks() - t1;
    if (hit) {
        if (std::memcmp(hit, stats, stats_size) != 0) differ++;
        hits++;
        return r;
    }
    misses++;
    if (r) cache->put(key, stats);
    return r;
}

std::string read_all(const std::wstring &path) {
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 30)) {
        out.resize(size_t(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr) || got != out.size()) out.clear();
    }
    CloseHandle(f);
    return out;
}

void write_all(std::string data) {
    auto target = cache_path();
    auto tmp = target + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), DWORD(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}

bool fused_math() {
    int r[4];
    __cpuid(r, 1);
    bool fma = (r[2] & (1 << 12)) != 0, avx = (r[2] & (1 << 28)) != 0, osx = (r[2] & (1 << 27)) != 0;
    return fma && avx && osx && (_xgetbv(0) & 6) == 6;
}

bool calls_into(const uint8_t *fn, size_t len, const uint8_t *target) {
    for (size_t i = 0; i + 5 <= len; i++)
        if (fn[i] == 0xE8 && rel32_target(fn + i, 1, 5) == target) return true;
    return false;
}

bool apply(const Module &game) {
    const char *what = "chart stats cache";
    static const uint8_t id_load[3] = {0x44, 0x8B, 0x89};
    const uint8_t *path_fn = nullptr, *ref = nullptr;
    size_t found = 0;
    for (auto r : find_rip_refs(game, find_cstring(game, "%05d/%05d.1"))) {
        const uint8_t *begin = nullptr;
        size_t n = 0;
        if (!function_of(r, begin, n) || r - 7 < begin || std::memcmp(r - 7, id_load, 3) != 0) continue;
        path_fn = begin;
        ref = r;
        found++;
    }
    if (found != 1 || !find_cstring(game, "%s%05d-p0.ifs") || !find_cstring(game, "%s%05d.ifs")) return redirect_call(what, nullptr, nullptr);
    uint32_t off;
    std::memcpy(&off, ref - 4, sizeof(off));
    Pattern site;
    parse_pattern("41 B8 ?? ?? 00 00 E8 ?? ?? ?? ?? 41 B1 01 4C 8D 44 24 50 49 8B D5 48 8B CD E8", site);
    auto at = find_unique(game.text, game.text_size, site);
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (!at) return redirect_call(what, nullptr, nullptr);
    auto call = at + 25;
    auto target = rel32_target(call, 1, 5);
    uint32_t size;
    std::memcpy(&size, at + 2, sizeof(size));
    if (!function_of(target, fn, len) || fn != target || !calls_into(fn, len, path_fn) || off > 0x10000 || size == 0 || size > 0x100000)
        return redirect_call(what, nullptr, nullptr);
    if (g_dry_run) return redirect_call(what, call, reinterpret_cast<const void *>(&charts));
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    lstat = reinterpret_cast<LstatFn>(avs ? GetProcAddress(avs, "XCgsqzn0000063") : nullptr);
    if (!lstat) return redirect_call(what, nullptr, nullptr);
    id_offset = off;
    stats_size = size;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(game.base + reinterpret_cast<const IMAGE_DOS_HEADER *>(game.base)->e_lfanew);
    build = (uint64_t(nt->OptionalHeader.SizeOfImage) << 32) | nt->FileHeader.TimeDateStamp;
    build ^= uint64_t(fused_math()) << 63;
    cache = std::make_unique<ChartCache>(stats_size);
    size_t loaded = cache->load(read_all(cache_path()), build);
    verify = GetFileAttributesW((cache_dir() + L"verify").c_str()) != INVALID_FILE_ATTRIBUTES;
    original = reinterpret_cast<ChartsFn>(const_cast<uint8_t *>(target));
    if (!redirect_call(what, call, reinterpret_cast<const void *>(&charts))) return false;
    HANDLE early_thread = CreateThread(nullptr, 0, prefetch, nullptr, 0, nullptr);
    if (early_thread) CloseHandle(early_thread);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: %zu songs in the cache", loaded);
    return true;
}

}

void charts_finished() {
    if (!cache || InterlockedExchange(&done, 1)) return;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: %zu songs from the cache, %zu read from the game data in %.0f ms (%zu not cacheable), %.0f ms checking files (%zu checked ahead in %.0f ms)%s",
           hits, misses + unkeyed, ms(miss_ticks), unkeyed, ms(key_ticks), early_used, early_ms, verify ? (differ ? ", verify found DIFFERENCES" : ", verify identical") : "");
    if (verify && differ) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "chart stats: %zu cached songs differ from the game data", differ);
    if (!cache->dirty()) return;
    std::thread(write_all, cache->save(build)).detach();
}

Fix fix_iidxcharts() { return {"remember each song's chart stats between boots", apply}; }
