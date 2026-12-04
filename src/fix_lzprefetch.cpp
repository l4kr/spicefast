#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fixes.h"
#include "kbin.h"
#include "lzprefetch.h"
#include "spicesdk.h"

using IfsLoadFn = void(__fastcall *)(void *loader, void *request);

static IfsLoadFn ifs_load_orig;
static LzPrefetch *prefetch;
static std::mutex names_lock;
static std::vector<std::string> learned, seen;
static std::atomic<bool> recording{true};
static size_t position = 0;

LzPrefetch *lz_prefetch() { return prefetch; }

static std::wstring cache_path(const wchar_t *name) {
    wchar_t local[MAX_PATH];
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return {};
    return std::wstring(local) + L"\\spicefast\\cache\\" + name;
}

static std::string request_name(void *request) {
    auto words = static_cast<const uint64_t *>(request);
    size_t size = size_t(words[2]), capacity = size_t(words[3]);
    if (size > 4096 || capacity < size) return {};
    auto text = capacity > 15 ? reinterpret_cast<const char *>(words[0]) : static_cast<const char *>(request);
    return std::string(text, size);
}

static void __fastcall ifs_load_hook(void *loader, void *request) {
    std::string name = request_name(request);
    if (!name.empty()) {
        std::lock_guard<std::mutex> g(names_lock);
        if (recording) seen.push_back(name);
        if (prefetch) {
            for (size_t i = position; i < learned.size(); i++) {
                if (learned[i] == name) {
                    position = i;
                    prefetch->advance(int(i));
                    break;
                }
            }
        }
    }
    ifs_load_orig(loader, request);
}

static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

static void add_blobs(const KNode &node, const uint8_t *base, size_t size, size_t blob, int group) {
    for (auto &c : node.children) {
        if (!c.children.empty()) {
            add_blobs(c, base, size, blob, group);
            continue;
        }
        if (c.value.size() < 8) continue;
        size_t off = blob + c.u32(0), len = c.u32(1);
        if (len < 16 || off + len > size) continue;
        uint32_t dec = be32(base + off), comp = be32(base + off + 4);
        if (size_t(comp) + 8 != len || dec < comp) continue;
        prefetch->add(base + off + 8, comp, dec, group);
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
    return view;
}

static void queue_all(std::vector<std::wstring> paths) {
    for (size_t i = 0; i < paths.size(); i++) {
        size_t size = 0;
        const uint8_t *ifs = paths[i].empty() ? nullptr : map_file(paths[i], size);
        if (!ifs) continue;
        if (be32(ifs) != 0x6CAD8F89) continue;
        uint16_t version = uint16_t(ifs[4] << 8 | ifs[5]);
        size_t header = version > 1 ? 36 : 20, blob = be32(ifs + 16);
        KNode manifest;
        if (blob > size || blob <= header || !kbin_parse(ifs + header, blob - header, manifest)) continue;
        if (const KNode *tex = manifest.child("tex")) add_blobs(*tex, ifs, size, blob, int(i));
    }
}

static std::wstring data_root() {
    wchar_t path[MAX_PATH];
    if (GetModuleFileNameW(GetModuleHandleW(L"soundvoltex.dll"), path, MAX_PATH)) {
        std::wstring p = path;
        for (int up = 0; up < 2; up++) {
            auto cut = p.find_last_of(L"\\/");
            if (cut == std::wstring::npos) break;
            p.resize(cut);
            if (GetFileAttributesW((p + L"\\data\\graphics").c_str()) != INVALID_FILE_ATTRIBUTES) return p + L"\\data\\graphics\\";
        }
    }
    if (GetCurrentDirectoryW(MAX_PATH, path)) {
        std::wstring p = std::wstring(path) + L"\\data\\graphics\\";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

void lz_prefetch_boot_finished() {
    std::thread([] {
        Sleep(4000);
        std::vector<std::string> names;
        {
            std::lock_guard<std::mutex> g(names_lock);
            recording = false;
            names = seen;
        }
        if (!names.empty() && names != learned) {
            auto path = cache_path(L"lz_ifs.txt");
            if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"w")) {
                for (auto &n : names) fprintf(f, "%s\n", n.c_str());
                fclose(f);
            }
        }
        Sleep(8000);
        if (prefetch) {
            auto st = prefetch->stats();
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "lz prefetch: %llu replayed, %llu fell back, %llu decoded ahead, %llu evicted, %llu ms waited",
                   (unsigned long long)st.replayed, (unsigned long long)st.fallbacks, (unsigned long long)st.decoded,
                   (unsigned long long)st.evicted, (unsigned long long)st.waited_ms);
            prefetch->stop();
        }
    }).detach();
}

static bool apply(const Module &game) {
    auto s = find_cstring(game, "LoadingIFS start @Thread: %s");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    const uint8_t *begin;
    size_t len;
    if (refs.size() != 1 || !function_of(refs[0], begin, len) || !is_entry(begin)) return hook("ifs load order", nullptr, nullptr, nullptr);
    if (!hook("ifs load order", begin, reinterpret_cast<void *>(ifs_load_hook), reinterpret_cast<void **>(&ifs_load_orig))) return false;
    if (g_dry_run) return true;

    auto list = cache_path(L"lz_ifs.txt");
    if (FILE *f = list.empty() ? nullptr : _wfopen(list.c_str(), L"r")) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string n = line;
            while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
            if (!n.empty()) learned.push_back(n);
        }
        fclose(f);
    }
    auto root = data_root();
    if (learned.empty() || root.empty()) return true;
    std::vector<std::wstring> paths;
    for (auto &n : learned) {
        std::wstring w(n.begin(), n.end());
        for (auto &c : w)
            if (c == L'/') c = L'\\';
        paths.push_back(root + w);
    }
    unsigned cores = std::thread::hardware_concurrency();
    int workers = cores > 8 ? int(cores) - 6 : 2;
    if (workers > 2) workers = 2;
    prefetch = new LzPrefetch(workers, 1ull << 30);
    prefetch->start();
    std::thread(queue_all, std::move(paths)).detach();
    return true;
}

Fix fix_lzprefetch() { return {"decode game textures ahead of the loader on spare cores", apply}; }
