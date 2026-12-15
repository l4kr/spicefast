#include <windows.h>

#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "chart_cache.h"
#include "fixes.h"
#include "ifs.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

using ChartsFn = bool (*)(void *ctx, const uint8_t *song, uint8_t *stats, bool flag);
using LstatFn = bool(__cdecl *)(const char *path, void *stat);
using TableFn = void *(__cdecl *)();
using SongFn = const uint8_t *(__fastcall *)(int index);
using MgrFn = void *(__cdecl *)();
using SkipFn = bool(__fastcall *)(void *mgr, int id);
using PathFn = const char *(__fastcall *)(const uint8_t *song);
using OpenChartFn = void *(__fastcall *)(void *obj, const char *path, const char *mode, bool flag);
using FdFn = int(__fastcall *)(void *obj);
using CloseChartFn = void(__fastcall *)(void *obj);
using LseekFn = int64_t(__cdecl *)(int fd, int64_t offset, int whence);
using ReadFn = int32_t(__cdecl *)(int fd, void *buf, uint32_t size);

struct MemChart {
    std::vector<uint8_t> bytes;
    size_t pos = 0;
    char path[32]{};
};

constexpr int kFakeFd = 0x7FFFFF01;
thread_local MemChart *tls_chart = nullptr;

struct AvsStat {
    uint64_t atime, mtime, ctime;
    uint32_t unk, filesize;
    uint8_t padding[64];
};

ChartsFn original;
LstatFn lstat;
TableFn get_table_fn;
SongFn get_song_fn;
MgrFn get_mgr_fn;
SkipFn is_skipped_fn;
PathFn path_orig;
OpenChartFn open_orig;
FdFn fd_orig;
CloseChartFn close_orig;
LseekFn lseek_orig;
ReadFn read_orig;
struct OwnHook {
    const uint8_t *target = nullptr;
    const void *detour = nullptr;
};
bool parallel_ready = false;
bool batch_tried = false;
Module game_mod{};
const uint8_t *chart_target = nullptr;
size_t chart_target_len = 0;
OwnHook own_hooks[4]{};
void **lseek_iat_slot = nullptr;
void **read_iat_slot = nullptr;
size_t parallel_done = 0;
double parallel_ms = 0;
std::unordered_map<uint64_t, std::vector<uint8_t>> verify_parallel;
std::unique_ptr<ChartCache> cache;
uint64_t build;
size_t id_offset, stats_size;
bool verify;
volatile LONG done;
std::mutex preload_lock;
bool preload_started = false;
HANDLE preload_ready = nullptr;
std::string preload_bytes;
std::atomic<bool> cache_loaded{false};
std::mutex cache_load_lock;
size_t hits, misses, differ;
LONGLONG key_ticks, miss_ticks;
ChangeIndex index;
bool index_ready, index_ok;
size_t unkeyed;

const char *__fastcall path_hook(const uint8_t *song) {
    if (tls_chart) return tls_chart->path;
    return path_orig(song);
}

void *__fastcall open_hook(void *obj, const char *path, const char *mode, bool flag) {
    if (tls_chart) return obj;
    return open_orig(obj, path, mode, flag);
}

int __fastcall fd_hook(void *obj) {
    if (tls_chart) return kFakeFd;
    return fd_orig(obj);
}

void __fastcall close_hook(void *obj) {
    if (tls_chart) return;
    close_orig(obj);
}

int64_t __cdecl lseek_hook(int fd, int64_t offset, int whence) {
    if (fd == kFakeFd && tls_chart) {
        int64_t base = whence == 0 ? 0 : (whence == 1 ? int64_t(tls_chart->pos) : int64_t(tls_chart->bytes.size()));
        int64_t next = base + offset;
        if (next < 0) next = 0;
        if (next > int64_t(tls_chart->bytes.size())) next = int64_t(tls_chart->bytes.size());
        tls_chart->pos = size_t(next);
        return next;
    }
    return lseek_orig(fd, offset, whence);
}

int32_t __cdecl read_hook(int fd, void *buf, uint32_t size) {
    if (fd == kFakeFd && tls_chart) {
        if (!buf || tls_chart->pos >= tls_chart->bytes.size()) return 0;
        size_t avail = tls_chart->bytes.size() - tls_chart->pos;
        size_t take = size < avail ? size : avail;
        std::memcpy(buf, tls_chart->bytes.data() + tls_chart->pos, take);
        tls_chart->pos += take;
        return int32_t(take);
    }
    return read_orig(fd, buf, size);
}

bool read_loose_file(const std::wstring &path, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64ll << 20);
    if (ok) {
        out.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(f);
    if (!ok) out.clear();
    return ok;
}

bool load_chart_file(const std::wstring &sdir, int id, std::vector<uint8_t> &out) {
    wchar_t sub[48];
    std::swprintf(sub, 48, L"%05d\\%05d.1", id, id);
    std::wstring loose = sdir + sub;
    if (GetFileAttributesW(loose.c_str()) != INVALID_FILE_ATTRIBUTES) return read_loose_file(loose, out);

    char dname[16], fname[24];
    std::snprintf(dname, sizeof(dname), "%05d", id);
    std::snprintf(fname, sizeof(fname), "%05d.1", id);

    std::swprintf(sub, 48, L"%05d-p0.ifs", id);
    std::wstring p0 = sdir + sub;
    if (GetFileAttributesW(p0.c_str()) != INVALID_FILE_ATTRIBUTES && ifs_read_entry(p0, dname, fname, out)) return true;

    std::swprintf(sub, 48, L"%05d.ifs", id);
    std::wstring main_ifs = sdir + sub;
    if (GetFileAttributesW(main_ifs.c_str()) != INVALID_FILE_ATTRIBUTES) return ifs_read_entry(main_ifs, dname, fname, out);
    return false;
}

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
std::atomic<double> early_ms{0.0};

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
        if (tries >= 1000) return 0;
        Sleep(5);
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
    early_ms.store(ms(ticks() - t0), std::memory_order_release);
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

const void *own_detour_for(const uint8_t *p) {
    for (const auto &h : own_hooks)
        if (h.target && h.target == p) return h.detour;
    return nullptr;
}

bool external_chart_hook(const Module &game, const uint8_t *target, size_t len, bool verify_ours) {
    if (GetModuleHandleW(L"2dxtra.dll") != nullptr) return true;
    auto hooked = [&](const uint8_t *fn) {
        return fn && has_external_hook(fn, game.text, game.text_size, game.rdata, game.rdata_size);
    };
    if (hooked(target)) return true;
    if (verify_ours) {
        for (const auto &h : own_hooks)
            if (h.target && !hook_targets(h.target, h.detour)) return true;
        if (lseek_iat_slot && *lseek_iat_slot != reinterpret_cast<void *>(&lseek_hook)) return true;
        if (read_iat_slot && *read_iat_slot != reinterpret_cast<void *>(&read_hook)) return true;
    }
    const uint8_t *helpers[] = {
        reinterpret_cast<const uint8_t *>(get_table_fn),
        reinterpret_cast<const uint8_t *>(get_song_fn),
        reinterpret_cast<const uint8_t *>(get_mgr_fn),
        reinterpret_cast<const uint8_t *>(is_skipped_fn),
    };
    for (const uint8_t *h : helpers)
        if (hooked(h)) return true;
    if (!target || len < 5) return false;
    for (size_t i = 0; i + 5 <= len; i++) {
        if (target[i] != 0xE8) continue;
        const uint8_t *dst = rel32_target(target + i, 1, 5);
        if (!in_text(game, dst, 16) || !is_entry(dst)) continue;
        if (verify_ours) {
            if (const void *detour = own_detour_for(dst)) {
                if (!hook_targets(dst, detour)) return true;
                continue;
            }
        }
        if (hooked(dst)) return true;
    }
    return false;
}

void run_parallel_batch(bool flag) {
    batch_tried = true;
    if (!parallel_ready) return;
    if (external_chart_hook(game_mod, chart_target, chart_target_len, true)) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: parallel scan skipped because another plugin hooked the chart loader");
        return;
    }
    std::wstring sdir = sound_dir();
    if (sdir.empty()) return;
    void *tbl = get_table_fn();
    if (!tbl) return;
    int total = 0;
    std::memcpy(&total, static_cast<const uint8_t *>(tbl) + 8, sizeof(total));
    if (total <= 0 || total > 50000) return;
    void *mgr = get_mgr_fn();

    struct Job {
        const uint8_t *song;
        int id;
        uint64_t key;
    };
    std::vector<Job> jobs;
    jobs.reserve(size_t(total));
    for (int i = 0; i < total; i++) {
        const uint8_t *s = get_song_fn(i);
        if (!s) continue;
        int32_t id = -1;
        std::memcpy(&id, s + id_offset, sizeof(id));
        if (id < 0 || id > 99999 || is_skipped_fn(mgr, id)) continue;
        uint64_t k = 0;
        if (!key_for(s, flag, k)) continue;
        if (!verify && cache->find(k)) continue;
        jobs.push_back({s, id, k});
    }
    if (jobs.size() < 16) return;
    if (external_chart_hook(game_mod, chart_target, chart_target_len, true)) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: parallel scan skipped because another plugin hooked the chart loader");
        return;
    }

    splash_caching("chart stats");
    LONGLONG t0 = ticks();
    std::vector<std::vector<uint8_t>> results(jobs.size());
    std::atomic<size_t> next_job{0};
    unsigned nw = std::thread::hardware_concurrency();
    if (nw < 2) nw = 2;
    if (nw > 8) nw = 8;
    if (nw > jobs.size()) nw = unsigned(jobs.size());

    std::vector<std::thread> workers;
    workers.reserve(nw);
    for (unsigned t = 0; t < nw; t++) {
        workers.emplace_back([&] {
            std::vector<uint8_t> wctx(0x20000, 0);
            std::vector<uint8_t> wstats(stats_size, 0);
            MemChart mem;
            for (;;) {
                size_t idx = next_job.fetch_add(1, std::memory_order_relaxed);
                if (idx >= jobs.size()) break;
                const Job &job = jobs[idx];
                mem.bytes.clear();
                if (!load_chart_file(sdir, job.id, mem.bytes)) continue;
                mem.pos = 0;
                std::snprintf(mem.path, sizeof(mem.path), "%05d/%05d.1", job.id, job.id);
                std::memset(wstats.data(), 0, stats_size);
                tls_chart = &mem;
                bool ok = original(wctx.data(), job.song, wstats.data(), flag);
                tls_chart = nullptr;
                if (ok) results[idx] = wstats;
            }
        });
    }
    for (auto &w : workers) w.join();

    size_t built = 0;
    for (size_t i = 0; i < jobs.size(); i++) {
        if (results[i].empty()) continue;
        built++;
        if (verify) {
            verify_parallel.emplace(jobs[i].key, std::move(results[i]));
        } else {
            cache->put(jobs[i].key, results[i].data());
        }
    }
    parallel_done = built;
    parallel_ms = ms(ticks() - t0);
}

std::string read_all(const std::wstring &path);

void ensure_cache_loaded() {
    if (cache_loaded.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> g(cache_load_lock);
    if (cache_loaded.load(std::memory_order_relaxed)) return;
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> pg(preload_lock);
        preload_started = true;
        ev = preload_ready;
    }
    if (ev) WaitForSingleObject(ev, INFINITE);
    std::string raw;
    if (!preload_bytes.empty()) {
        raw.swap(preload_bytes);
    } else {
        raw = read_all(cache_path());
    }
    cache = std::make_unique<ChartCache>(stats_size);
    size_t loaded = cache->load(raw, build);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: %zu songs in the cache%s", loaded, parallel_ready ? " (parallel scan ready)" : "");
    cache_loaded.store(true, std::memory_order_release);
}

bool charts(void *ctx, const uint8_t *song, uint8_t *stats, bool flag) {
    if (done || !song) return original(ctx, song, stats, flag);
    ensure_cache_loaded();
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
    if (!batch_tried && (!hit || verify)) {
        run_parallel_batch(flag);
        if (!verify) {
            hit = cache->find(key);
            if (hit) {
                std::memcpy(stats, hit, stats_size);
                hits++;
                return true;
            }
        }
    }
    if (!hit) splash_caching("chart stats");
    LONGLONG t1 = ticks();
    bool r = original(ctx, song, stats, flag);
    miss_ticks += ticks() - t1;
    if (verify) {
        auto it = verify_parallel.find(key);
        if (it != verify_parallel.end() && std::memcmp(it->second.data(), stats, stats_size) != 0) differ++;
    }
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
    verify = GetFileAttributesW((cache_dir() + L"verify").c_str()) != INVALID_FILE_ATTRIBUTES;
    original = reinterpret_cast<ChartsFn>(const_cast<uint8_t *>(target));
    game_mod = game;
    chart_target = fn;
    chart_target_len = len;
    if (!redirect_call(what, call, reinterpret_cast<const void *>(&charts))) return false;

    if (at >= game.text) {
        const uint8_t *pre_start = size_t(at - game.text) > 0x120 ? at - 0x120 : game.text;
        Pattern p_tbl, p_loop, p_open, p_close, p_io;
        parse_pattern("E8 ?? ?? ?? ?? 48 8D 5C 24 50 BF 0A 00 00 00 8B 70 08", p_tbl);
        parse_pattern("8B CB E8 ?? ?? ?? ?? 4C 8B E8 E8 ?? ?? ?? ?? 41 8B 95 ?? ?? 00 00 48 8B C8 E8 ?? ?? ?? ?? 84 C0", p_loop);
        parse_pattern("48 8B D3 48 8D 4D E0 E8 ?? ?? ?? ?? 90 48 8D 4D E0 E8 ?? ?? ?? ?? 8B F0", p_open);
        parse_pattern("48 8D 4D E0 E8 ?? ?? ?? ?? 0F B6 C3", p_close);
        parse_pattern("45 33 C0 8B CE FF 15 ?? ?? ?? ?? 41 B8 04 00 00 00 48 8D 55 88 8B CE FF 15", p_io);
        size_t pre = size_t(at - pre_start);
        auto m_tbl = find_unique(pre_start, pre, p_tbl);
        auto m_loop = find_unique(pre_start, pre, p_loop);
        auto m_open = find_unique(fn, len, p_open);
        auto m_close = find_unique(fn, len, p_close);
        auto m_io = find_unique(fn, len, p_io);
        if (m_tbl && m_loop && m_open && m_close && m_io && m_io + 29 <= fn + len) {
            auto lseek_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(m_io + 5, 2, 6)));
            auto read_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(m_io + 23, 2, 6)));
            const char *d1 = iat_slot_dll(game, lseek_slot);
            const char *d2 = iat_slot_dll(game, read_slot);
            if (d1 && d2 && _stricmp(d1, "avs2-core.dll") == 0 && _stricmp(d2, "avs2-core.dll") == 0) {
                get_table_fn = reinterpret_cast<TableFn>(const_cast<uint8_t *>(rel32_target(m_tbl, 1, 5)));
                get_song_fn = reinterpret_cast<SongFn>(const_cast<uint8_t *>(rel32_target(m_loop + 2, 1, 5)));
                get_mgr_fn = reinterpret_cast<MgrFn>(const_cast<uint8_t *>(rel32_target(m_loop + 10, 1, 5)));
                is_skipped_fn = reinterpret_cast<SkipFn>(const_cast<uint8_t *>(rel32_target(m_loop + 25, 1, 5)));
                auto t_open = rel32_target(m_open + 7, 1, 5);
                auto t_fd = rel32_target(m_open + 17, 1, 5);
                auto t_close = rel32_target(m_close + 4, 1, 5);
                if (external_chart_hook(game, fn, len, false)) {
                    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: parallel scan skipped because another plugin hooked the chart loader");
                } else {
                    own_hooks[0] = {path_fn, reinterpret_cast<const void *>(path_hook)};
                    own_hooks[1] = {t_open, reinterpret_cast<const void *>(open_hook)};
                    own_hooks[2] = {t_fd, reinterpret_cast<const void *>(fd_hook)};
                    own_hooks[3] = {t_close, reinterpret_cast<const void *>(close_hook)};
                    lseek_iat_slot = lseek_slot;
                    read_iat_slot = read_slot;
                    parallel_ready = hook("chart path", path_fn, reinterpret_cast<void *>(path_hook), reinterpret_cast<void **>(&path_orig)) &&
                                     hook("chart open", t_open, reinterpret_cast<void *>(open_hook), reinterpret_cast<void **>(&open_orig)) &&
                                     hook("chart fd", t_fd, reinterpret_cast<void *>(fd_hook), reinterpret_cast<void **>(&fd_orig)) &&
                                     hook("chart close", t_close, reinterpret_cast<void *>(close_hook), reinterpret_cast<void **>(&close_orig)) &&
                                     patch_iat(lseek_slot, reinterpret_cast<void *>(lseek_hook), reinterpret_cast<void **>(&lseek_orig)) &&
                                     patch_iat(read_slot, reinterpret_cast<void *>(read_hook), reinterpret_cast<void **>(&read_orig));
                }
            }
        }
    }

    HANDLE early_thread = CreateThread(nullptr, 0, prefetch, nullptr, 0, nullptr);
    if (early_thread) CloseHandle(early_thread);
    return true;
}

DWORD WINAPI chart_file_preload(void *param) {
    HANDLE ev = static_cast<HANDLE>(param);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    preload_bytes = read_all(cache_path());
    SetEvent(ev);
    return 0;
}

}

void charts_preload_start() {
    std::lock_guard<std::mutex> pg(preload_lock);
    if (preload_started) return;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return;
    preload_ready = ev;
    preload_started = true;
    HANDLE t = CreateThread(nullptr, 0, chart_file_preload, ev, 0, nullptr);
    if (t) CloseHandle(t);
    else SetEvent(ev);
}

void charts_finished() {
    if (!cache || InterlockedExchange(&done, 1)) return;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "chart stats: %zu songs from the cache, %zu read from the game data in %.0f ms (%zu parallel in %.0f ms, %zu not cacheable), %.0f ms checking files (%zu checked ahead in %.0f ms)%s",
           hits, misses + unkeyed, ms(miss_ticks), parallel_done, parallel_ms, unkeyed, ms(key_ticks), early_used, early_ms.load(std::memory_order_acquire),
           verify ? (differ ? ", verify found DIFFERENCES" : ", verify identical") : "");
    if (verify && differ) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "chart stats: %zu cached songs differ from the game data", differ);
    if (!cache->dirty()) return;
    std::thread(write_all, cache->save(build)).detach();
}

Fix fix_iidxcharts() { return {"remember each song's chart stats between boots", apply}; }
