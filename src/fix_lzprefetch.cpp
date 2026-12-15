#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "fixes.h"
#include "kbin.h"
#include "lzprefetch.h"
#include "spicesdk.h"

using IfsLoadFn = void(__fastcall *)(void *loader, void *request);
using IidxIfsLoadFn = void(__fastcall *)(void *self, int a2, const char *prefix, const char *name, int a5);

static IfsLoadFn ifs_load_orig;
static IidxIfsLoadFn iidx_ifs_orig;
static std::atomic<LzPrefetch *> prefetch{nullptr};
static std::mutex names_lock;
static std::vector<std::string> learned, seen;
static std::unordered_set<std::string> seen_set;
static std::atomic<bool> recording{true};
static std::atomic<bool> prefetch_started{false};
static std::atomic<bool> stop_queuing{false};
static std::atomic<bool> shutting_down{false};
static std::mutex lifecycle_lock;
static HANDLE queue_done = nullptr;
static size_t position = 0;
static std::atomic<bool> iidx_mode{false};
static std::mutex views_lock;
static std::vector<const void *> mapped_views;

LzPrefetch *lz_prefetch() {
    if (shutting_down.load(std::memory_order_acquire)) return nullptr;
    return prefetch.load(std::memory_order_acquire);
}

static std::wstring cache_path(const wchar_t *name) {
    return cache_dir() + name;
}

static std::string request_name(void *request) {
    auto words = static_cast<const uint64_t *>(request);
    size_t size = size_t(words[2]), capacity = size_t(words[3]);
    if (size > 4096 || capacity < size) return {};
    auto text = capacity > 15 ? reinterpret_cast<const char *>(words[0]) : static_cast<const char *>(request);
    return std::string(text, size);
}

static std::string clean_ifs_name(const std::string &raw) {
    std::string out;
    out.reserve(raw.size());
    bool prev_slash = false;
    for (char c : raw) {
        if (c == '\\') c = '/';
        if (c == '/') {
            if (out.empty() || prev_slash) continue;
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    return out;
}

static void note_ifs(const std::string &raw) {
    std::string name = clean_ifs_name(raw);
    if (name.empty()) return;
    std::lock_guard<std::mutex> g(names_lock);
    if (recording && seen_set.insert(name).second) seen.push_back(name);
    if (LzPrefetch *p = prefetch.load(std::memory_order_acquire)) {
        for (size_t i = position; i < learned.size(); i++) {
            if (learned[i] == name) {
                position = i;
                p->advance(int(i));
                break;
            }
        }
    }
}

static void __fastcall ifs_load_hook(void *loader, void *request) {
    note_ifs(request_name(request));
    ifs_load_orig(loader, request);
}

static void __fastcall iidx_ifs_hook(void *self, int a2, const char *prefix, const char *name, int a5) {
    if (prefix && name) note_ifs(std::string(prefix) + name);
    iidx_ifs_orig(self, a2, prefix, name, a5);
}

static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

static void add_blobs(const KNode &node, const uint8_t *base, size_t size, size_t blob, int group) {
    for (auto &c : node.children) {
        if (stop_queuing.load(std::memory_order_relaxed)) return;
        if (!c.children.empty()) {
            add_blobs(c, base, size, blob, group);
            continue;
        }
        if (c.value.size() < 8) continue;
        size_t off = blob + c.u32(0), len = c.u32(1);
        if (len < 16 || off + len > size) continue;
        uint32_t dec = be32(base + off), comp = be32(base + off + 4);
        if (size_t(comp) + 8 != len || dec < comp) continue;
        if (LzPrefetch *p = prefetch.load(std::memory_order_acquire)) p->add(base + off + 8, comp, dec, group);
    }
}

static const uint8_t *map_file(const std::wstring &path, size_t &size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz{};
    const uint8_t *view = nullptr;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 36) {
        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (m) {
            view = static_cast<const uint8_t *>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
            CloseHandle(m);
        }
    }
    CloseHandle(f);
    size = size_t(sz.QuadPart);
    if (view) {
        std::lock_guard<std::mutex> g(views_lock);
        mapped_views.push_back(view);
    }
    return view;
}

static void unmap_all_views() {
    std::vector<const void *> views;
    {
        std::lock_guard<std::mutex> g(views_lock);
        views.swap(mapped_views);
    }
    for (const void *v : views) UnmapViewOfFile(v);
}

static void queue_all(std::vector<std::wstring> paths, HANDLE done_ev) {
    bool is_iidx = iidx_mode.load(std::memory_order_acquire);
    for (size_t i = 0; i < paths.size(); i++) {
        if (stop_queuing.load(std::memory_order_acquire)) break;
        size_t size = 0;
        const uint8_t *ifs = paths[i].empty() ? nullptr : map_file(paths[i], size);
        if (!ifs) continue;
        if (be32(ifs) != 0x6CAD8F89) continue;
        uint16_t version = uint16_t(ifs[4] << 8 | ifs[5]);
        size_t header = version > 1 ? 36 : 20, blob = be32(ifs + 16);
        KNode manifest;
        if (blob > size || blob <= header || !kbin_parse(ifs + header, blob - header, manifest)) continue;
        if (is_iidx) {
            add_blobs(manifest, ifs, size, blob, int(i));
        } else if (const KNode *tex = manifest.child("tex")) {
            add_blobs(*tex, ifs, size, blob, int(i));
        }
    }
    if (done_ev) SetEvent(done_ev);
}

static std::wstring game_dir_root() {
    wchar_t path[MAX_PATH];
    if (GetModuleFileNameW(find_game_dll().module, path, MAX_PATH)) {
        std::wstring p = path;
        for (int up = 0; up < 2; up++) {
            auto cut = p.find_last_of(L"\\/");
            if (cut == std::wstring::npos) break;
            p.resize(cut);
            if (GetFileAttributesW((p + L"\\data").c_str()) != INVALID_FILE_ATTRIBUTES) return p + L"\\";
        }
    }
    if (GetCurrentDirectoryW(MAX_PATH, path)) {
        std::wstring p = std::wstring(path) + L"\\";
        if (GetFileAttributesW((p + L"data").c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

static void save_learned(const std::vector<std::string> &names) {
    if (names.empty()) return;
    {
        std::lock_guard<std::mutex> g(names_lock);
        if (names == learned) return;
    }
    auto path = cache_path(L"lz_ifs.txt");
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"w")) {
        for (auto &n : names) fprintf(f, "%s\n", n.c_str());
        fclose(f);
    }
}

static std::vector<std::string> load_learned_list() {
    auto list = cache_path(L"lz_ifs.txt");
    std::vector<std::string> loaded;
    std::unordered_set<std::string> dedup;
    if (FILE *f = list.empty() ? nullptr : _wfopen(list.c_str(), L"r")) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string n = line;
            while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
            n = clean_ifs_name(n);
            if (!n.empty() && dedup.insert(n).second) loaded.push_back(std::move(n));
        }
        fclose(f);
    }
    std::lock_guard<std::mutex> g(names_lock);
    if (learned.empty()) learned = loaded;
    return learned;
}

static void start_prefetch(const std::wstring &root_dir, GameKind kind) {
    if (root_dir.empty() || prefetch_started.load(std::memory_order_acquire) ||
        shutting_down.load(std::memory_order_acquire) || stop_queuing.load(std::memory_order_acquire))
        return;
    std::wstring root = root_dir;
    if (root.back() != L'\\' && root.back() != L'/') root += L'\\';
    bool is_iidx = (kind == GameKind::Iidx);
    std::vector<std::string> seed = load_learned_list();
    std::vector<std::wstring> paths;
    if (is_iidx) {
        if (seed.empty()) {
            static const char *const defaults[] = {
                "data/graphic/0/common.ifs", "data/graphic/0/common_j.ifs",
                "data/graphic/0/gameparts.ifs", "data/graphic/0/gameparts_j.ifs",
                "data/graphic/0/graph.ifs", "data/graphic/0/graph_j.ifs",
                "data/graphic/0/mdata.ifs", "data/graphic/0/shutter.ifs",
                "data/graphic/0/sub_common.ifs", "data/graphic/0/sub_premium_area.ifs",
                "data/graphic/0/sub_premium_area_j.ifs", "data/graphic/qp_main2.ifs",
                "data/graphic/0/led.ifs", "data/graphic/0/sub_demo.ifs",
            };
            for (const char *d : defaults) seed.push_back(d);
        }
        bool any_exists = false;
        paths = resolve_prefetch_paths(root, seed, any_exists);
        if (!any_exists) return;
    } else {
        if (seed.empty()) return;
        std::wstring gfx = root + L"data\\graphics\\";
        for (auto &n : seed) {
            std::wstring w(n.begin(), n.end());
            for (auto &c : w)
                if (c == L'/') c = L'\\';
            paths.push_back(gfx + w);
        }
    }
    unsigned cores = std::thread::hardware_concurrency();
    int workers = int(cores / 2);
    if (workers < 2) workers = 2;
    if (workers > 4) workers = 4;
    std::lock_guard<std::mutex> lg(lifecycle_lock);
    if (prefetch_started.load(std::memory_order_relaxed) ||
        shutting_down.load(std::memory_order_acquire) || stop_queuing.load(std::memory_order_acquire))
        return;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return;
    iidx_mode.store(is_iidx, std::memory_order_release);
    auto *p = new LzPrefetch(workers, 1ull << 30);
    p->start();
    queue_done = ev;
    prefetch.store(p, std::memory_order_release);
    prefetch_started.store(true, std::memory_order_release);
    try {
        std::thread(queue_all, std::move(paths), ev).detach();
    } catch (...) {
        SetEvent(ev);
    }
}

void lz_prefetch_early(const std::wstring &root, GameKind kind) {
    if (kind == GameKind::Vortex || kind == GameKind::Iidx) start_prefetch(root, kind);
}

static void shutdown_prefetch(DWORD delay_ms) {
    if (delay_ms) Sleep(delay_ms);
    HANDLE ev = nullptr;
    LzPrefetch *p = nullptr;
    {
        std::lock_guard<std::mutex> lg(lifecycle_lock);
        shutting_down.store(true, std::memory_order_release);
        stop_queuing.store(true, std::memory_order_release);
        ev = queue_done;
        p = prefetch.load(std::memory_order_acquire);
    }
    if (ev) WaitForSingleObject(ev, INFINITE);
    if (p) {
        p->stop();
        p->wait_drained();
    }
    unmap_all_views();
}

void lz_prefetch_boot_finished() {
    stop_queuing.store(true, std::memory_order_release);
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> g(names_lock);
        recording = false;
        names = seen;
    }
    save_learned(names);
    if (LzPrefetch *p = prefetch.load(std::memory_order_acquire)) {
        auto st = p->stats();
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "lz prefetch: %llu replayed, %llu fell back, %llu decoded ahead, %llu evicted, %llu ms waited",
               (unsigned long long)st.replayed, (unsigned long long)st.fallbacks, (unsigned long long)st.decoded,
               (unsigned long long)st.evicted, (unsigned long long)st.waited_ms);
    }
    DWORD delay_ms = iidx_mode.load(std::memory_order_acquire) ? 0 : 2000;
    try {
        std::thread(shutdown_prefetch, delay_ms).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lg(lifecycle_lock);
        shutting_down.store(true, std::memory_order_release);
        if (LzPrefetch *p = prefetch.load(std::memory_order_acquire)) p->stop();
    }
}

static bool apply(const Module &game) {
    auto s = find_cstring(game, "LoadingIFS start @Thread: %s");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    const uint8_t *begin;
    size_t len;
    if (refs.size() != 1 || !function_of(refs[0], begin, len) || !is_entry(begin)) return hook("ifs load order", nullptr, nullptr, nullptr);
    if (!hook("ifs load order", begin, reinterpret_cast<void *>(ifs_load_hook), reinterpret_cast<void **>(&ifs_load_orig))) return false;
    if (g_dry_run) return true;
    start_prefetch(game_dir_root(), GameKind::Vortex);
    return true;
}

static bool apply_iidx(const Module &game) {
    auto s = find_cstring(game, "/afpr%d%d");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (refs.size() != 1 || !function_of(refs[0], begin, len) || !is_entry(begin)) return hook("ifs load order", nullptr, nullptr, nullptr);
    if (!hook("ifs load order", begin, reinterpret_cast<void *>(iidx_ifs_hook), reinterpret_cast<void **>(&iidx_ifs_orig))) return false;
    if (g_dry_run) return true;
    start_prefetch(game_dir_root(), GameKind::Iidx);
    return true;
}

Fix fix_lzprefetch() { return {"decode game textures ahead of the loader on spare cores", apply}; }
Fix fix_iidxifs() { return {"decode game textures ahead of the loader on spare cores", apply_iidx}; }
