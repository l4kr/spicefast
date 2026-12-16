#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "fixes.h"
#include "dc_fonts.h"
#include "font_memo.h"
#include "hash_memo.h"
#include "glyph_store.h"
#include "spicesdk.h"

namespace {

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

using Store = GlyphStore<sizeof(Key), sizeof(GLYPHMETRICS)>;

static FontMemo font_ids;
static DcFonts dc_fonts;
using RemoveFontFn = BOOL(WINAPI *)(HANDLE);
static RemoveFontFn removefont_orig;

}

void glyph_fonts_changed() {
    font_ids.clear();
    dc_fonts.fonts_changed();
}

namespace {

using SelectFn = HGDIOBJ(WINAPI *)(HDC, HGDIOBJ);
using DeleteObjFn = BOOL(WINAPI *)(HGDIOBJ);
using DeleteDcFn = BOOL(WINAPI *)(HDC);
using CreateDcFn = HDC(WINAPI *)(HDC);
static SelectFn select_orig;
static DeleteObjFn delete_obj_orig;
static DeleteDcFn delete_dc_orig;
static CreateDcFn create_dc_orig;
static uint64_t mix(uint64_t h, const void *p, size_t n) { return fnv_mix(h, p, n); }

static uint64_t key_hash(const void *key) { return mix(1469598103934665603ull, key, sizeof(Key)); }

static Store entries(key_hash);

static std::wstring cache_path_for(uint64_t e) {
    wchar_t name[64];
    swprintf(name, 64, L"glyphs-%016llx.bin", static_cast<unsigned long long>(e));
    return dir + name;
}

static std::wstring cache_path() { return cache_path_for(epoch); }

static std::wstring last_epoch_path() { return dir + L"glyphs-last.txt"; }

static std::wstring font_hashes_path() { return dir + L"font-hashes.bin"; }

static MixMemo font_hashes;
static bool font_hashes_read = false;

static Store staged(key_hash);
static uint64_t staged_epoch = 0;
static HANDLE staged_ready = nullptr;
static bool epoch_noted = false;

static std::vector<uint8_t> read_file(const std::wstring &path, bool &known) {
    std::vector<uint8_t> data;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    known = f == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND;
    if (f == INVALID_HANDLE_VALUE) return data;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart < (1ll << 30)) {
        data.resize(size_t(size.QuadPart));
        DWORD got = 0;
        known = data.empty() || (ReadFile(f, data.data(), DWORD(data.size()), &got, nullptr) && got == data.size());
        if (!known) data.clear();
    }
    CloseHandle(f);
    return data;
}

static DWORD WINAPI preload(void *) {
    bool known = false;
    auto data = read_file(cache_path_for(staged_epoch), known);
    staged.adopt(std::move(data), known);
    SetEvent(staged_ready);
    return 0;
}

static void start_preload() {
    char text[32] = {};
    HANDLE f = CreateFileW(last_epoch_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD got = 0;
    BOOL ok = ReadFile(f, text, sizeof(text) - 1, &got, nullptr);
    CloseHandle(f);
    unsigned long long e = 0;
    if (!ok || sscanf_s(text, "%llx", &e) != 1 || !e) return;
    staged_epoch = e;
    staged_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!staged_ready) return;
    if (HANDLE t = CreateThread(nullptr, 0, preload, nullptr, 0, nullptr)) {
        CloseHandle(t);
    } else {
        CloseHandle(staged_ready);
        staged_ready = nullptr;
    }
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
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    bool adopted = false;
    if (staged_ready) {
        WaitForSingleObject(staged_ready, INFINITE);
        CloseHandle(staged_ready);
        staged_ready = nullptr;
        if (staged_epoch == epoch) {
            std::swap(entries, staged);
            adopted = true;
        }
        staged.adopt({});
    }
    if (!adopted) {
        bool known = false;
        auto data = read_file(cache_path(), known);
        entries.adopt(std::move(data), known);
    }
    QueryPerformanceCounter(&b);
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "glyph cache: %zu glyphs ready after %.1f ms on the game's thread%s", entries.count(), double(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart,
           adopted ? ", read ahead" : "");
}

}

void gd_cache_flush() {
    static std::mutex saving;
    std::lock_guard<std::mutex> s(saving);
    std::vector<uint8_t> out;
    size_t keep = 0;
    {
        std::lock_guard<std::mutex> g(lock);
        keep = entries.saved();
        out = entries.take_unsaved();
        if (loaded && !epoch_noted) {
            epoch_noted = true;
            char text[32];
            int n = snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(epoch));
            HANDLE f = CreateFileW(last_epoch_path().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD put = 0;
                WriteFile(f, text, DWORD(n), &put, nullptr);
                CloseHandle(f);
            }
        }
    }
    std::vector<uint8_t> hashes;
    {
        std::lock_guard<std::mutex> g(lock);
        if (font_hashes.dirty()) hashes = font_hashes.blob();
    }
    if (!hashes.empty()) {
        std::wstring tmp = font_hashes_path() + L".tmp";
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD put = 0;
            bool ok = WriteFile(f, hashes.data(), DWORD(hashes.size()), &put, nullptr) && put == hashes.size();
            CloseHandle(f);
            if (!ok || !MoveFileExW(tmp.c_str(), font_hashes_path().c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
        }
    }
    if (out.empty()) return;
    size_t end = append_records(cache_path().c_str(), keep, out);
    std::lock_guard<std::mutex> g(lock);
    entries.mark_saved(end);
}

void gd_cache_report() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph: %lld native calls, %ld uncached, %.3fs", native_calls.load(), uncached.load(), double(native_ticks.load()) / f.QuadPart);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph cache: %ld hits, %ld rendered, %ld verified, %ld differed; skipped gm %ld font %ld mat %ld mode %ld small %ld", hits.load(),
           misses.load(), verified.load(), differed.load(), skip_gm.load(), skip_font.load(), skip_mat.load(), skip_mode.load(), too_small.load());
}

namespace {

static bool make_key(HDC dc, UINT ch, UINT format, const MAT2 *mat, bool with_buffer, Key &key) {
    std::memset(&key, 0, sizeof(key));
    const void *seen = nullptr;
    FontFacts facts{};
    uint64_t generation = dc_fonts.generation();
    bool fast = dc_fonts.find(dc, seen, facts);
    HGDIOBJ font = fast ? HGDIOBJ(seen) : GetCurrentObject(dc, OBJ_FONT);
    if (fast) key.font = facts.lf;
    else if (!font || !read_logfont(font, key.font)) {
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
    FontIdentity id = facts.id;
    bool known = fast || font_ids.get(font, key.font, id, [dc](FontIdentity &probe) {
        probe.size = GetFontData(dc, 0, 0, nullptr, 0);
        return probe.size != GDI_ERROR && GetFontData(dc, 0x64616568, 8, &probe.check, 4) == 4;
    });
    if (!known || (!fast && dc_fonts.generation() != generation)) {
        skip_font++;
        return false;
    }
    if (!fast) dc_fonts.learn(dc, font, {key.font, id}, generation);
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
    uint64_t h = key_hash(&key);
    const uint8_t *hit = nullptr;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!loaded) load_cache();
        hit = entries.find(h, &key);
    }
    uint32_t hit_size = hit ? Store::size(hit) : 0;
    if (hit && !verify && (!with_buffer || size >= hit_size)) {
        if (Store::touched(hit)) std::memcpy(gm, Store::metrics(hit), sizeof(GLYPHMETRICS));
        if (with_buffer && hit_size) std::memcpy(buffer, Store::data(hit), hit_size);
        hits++;
        return Store::result(hit);
    }
    if (hit && !verify) {
        too_small++;
        static std::atomic<int> shown{0};
        if (shown++ < 3) fb_log(SPICE_SDK_LOG_LEVEL_MISC, "glyph: buffer %lu < cached %u (format %u)", size, hit_size, format);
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
            bool same = Store::touched(hit) == uint32_t(touched) && (!touched || std::memcmp(Store::metrics(hit), &probe, sizeof(GLYPHMETRICS)) == 0) &&
                        Store::result(hit) == r && hit_size == stored &&
                        (!stored || std::memcmp(Store::data(hit), buffer, stored) == 0);
            (same ? verified : differed)++;
            if (!same)
                fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph cache verify: U+%04X differs (%ld so far) face '%s' h%ld w%ld fmt %x result %u/%lu size %u/%zu metrics %d", ch, differed.load(),
                       key.font.lfFaceName, key.font.lfHeight, key.font.lfWeight, key.format, Store::result(hit), r, hit_size, stored,
                       touched ? std::memcmp(Store::metrics(hit), &probe, sizeof(GLYPHMETRICS)) != 0 : -1);
        }
        return r;
    }
    misses++;
    splash_caching("font glyphs");
    std::lock_guard<std::mutex> g(lock);
    if (!entries.find(h, &key)) entries.add(&key, r, touched, &probe, buffer, uint32_t(stored));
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
            if (!font_hashes_read) {
                font_hashes_read = true;
                bool known = false;
                font_hashes.adopt(read_file(font_hashes_path(), known));
            }
            epoch = mix(epoch, &size, sizeof(size));
            epoch = font_hashes.mix(epoch, data, size);
        }
    }
    HANDLE r = addfont_orig(data, size, reserved, count);
    glyph_fonts_changed();
    return r;
}

static BOOL WINAPI removefont_hook(HANDLE h) {
    BOOL r = removefont_orig(h);
    glyph_fonts_changed();
    return r;
}

static HGDIOBJ WINAPI select_hook(HDC dc, HGDIOBJ obj) {
    HGDIOBJ r = select_orig(dc, obj);
    if (r && r != HGDI_ERROR && obj && GetObjectType(obj) == OBJ_FONT) {
        LOGFONTA lf;
        if (read_logfont(obj, lf)) dc_fonts.selected(dc, obj, &lf);
        else dc_fonts.dc_deleted(dc);
    }
    return r;
}

static BOOL WINAPI delete_obj_hook(HGDIOBJ obj) {
    bool font = GetObjectType(obj) == OBJ_FONT;
    BOOL r = delete_obj_orig(obj);
    if (font) {
        DWORD e = GetLastError();
        dc_fonts.object_deleted(obj);
        font_ids.forget(obj);
        SetLastError(e);
    }
    return r;
}

static BOOL WINAPI delete_dc_hook(HDC dc) {
    dc_fonts.dc_deleted(dc);
    return delete_dc_orig(dc);
}

using GetDcFn = HDC(WINAPI *)(HWND);
using ReleaseDcFn = int(WINAPI *)(HWND, HDC);
using BeginPaintFn = HDC(WINAPI *)(HWND, LPPAINTSTRUCT);
using EndPaintFn = BOOL(WINAPI *)(HWND, const PAINTSTRUCT *);
static GetDcFn get_dc_orig;
static ReleaseDcFn release_dc_orig;
static BeginPaintFn begin_paint_orig;
static EndPaintFn end_paint_orig;

static HDC WINAPI get_dc_hook(HWND w) {
    HDC dc = get_dc_orig(w);
    if (dc) dc_fonts.dc_deleted(dc);
    return dc;
}

static int WINAPI release_dc_hook(HWND w, HDC dc) {
    dc_fonts.dc_deleted(dc);
    return release_dc_orig(w, dc);
}

static HDC WINAPI begin_paint_hook(HWND w, LPPAINTSTRUCT ps) {
    HDC dc = begin_paint_orig(w, ps);
    if (dc) dc_fonts.dc_deleted(dc);
    return dc;
}

static BOOL WINAPI end_paint_hook(HWND w, const PAINTSTRUCT *ps) {
    if (ps) dc_fonts.dc_deleted(ps->hdc);
    return end_paint_orig(w, ps);
}

static HDC WINAPI create_dc_hook(HDC like) {
    HDC dc = create_dc_orig(like);
    if (dc) dc_fonts.dc_deleted(dc);
    return dc;
}

static void track_fonts(const Module &game) {
    void **select = find_iat_slot(game, "GDI32.dll", "SelectObject");
    void **delete_obj = find_iat_slot(game, "GDI32.dll", "DeleteObject");
    void **create_dc = find_iat_slot(game, "GDI32.dll", "CreateCompatibleDC");
    void **delete_dc = find_iat_slot(game, "GDI32.dll", "DeleteDC");
    void **removefont = find_iat_slot(game, "GDI32.dll", "RemoveFontMemResourceEx");
    if (removefont && !patch_iat(removefont, reinterpret_cast<void *>(removefont_hook), reinterpret_cast<void **>(&removefont_orig))) return;
    struct Optional {
        const char *name;
        void *hook;
        void **orig;
    } more[] = {
        {"GetDC", reinterpret_cast<void *>(get_dc_hook), reinterpret_cast<void **>(&get_dc_orig)},
        {"ReleaseDC", reinterpret_cast<void *>(release_dc_hook), reinterpret_cast<void **>(&release_dc_orig)},
        {"BeginPaint", reinterpret_cast<void *>(begin_paint_hook), reinterpret_cast<void **>(&begin_paint_orig)},
        {"EndPaint", reinterpret_cast<void *>(end_paint_hook), reinterpret_cast<void **>(&end_paint_orig)},
    };
    for (auto &m : more) {
        void **slot = find_iat_slot(game, "USER32.dll", m.name);
        if (slot && !patch_iat(slot, m.hook, m.orig)) return;
    }
    if (!select || !delete_obj || !create_dc) return;
    if (delete_dc && !patch_iat(delete_dc, reinterpret_cast<void *>(delete_dc_hook), reinterpret_cast<void **>(&delete_dc_orig))) return;
    if (!patch_iat(delete_obj, reinterpret_cast<void *>(delete_obj_hook), reinterpret_cast<void **>(&delete_obj_orig))) return;
    if (!patch_iat(create_dc, reinterpret_cast<void *>(create_dc_hook), reinterpret_cast<void **>(&create_dc_orig))) return;
    patch_iat(select, reinterpret_cast<void *>(select_hook), reinterpret_cast<void **>(&select_orig));
}

static bool apply(const Module &game) {
    void **glyph = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineA");
    void **glyph_w = find_iat_slot(game, "GDI32.dll", "GetGlyphOutlineW");
    void **addfont = find_iat_slot(game, "GDI32.dll", "AddFontMemResourceEx");
    if (!glyph || !addfont) return hook("glyph cache", nullptr, nullptr, nullptr);
    dir = cache_dir();
    verify = GetFileAttributesW((dir + L"verify-glyph").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!g_dry_run && !fb_off("fonts")) start_preload();
    if (!patch_iat(addfont, reinterpret_cast<void *>(addfont_hook), reinterpret_cast<void **>(&addfont_orig)) ||
        !patch_iat(glyph, reinterpret_cast<void *>(glyph_hook), reinterpret_cast<void **>(&glyph_real)) ||
        (glyph_w && !patch_iat(glyph_w, reinterpret_cast<void *>(glyph_hook_w), reinterpret_cast<void **>(&glyph_real_w))))
        return false;
    track_fonts(game);
    return true;
}

}

Fix fix_gdcache() { return {"cache rendered glyph outlines between boots", apply}; }
