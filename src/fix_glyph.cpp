#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "fixes.h"
#include "font_memo.h"
#include "spicesdk.h"

using GlyphFn = DWORD(WINAPI *)(HDC, UINT, UINT, LPGLYPHMETRICS, DWORD, LPVOID, const MAT2 *);
using AddFontFn = HANDLE(WINAPI *)(PVOID, DWORD, PVOID, DWORD *);

static GlyphFn glyph_real, glyph_real_w;
static std::atomic<long long> native_calls{0}, native_ticks{0};
constexpr UINT kWide = 0x80000000u;

static DWORD glyph_orig(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    DWORD r = (format & kWide) ? glyph_real_w(dc, ch, format & ~kWide, gm, size, buffer, mat) : glyph_real(dc, ch, format, gm, size, buffer, mat);
    QueryPerformanceCounter(&b);
    native_calls++;
    native_ticks += b.QuadPart - a.QuadPart;
    return r;
}
static AddFontFn addfont_orig;
static std::mutex lock;
static uint64_t epoch = 1469598103934665603ull;
static bool loaded = false;
static bool verify = false;
static std::wstring dir;
static std::atomic<long> hits{0}, misses{0}, verified{0}, differed{0}, skip_gm{0}, skip_font{0}, skip_mat{0}, skip_mode{0}, too_small{0}, uncached{0};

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
#pragma pack(pop)

struct Entry {
    Key key;
    DWORD result;
    uint32_t touched;
    GLYPHMETRICS metrics;
    std::vector<uint8_t> data;
};

static FontMemo font_ids;
static std::unordered_multimap<uint64_t, Entry> entries;
static std::vector<const Entry *> unsaved;

static uint64_t mix(uint64_t h, const void *p, size_t n) {
    auto b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static std::wstring cache_path() {
    wchar_t name[64];
    swprintf(name, 64, L"glyphs-%016llx.bin", static_cast<unsigned long long>(epoch));
    return dir + name;
}

static void load_cache() {
    loaded = true;
    OSVERSIONINFOW os{sizeof(os)};
    using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
    auto get_version = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (get_version) get_version(&os);
    UINT acp = GetACP();
    const char version[] = "glyph cache v3";
    epoch = mix(epoch, version, sizeof(version));
    epoch = mix(epoch, &os.dwBuildNumber, sizeof(os.dwBuildNumber));
    epoch = mix(epoch, &acp, sizeof(acp));
    HANDLE f = CreateFileW(cache_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    std::vector<uint8_t> data;
    if (GetFileSizeEx(f, &size) && size.QuadPart < (1ll << 30)) {
        data.resize(size_t(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, data.data(), DWORD(data.size()), &got, nullptr) || got != data.size()) data.clear();
    }
    CloseHandle(f);
    size_t p = 0;
    while (p + sizeof(Key) + 8 + sizeof(GLYPHMETRICS) + 4 <= data.size()) {
        Entry e;
        std::memcpy(&e.key, &data[p], sizeof(Key));
        p += sizeof(Key);
        std::memcpy(&e.result, &data[p], 4);
        p += 4;
        std::memcpy(&e.touched, &data[p], 4);
        p += 4;
        std::memcpy(&e.metrics, &data[p], sizeof(GLYPHMETRICS));
        p += sizeof(GLYPHMETRICS);
        uint32_t n;
        std::memcpy(&n, &data[p], 4);
        p += 4;
        if (p + n > data.size()) break;
        e.data.assign(data.begin() + p, data.begin() + p + n);
        p += n;
        entries.emplace(mix(1469598103934665603ull, &e.key, sizeof(Key)), std::move(e));
    }
}

uint64_t font_epoch() {
    std::lock_guard<std::mutex> g(lock);
    if (!loaded) load_cache();
    return epoch;
}

void glyph_flush() {
    std::vector<uint8_t> out;
    {
        std::lock_guard<std::mutex> g(lock);
        for (const Entry *e : unsaved) {
            auto put = [&](const void *p, size_t n) { out.insert(out.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n); };
            put(&e->key, sizeof(Key));
            put(&e->result, 4);
            put(&e->touched, 4);
            put(&e->metrics, sizeof(GLYPHMETRICS));
            uint32_t n = uint32_t(e->data.size());
            put(&n, 4);
            put(e->data.data(), n);
        }
        unsaved.clear();
    }
    if (out.empty()) return;
    HANDLE f = CreateFileW(cache_path().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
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


static bool make_key(HDC dc, UINT ch, UINT format, const MAT2 *mat, bool with_buffer, Key &key) {
    std::memset(&key, 0, sizeof(key));
    HGDIOBJ font = GetCurrentObject(dc, OBJ_FONT);
    if (!font || GetObjectA(font, sizeof(LOGFONTA), &key.font) != sizeof(LOGFONTA)) {
        skip_font++;
        return false;
    }
    if (!mat) {
        skip_mat++;
        return false;
    }
    key.ch = ch;
    key.format = format;
    key.mat = *mat;
    key.map_mode = GetMapMode(dc);
    key.graphics_mode = GetGraphicsMode(dc);
    key.with_buffer = with_buffer;
    FontIdentity id{};
    bool known = font_ids.get(font, key.font, id, [dc](FontIdentity &probe) {
        probe.size = GetFontData(dc, 0, 0, nullptr, 0);
        return probe.size != GDI_ERROR && GetFontData(dc, 0x64616568, 8, &probe.check, 4) == 4;
    });
    if (!known) {
        skip_font++;
        return false;
    }
    key.font_size = id.size;
    key.font_check = id.check;
    if (key.graphics_mode != GM_COMPATIBLE) skip_mode++;
    return key.graphics_mode == GM_COMPATIBLE;
}

static DWORD glyph_cached(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    bool with_buffer = size != 0 && buffer != nullptr;
    Key key;
    if (!gm) skip_gm++;
    if (!gm || !make_key(dc, ch, format, mat, with_buffer, key)) return glyph_orig(dc, ch, format, gm, size, buffer, mat);
    uint64_t h = mix(1469598103934665603ull, &key, sizeof(Key));
    const Entry *hit = nullptr;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!loaded) load_cache();
        auto range = entries.equal_range(h);
        for (auto it = range.first; it != range.second; ++it)
            if (std::memcmp(&it->second.key, &key, sizeof(Key)) == 0) hit = &it->second;
    }
    if (hit && !verify && (!with_buffer || size >= hit->data.size())) {
        if (hit->touched) *gm = hit->metrics;
        if (with_buffer && !hit->data.empty()) std::memcpy(buffer, hit->data.data(), hit->data.size());
        hits++;
        return hit->result;
    }
    if (hit && !verify) {
        too_small++;
        static std::atomic<int> shown{0};
        if (shown++ < 3) fb_log(SPICE_SDK_LOG_LEVEL_MISC, "glyph: buffer %lu < cached %zu (format %u)", size, hit->data.size(), format);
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
    if (hit) {
        if (verify) {
            bool same = hit->touched == uint32_t(touched) && (!touched || std::memcmp(&hit->metrics, &probe, sizeof(GLYPHMETRICS)) == 0) &&
                        hit->result == r && hit->data.size() == stored &&
                        (!stored || std::memcmp(hit->data.data(), buffer, stored) == 0);
            (same ? verified : differed)++;
            if (!same)
                fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph cache verify: U+%04X differs (%ld so far) face '%s' h%ld w%ld fmt %x result %lu/%lu size %zu/%zu metrics %d", ch, differed.load(),
                       key.font.lfFaceName, key.font.lfHeight, key.font.lfWeight, key.format, hit->result, r, hit->data.size(), stored,
                       touched ? std::memcmp(&hit->metrics, &probe, sizeof(GLYPHMETRICS)) != 0 : -1);
        }
        return r;
    }
    misses++;
    splash_caching("font glyphs");
    Entry e;
    e.key = key;
    e.result = r;
    e.touched = touched;
    e.metrics = probe;
    if (stored) e.data.assign(static_cast<uint8_t *>(buffer), static_cast<uint8_t *>(buffer) + stored);
    std::lock_guard<std::mutex> g(lock);
    auto it = entries.emplace(h, std::move(e));
    unsaved.push_back(&it->second);
    return r;
}

static DWORD WINAPI glyph_hook(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    return glyph_cached(dc, ch, format, gm, size, buffer, mat);
}

static DWORD WINAPI glyph_hook_w(HDC dc, UINT ch, UINT format, LPGLYPHMETRICS gm, DWORD size, LPVOID buffer, const MAT2 *mat) {
    return glyph_cached(dc, ch, format | kWide, gm, size, buffer, mat);
}

static HANDLE WINAPI addfont_hook(PVOID data, DWORD size, PVOID reserved, DWORD *count) {
    {
        std::lock_guard<std::mutex> g(lock);
        if (data && !loaded) {
            epoch = mix(epoch, &size, sizeof(size));
            epoch = mix(epoch, data, size);
        }
    }
    HANDLE r = addfont_orig(data, size, reserved, count);
    font_ids.clear();
    return r;
}

static bool apply(const Module &game) {
    void **glyph = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineA");
    void **glyph_w = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineW");
    void **addfont = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    if (!glyph || !addfont) return hook("glyph cache", nullptr, nullptr, nullptr);
    dir = cache_dir();
    verify = GetFileAttributesW((dir + L"verify-glyph").c_str()) != INVALID_FILE_ATTRIBUTES;
    return patch_iat(addfont, reinterpret_cast<void *>(addfont_hook), reinterpret_cast<void **>(&addfont_orig)) &&
           patch_iat(glyph, reinterpret_cast<void *>(glyph_hook), reinterpret_cast<void **>(&glyph_real)) &&
           (!glyph_w || patch_iat(glyph_w, reinterpret_cast<void *>(glyph_hook_w), reinterpret_cast<void **>(&glyph_real_w)));
}

Fix fix_glyph() { return {"cache rendered glyph outlines between boots", apply}; }
