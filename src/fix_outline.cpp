#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "fixes.h"
#include "flat_cache.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

struct Canvas {
    HDC dc;
    void *selected;
    uint8_t *bits;
    int w, h;
};

using RenderFn = bool(__fastcall *)(Canvas *, HFONT, uint32_t, int, void *, int *);

RenderFn render_orig;
std::mutex lock;
std::atomic<bool> loaded{false};
bool verify = false;
std::wstring dir;
std::wstring path;
std::atomic<long> hits{0}, rendered{0}, verified{0}, differed{0};

#pragma pack(push, 1)
struct Key {
    LOGFONTA font;
    uint32_t ch;
    int outline, w, h;
};

struct DiskRecord {
    Key key;
    int w4, h4;
};
#pragma pack(pop)

struct ExtraEntry {
    Key key;
    int w4, h4;
    std::vector<uint8_t> pixels;
};

struct PreloadState {
    std::wstring path;
    std::vector<uint8_t> blob;
    FlatIndex index;
    size_t duplicates = 0;
    bool started = false;
    HANDLE ready = nullptr;
};

std::mutex preload_lock;
PreloadState preload;
std::vector<uint8_t> flat_blob;
FlatIndex flat_index;
size_t loaded_duplicates = 0;
std::atomic<bool> has_extra{false};
std::unordered_multimap<uint64_t, ExtraEntry> extra_entries;
std::vector<const ExtraEntry *> unsaved;

void build_flat(const std::wstring &file_path, std::vector<uint8_t> &blob, FlatIndex &index, size_t &dups) {
    blob.clear();
    index = FlatIndex();
    dups = 0;
    if (file_path.empty()) return;
    HANDLE f = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 30)) {
        blob.resize(size_t(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, blob.data(), DWORD(blob.size()), &got, nullptr) || got != blob.size()) blob.clear();
    }
    CloseHandle(f);
    if (blob.size() < sizeof(DiskRecord)) {
        blob.clear();
        return;
    }
    size_t est = blob.size() / 6000 + 64;
    if (est < 512) est = 512;
    index.reset(est);
    const uint8_t *base = blob.data();
    size_t total = blob.size();
    size_t p = 0;
    while (p + sizeof(DiskRecord) <= total) {
        DiskRecord rec;
        std::memcpy(&rec, base + p, sizeof(DiskRecord));
        if (rec.w4 < 0 || rec.h4 < 0 || rec.w4 > 16384 || rec.h4 > 16384) break;
        size_t n = size_t(rec.w4) * size_t(rec.h4) * 4;
        if (n > total - p - sizeof(DiskRecord)) break;
        uint64_t h = fast_hash64(&rec.key, sizeof(Key));
        uint32_t off = uint32_t(p);
        bool fresh = index.put(h, off, [&](uint32_t existing) {
            return std::memcmp(base + existing, &rec.key, sizeof(Key)) == 0;
        });
        if (!fresh) dups++;
        p += sizeof(DiskRecord) + n;
    }
}

std::wstring newest_outline_file(const std::wstring &folder) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((folder + L"outlines-*.bin").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    ULONGLONG best_time = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        ULONGLONG wt = (ULONGLONG(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (best.empty() || wt >= best_time) {
            best_time = wt;
            best = folder + fd.cFileName;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return best;
}

DWORD WINAPI preload_worker(void *param) {
    HANDLE ev = static_cast<HANDLE>(param);
    std::wstring folder = cache_dir();
    if (!folder.empty()) {
        std::wstring file = newest_outline_file(folder);
        if (!file.empty()) {
            preload.path = file;
            build_flat(file, preload.blob, preload.index, preload.duplicates);
        }
    }
    SetEvent(ev);
    return 0;
}

void load_locked() {
    if (loaded.load(std::memory_order_relaxed)) return;
    wchar_t name[64];
    swprintf(name, 64, L"outlines-%016llx.bin", static_cast<unsigned long long>(font_epoch()));
    std::wstring base = dir.empty() ? cache_dir() : dir;
    path = base.empty() ? std::wstring() : base + name;
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> pg(preload_lock);
        preload.started = true;
        ev = preload.ready;
    }
    if (ev) {
        WaitForSingleObject(ev, INFINITE);
        if (!preload.path.empty() && !path.empty() && _wcsicmp(preload.path.c_str(), path.c_str()) == 0) {
            flat_blob.swap(preload.blob);
            flat_index = std::move(preload.index);
            loaded_duplicates = preload.duplicates;
            preload.blob.clear();
            preload.blob.shrink_to_fit();
            loaded.store(true, std::memory_order_release);
            return;
        }
        preload.blob.clear();
        preload.blob.shrink_to_fit();
        preload.index = FlatIndex();
    }
    build_flat(path, flat_blob, flat_index, loaded_duplicates);
    loaded.store(true, std::memory_order_release);
}

std::vector<uint8_t> region(const Canvas *c, int w4, int h4) {
    std::vector<uint8_t> px(size_t(w4) * h4 * 4);
    for (int y = 0; y < h4; y++) std::memcpy(&px[size_t(y) * w4 * 4], c->bits + size_t(y) * c->w * 4, size_t(w4) * 4);
    return px;
}

bool __fastcall render_hook(Canvas *c, HFONT font, uint32_t ch, int outline, void *extra, int *out) {
    Key k{};
    if (!c || !c->bits || !font || !out || c->w <= 0 || c->h <= 0 || GetObjectA(font, sizeof(LOGFONTA), &k.font) != sizeof(LOGFONTA))
        return render_orig(c, font, ch, outline, extra, out);
    k.ch = ch;
    k.outline = outline;
    k.w = c->w;
    k.h = c->h;
    if (!loaded.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(lock);
        load_locked();
    }
    uint64_t h = fast_hash64(&k, sizeof(Key));
    bool found = false;
    int hit_w4 = 0, hit_h4 = 0;
    const uint8_t *hit_px = nullptr;
    uint32_t off = 0;
    const uint8_t *base = flat_blob.data();
    if (flat_index.find(h, off, [&](uint32_t existing) { return std::memcmp(base + existing, &k, sizeof(Key)) == 0; })) {
        DiskRecord rec;
        std::memcpy(&rec, base + off, sizeof(DiskRecord));
        found = true;
        hit_w4 = rec.w4;
        hit_h4 = rec.h4;
        hit_px = base + off + sizeof(DiskRecord);
    }
    if (!found && has_extra.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(lock);
        auto range = extra_entries.equal_range(h);
        for (auto it = range.first; it != range.second; ++it) {
            if (std::memcmp(&it->second.key, &k, sizeof(Key)) == 0) {
                found = true;
                hit_w4 = it->second.w4;
                hit_h4 = it->second.h4;
                hit_px = it->second.pixels.data();
            }
        }
    }
    if (found && !verify && hit_w4 <= c->w && hit_h4 <= c->h) {
        size_t row_bytes = size_t(hit_w4) * 4;
        size_t stride = size_t(c->w) * 4;
        size_t trail = stride - row_bytes;
        for (int y = 0; y < hit_h4; y++) {
            uint8_t *dst = c->bits + size_t(y) * stride;
            std::memcpy(dst, hit_px + size_t(y) * row_bytes, row_bytes);
            if (trail) std::memset(dst + row_bytes, 0, trail);
        }
        if (hit_h4 < c->h) std::memset(c->bits + size_t(hit_h4) * stride, 0, size_t(c->h - hit_h4) * stride);
        out[0] = hit_w4;
        out[1] = hit_h4;
        hits++;
        return true;
    }
    if (!found) splash_caching("outlined text");
    bool r = render_orig(c, font, ch, outline, extra, out);
    if (!r || out[0] < 0 || out[1] < 0 || out[0] > c->w || out[1] > c->h) return r;
    auto px = region(c, out[0], out[1]);
    if (found) {
        size_t n = size_t(hit_w4) * size_t(hit_h4) * 4;
        bool same = hit_w4 == out[0] && hit_h4 == out[1] && px.size() == n && (!n || std::memcmp(hit_px, px.data(), n) == 0);
        (same ? verified : differed)++;
        if (!same) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "outline cache verify: differs (%ld so far)", differed.load());
        return r;
    }
    rendered++;
    ExtraEntry e{k, out[0], out[1], std::move(px)};
    std::lock_guard<std::mutex> g(lock);
    auto it = extra_entries.emplace(h, std::move(e));
    unsaved.push_back(&it->second);
    has_extra.store(true, std::memory_order_release);
    return r;
}

bool apply(const Module &game) {
    Pattern p;
    parse_pattern("44 8B 8C 24 ?? ?? ?? ?? 48 8D 44 24 ?? 44 8B 84 24 ?? ?? ?? ?? 48 8B 49 08 48 89 44 24 28 E8 ?? ?? ?? ?? 48 8B 47 08", p);
    auto at = find_unique(game.text, game.text_size, p);
    auto target = at ? rel32_target(at + 30, 1, 5) : nullptr;
    if (!target || !is_entry(target))
        return hook("outline glyphs", nullptr, nullptr, nullptr);
    dir = cache_dir();
    verify = GetFileAttributesW((dir + L"verify-glyph").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!g_dry_run) outline_preload_start();
    return hook("outline glyphs", target, reinterpret_cast<void *>(render_hook), reinterpret_cast<void **>(&render_orig));
}

}

void outline_preload_start() {
    std::lock_guard<std::mutex> pg(preload_lock);
    if (preload.started) return;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return;
    preload.ready = ev;
    preload.started = true;
    HANDLE t = CreateThread(nullptr, 0, preload_worker, ev, 0, nullptr);
    if (t)
        CloseHandle(t);
    else
        SetEvent(ev);
}

void outline_flush() {
    std::vector<uint8_t> out;
    bool compact = false;
    std::wstring target;
    {
        std::lock_guard<std::mutex> g(lock);
        target = path;
        if (loaded.load(std::memory_order_relaxed)) {
            compact = loaded_duplicates > 0;
            if (compact) {
                const uint8_t *base = flat_blob.data();
                for (const auto &s : flat_index.slots) {
                    if (!s.hash) continue;
                    DiskRecord rec;
                    std::memcpy(&rec, base + s.offset, sizeof(DiskRecord));
                    size_t total = sizeof(DiskRecord) + size_t(rec.w4) * size_t(rec.h4) * 4;
                    out.insert(out.end(), base + s.offset, base + s.offset + total);
                }
                for (const auto &kv : extra_entries) {
                    const ExtraEntry &e = kv.second;
                    DiskRecord rec{e.key, e.w4, e.h4};
                    auto rp = reinterpret_cast<const uint8_t *>(&rec);
                    out.insert(out.end(), rp, rp + sizeof(DiskRecord));
                    out.insert(out.end(), e.pixels.begin(), e.pixels.end());
                }
                unsaved.clear();
                loaded_duplicates = 0;
            } else {
                for (const ExtraEntry *e : unsaved) {
                    DiskRecord rec{e->key, e->w4, e->h4};
                    auto rp = reinterpret_cast<const uint8_t *>(&rec);
                    out.insert(out.end(), rp, rp + sizeof(DiskRecord));
                    out.insert(out.end(), e->pixels.begin(), e->pixels.end());
                }
                unsaved.clear();
            }
        }
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "outline cache: %ld hits, %ld rendered, %ld verified, %ld differed", hits.load(), rendered.load(),
           verified.load(), differed.load());
    if (out.empty() || target.empty()) return;
    if (compact) {
        std::wstring tmp = target + L".tmp";
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        DWORD put = 0;
        bool ok = WriteFile(f, out.data(), DWORD(out.size()), &put, nullptr) && put == out.size();
        CloseHandle(f);
        if (!ok || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
        return;
    }
    HANDLE f = CreateFileW(target.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, out.data(), DWORD(out.size()), &put, nullptr);
    CloseHandle(f);
}

Fix fix_outline() { return {"cache outlined font glyphs between boots", apply}; }
