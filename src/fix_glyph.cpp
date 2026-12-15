#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "fixes.h"
#include "flat_cache.h"
#include "font_memo.h"
#include "spicesdk.h"

namespace {

using GlyphFn = DWORD(WINAPI *)(HDC, UINT, UINT, LPGLYPHMETRICS, DWORD, LPVOID, const MAT2 *);
using AddFontFn = HANDLE(WINAPI *)(PVOID, DWORD, PVOID, DWORD *);

GlyphFn glyph_real, glyph_real_w;
std::atomic<long long> native_calls{0}, native_ticks{0};
constexpr UINT kWide = 0x80000000u;

DWORD glyph_orig(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    DWORD r = (format & kWide) ? glyph_real_w(dc, ch, format & ~kWide, gm, size, buffer, mat) : glyph_real(dc, ch, format, gm, size, buffer, mat);
    QueryPerformanceCounter(&b);
    native_calls++;
    native_ticks += b.QuadPart - a.QuadPart;
    return r;
}

AddFontFn addfont_orig;
std::mutex lock;
uint64_t epoch = 1469598103934665603ull;
std::atomic<bool> loaded{false};
bool verify = false;
std::wstring dir;
std::atomic<long> hits{0}, misses{0}, verified{0}, differed{0}, skip_gm{0}, skip_font{0}, skip_mat{0}, skip_mode{0}, too_small{0}, uncached{0};

#pragma pack(push, 1)
struct Key {
    LOGFONTA font;
    UINT ch;
    UINT format;
    MAT2 mat;
    int map_mode;
    int graphics_mode;
    uint32_t with_buffer;
    uint32_t font_size;
    uint32_t font_check;
};

struct DiskRecord {
    Key key;
    DWORD result;
    uint32_t touched;
    GLYPHMETRICS metrics;
    uint32_t data_size;
};
#pragma pack(pop)

struct ExtraEntry {
    Key key;
    DWORD result;
    uint32_t touched;
    GLYPHMETRICS metrics;
    std::vector<uint8_t> data;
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
FontMemo font_ids;
std::atomic<uint64_t> font_gen{1};

uint64_t mix(uint64_t h, const void *p, size_t n) {
    auto b = static_cast<const uint8_t *>(p);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        h = (h ^ b[i + 0]) * 1099511628211ull;
        h = (h ^ b[i + 1]) * 1099511628211ull;
        h = (h ^ b[i + 2]) * 1099511628211ull;
        h = (h ^ b[i + 3]) * 1099511628211ull;
        h = (h ^ b[i + 4]) * 1099511628211ull;
        h = (h ^ b[i + 5]) * 1099511628211ull;
        h = (h ^ b[i + 6]) * 1099511628211ull;
        h = (h ^ b[i + 7]) * 1099511628211ull;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

std::wstring cache_path() {
    std::wstring base = dir.empty() ? cache_dir() : dir;
    if (base.empty()) return {};
    wchar_t name[64];
    swprintf(name, 64, L"glyphs-%016llx.bin", static_cast<unsigned long long>(epoch));
    return base + name;
}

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
    size_t est = blob.size() / 900 + 64;
    if (est < 1024) est = 1024;
    index.reset(est);
    const uint8_t *base = blob.data();
    size_t total = blob.size();
    size_t p = 0;
    while (p + sizeof(DiskRecord) <= total) {
        DiskRecord rec;
        std::memcpy(&rec, base + p, sizeof(DiskRecord));
        if (rec.data_size > total - p - sizeof(DiskRecord)) break;
        uint64_t h = fast_hash64(&rec.key, sizeof(Key));
        uint32_t off = uint32_t(p);
        bool fresh = index.put(h, off, [&](uint32_t existing) {
            return std::memcmp(base + existing, &rec.key, sizeof(Key)) == 0;
        });
        if (!fresh) dups++;
        p += sizeof(DiskRecord) + rec.data_size;
    }
}

std::wstring newest_cache_file(const std::wstring &folder, const wchar_t *pattern) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((folder + pattern).c_str(), &fd);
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
        std::wstring file = newest_cache_file(folder, L"glyphs-*.bin");
        if (!file.empty()) {
            preload.path = file;
            build_flat(file, preload.blob, preload.index, preload.duplicates);
        }
    }
    SetEvent(ev);
    return 0;
}

void load_cache_locked() {
    if (loaded.load(std::memory_order_relaxed)) return;
    OSVERSIONINFOW os{sizeof(os)};
    using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
    auto get_version = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (get_version) get_version(&os);
    UINT acp = GetACP();
    const char version[] = "glyph cache v3";
    epoch = mix(epoch, version, sizeof(version));
    epoch = mix(epoch, &os.dwBuildNumber, sizeof(os.dwBuildNumber));
    epoch = mix(epoch, &acp, sizeof(acp));
    std::wstring want = cache_path();
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> pg(preload_lock);
        preload.started = true;
        ev = preload.ready;
    }
    if (ev) {
        WaitForSingleObject(ev, INFINITE);
        if (!preload.path.empty() && !want.empty() && _wcsicmp(preload.path.c_str(), want.c_str()) == 0) {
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
    build_flat(want, flat_blob, flat_index, loaded_duplicates);
    loaded.store(true, std::memory_order_release);
}

struct TlsFontCache {
    uint64_t gen = 0;
    HGDIOBJ font = nullptr;
    LOGFONTA lf{};
    FontIdentity id{};
};

bool make_key(HDC dc, UINT ch, UINT format, const MAT2 *mat, bool with_buffer, Key &key) {
    if (!mat) {
        skip_mat++;
        return false;
    }
    HGDIOBJ font = GetCurrentObject(dc, OBJ_FONT);
    if (!font) {
        skip_font++;
        return false;
    }
    std::memset(&key, 0, sizeof(key));
    if (GetObjectA(font, sizeof(LOGFONTA), &key.font) != sizeof(LOGFONTA)) {
        skip_font++;
        return false;
    }
    thread_local TlsFontCache tls;
    uint64_t g = font_gen.load(std::memory_order_acquire);
    FontIdentity id{};
    bool known = false;
    if (tls.gen == g && tls.font == font && std::memcmp(&tls.lf, &key.font, sizeof(LOGFONTA)) == 0) {
        id = tls.id;
        known = true;
    } else {
        known = font_ids.get(font, key.font, id, [dc](FontIdentity &probe) {
            probe.size = GetFontData(dc, 0, 0, nullptr, 0);
            return probe.size != GDI_ERROR && GetFontData(dc, 0x64616568, 8, &probe.check, 4) == 4;
        });
        if (known) {
            tls.gen = g;
            tls.font = font;
            tls.lf = key.font;
            tls.id = id;
        }
    }
    if (!known) {
        skip_font++;
        return false;
    }
    key.ch = ch;
    key.format = format;
    key.mat = *mat;
    key.map_mode = GetMapMode(dc);
    key.graphics_mode = GetGraphicsMode(dc);
    key.with_buffer = with_buffer;
    key.font_size = id.size;
    key.font_check = id.check;
    if (key.graphics_mode != GM_COMPATIBLE) skip_mode++;
    return key.graphics_mode == GM_COMPATIBLE;
}

bool lookup_flat(uint64_t h, const Key &key, DiskRecord &rec, const uint8_t *&payload) {
    uint32_t off = 0;
    const uint8_t *base = flat_blob.data();
    if (!flat_index.find(h, off, [&](uint32_t existing) { return std::memcmp(base + existing, &key, sizeof(Key)) == 0; })) return false;
    std::memcpy(&rec, base + off, sizeof(DiskRecord));
    payload = base + off + sizeof(DiskRecord);
    return true;
}

DWORD glyph_cached(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    bool with_buffer = size != 0 && buffer != nullptr;
    Key key;
    if (!gm) skip_gm++;
    if (!gm || !make_key(dc, ch, format, mat, with_buffer, key)) return glyph_orig(dc, ch, format, gm, size, buffer, mat);
    if (!loaded.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(lock);
        load_cache_locked();
    }
    uint64_t h = fast_hash64(&key, sizeof(Key));
    bool found = false;
    DWORD hit_result = 0;
    uint32_t hit_touched = 0;
    GLYPHMETRICS hit_metrics{};
    const uint8_t *hit_data = nullptr;
    size_t hit_size = 0;
    DiskRecord flat_rec{};
    if (lookup_flat(h, key, flat_rec, hit_data)) {
        found = true;
        hit_result = flat_rec.result;
        hit_touched = flat_rec.touched;
        hit_metrics = flat_rec.metrics;
        hit_size = flat_rec.data_size;
    }
    if (!found && has_extra.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(lock);
        auto range = extra_entries.equal_range(h);
        for (auto it = range.first; it != range.second; ++it) {
            if (std::memcmp(&it->second.key, &key, sizeof(Key)) == 0) {
                found = true;
                hit_result = it->second.result;
                hit_touched = it->second.touched;
                hit_metrics = it->second.metrics;
                hit_data = it->second.data.data();
                hit_size = it->second.data.size();
            }
        }
    }
    if (found && !verify && (!with_buffer || size >= hit_size)) {
        if (hit_touched) *gm = hit_metrics;
        if (with_buffer && hit_size) std::memcpy(buffer, hit_data, hit_size);
        hits++;
        return hit_result;
    }
    if (found && !verify) {
        too_small++;
        static std::atomic<int> shown{0};
        if (shown++ < 3) fb_log(SPICE_SDK_LOG_LEVEL_MISC, "glyph: buffer %lu < cached %zu (format %u)", size, hit_size, format);
    }
    GLYPHMETRICS probe;
    std::memset(&probe, 0xCD, sizeof(probe));
    DWORD r = glyph_orig(dc, ch, format, &probe, size, buffer, mat);
    GLYPHMETRICS untouched;
    std::memset(&untouched, 0xCD, sizeof(untouched));
    bool touched = std::memcmp(&probe, &untouched, sizeof(probe)) != 0;
    if (touched) *gm = probe;
    if (with_buffer) {
        if (r == GDI_ERROR) {
            GLYPHMETRICS scratch;
            DWORD needed = glyph_orig(dc, ch, format, &scratch, 0, nullptr, mat);
            if (needed == GDI_ERROR || needed > size) {
                uncached++;
                return r;
            }
        } else if (r > size) {
            uncached++;
            return r;
        }
    }
    size_t stored = with_buffer && r != GDI_ERROR ? r : 0;
    if (found) {
        if (verify) {
            bool same = hit_touched == uint32_t(touched) && (!touched || std::memcmp(&hit_metrics, &probe, sizeof(GLYPHMETRICS)) == 0) &&
                        hit_result == r && hit_size == stored &&
                        (!stored || std::memcmp(hit_data, buffer, stored) == 0);
            (same ? verified : differed)++;
            if (!same)
                fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph cache verify: U+%04X differs (%ld so far) face '%s' h%ld w%ld fmt %x result %lu/%lu size %zu/%zu metrics %d", ch, differed.load(),
                       key.font.lfFaceName, key.font.lfHeight, key.font.lfWeight, key.format, hit_result, r, hit_size, stored,
                       touched ? std::memcmp(&hit_metrics, &probe, sizeof(GLYPHMETRICS)) != 0 : -1);
        }
        return r;
    }
    misses++;
    splash_caching("font glyphs");
    ExtraEntry e;
    e.key = key;
    e.result = r;
    e.touched = touched;
    e.metrics = probe;
    if (stored) e.data.assign(static_cast<uint8_t *>(buffer), static_cast<uint8_t *>(buffer) + stored);
    std::lock_guard<std::mutex> g(lock);
    auto it = extra_entries.emplace(h, std::move(e));
    unsaved.push_back(&it->second);
    has_extra.store(true, std::memory_order_release);
    return r;
}

DWORD WINAPI glyph_hook(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    return glyph_cached(dc, ch, format, gm, size, buffer, mat);
}

DWORD WINAPI glyph_hook_w(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    return glyph_cached(dc, ch, format | kWide, gm, size, buffer, mat);
}

HANDLE WINAPI addfont_hook(PVOID data, DWORD size, PVOID reserved, DWORD *count) {
    font_gen.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> g(lock);
        if (data && !loaded.load(std::memory_order_relaxed)) {
            epoch = mix(epoch, &size, sizeof(size));
            epoch = mix(epoch, data, size);
        }
    }
    HANDLE r = addfont_orig(data, size, reserved, count);
    font_ids.clear();
    font_gen.fetch_add(1, std::memory_order_release);
    return r;
}

bool apply(const Module &game) {
    void **glyph = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineA");
    void **glyph_w = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineW");
    void **addfont = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    if (!glyph || !addfont) return hook("glyph cache", nullptr, nullptr, nullptr);
    dir = cache_dir();
    verify = GetFileAttributesW((dir + L"verify-glyph").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!g_dry_run) glyph_preload_start();
    return patch_iat(addfont, reinterpret_cast<void *>(addfont_hook), reinterpret_cast<void **>(&addfont_orig)) &&
           patch_iat(glyph, reinterpret_cast<void *>(glyph_hook), reinterpret_cast<void **>(&glyph_real)) &&
           (!glyph_w || patch_iat(glyph_w, reinterpret_cast<void *>(glyph_hook_w), reinterpret_cast<void **>(&glyph_real_w)));
}

}

void glyph_preload_start() {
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

uint64_t font_epoch() {
    if (!loaded.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(lock);
        load_cache_locked();
    }
    return epoch;
}

void glyph_flush() {
    std::vector<uint8_t> out;
    bool compact = false;
    std::wstring target;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!loaded.load(std::memory_order_relaxed)) return;
        target = cache_path();
        compact = loaded_duplicates > 0;
        if (compact) {
            const uint8_t *base = flat_blob.data();
            for (const auto &s : flat_index.slots) {
                if (!s.hash) continue;
                DiskRecord rec;
                std::memcpy(&rec, base + s.offset, sizeof(DiskRecord));
                size_t total = sizeof(DiskRecord) + rec.data_size;
                out.insert(out.end(), base + s.offset, base + s.offset + total);
            }
            for (const auto &kv : extra_entries) {
                const ExtraEntry &e = kv.second;
                DiskRecord rec{e.key, e.result, e.touched, e.metrics, uint32_t(e.data.size())};
                auto rp = reinterpret_cast<const uint8_t *>(&rec);
                out.insert(out.end(), rp, rp + sizeof(DiskRecord));
                out.insert(out.end(), e.data.begin(), e.data.end());
            }
            unsaved.clear();
            loaded_duplicates = 0;
        } else {
            for (const ExtraEntry *e : unsaved) {
                DiskRecord rec{e->key, e->result, e->touched, e->metrics, uint32_t(e->data.size())};
                auto rp = reinterpret_cast<const uint8_t *>(&rec);
                out.insert(out.end(), rp, rp + sizeof(DiskRecord));
                out.insert(out.end(), e->data.begin(), e->data.end());
            }
            unsaved.clear();
        }
    }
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

void glyph_report() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph: %lld native calls, %ld uncached, %.3fs", native_calls.load(), uncached.load(), double(native_ticks.load()) / f.QuadPart);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph cache: %ld hits, %ld rendered, %ld verified, %ld differed; skipped gm %ld font %ld mat %ld mode %ld small %ld", hits.load(),
           misses.load(), verified.load(), differed.load(), skip_gm.load(), skip_font.load(), skip_mat.load(), skip_mode.load(), too_small.load());
}

Fix fix_glyph() { return {"cache rendered glyph outlines between boots", apply}; }
