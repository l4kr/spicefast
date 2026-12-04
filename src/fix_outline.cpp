#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

struct Canvas {
    HDC dc;
    void *selected;
    uint8_t *bits;
    int w, h;
};

using RenderFn = bool(__fastcall *)(Canvas *, HFONT, uint32_t, int, void *, int *);

static RenderFn render_orig;
static std::mutex lock;
static bool loaded = false, verify = false;
static std::wstring path;
static std::atomic<long> hits{0}, rendered{0}, verified{0}, differed{0};

#pragma pack(push, 1)
struct Key {
    LOGFONTA font;
    uint32_t ch;
    int outline, w, h;
};
#pragma pack(pop)

struct Entry {
    int w4, h4;
    std::vector<uint8_t> pixels;
};

static std::unordered_map<std::string, Entry> entries;
static std::vector<std::pair<std::string, const Entry *>> unsaved;

static std::string key_bytes(const Key &k) { return std::string(reinterpret_cast<const char *>(&k), sizeof(k)); }

static void load() {
    loaded = true;
    wchar_t name[64];
    swprintf(name, 64, L"outlines-%016llx.bin", static_cast<unsigned long long>(font_epoch()));
    path += name;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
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
    while (p + sizeof(Key) + 8 <= data.size()) {
        std::string k(reinterpret_cast<const char *>(&data[p]), sizeof(Key));
        p += sizeof(Key);
        Entry e;
        std::memcpy(&e.w4, &data[p], 4);
        std::memcpy(&e.h4, &data[p + 4], 4);
        p += 8;
        size_t n = size_t(e.w4) * e.h4 * 4;
        if (e.w4 < 0 || e.h4 < 0 || p + n > data.size()) break;
        e.pixels.assign(data.begin() + p, data.begin() + p + n);
        p += n;
        entries[k] = std::move(e);
    }
}

void outline_flush() {
    std::vector<uint8_t> out;
    {
        std::lock_guard<std::mutex> g(lock);
        for (auto &u : unsaved) {
            out.insert(out.end(), u.first.begin(), u.first.end());
            out.insert(out.end(), reinterpret_cast<const uint8_t *>(&u.second->w4), reinterpret_cast<const uint8_t *>(&u.second->w4) + 4);
            out.insert(out.end(), reinterpret_cast<const uint8_t *>(&u.second->h4), reinterpret_cast<const uint8_t *>(&u.second->h4) + 4);
            out.insert(out.end(), u.second->pixels.begin(), u.second->pixels.end());
        }
        unsaved.clear();
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "outline cache: %ld hits, %ld rendered, %ld verified, %ld differed", hits.load(), rendered.load(),
           verified.load(), differed.load());
    if (out.empty() || path.empty()) return;
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, out.data(), DWORD(out.size()), &put, nullptr);
    CloseHandle(f);
}

static std::vector<uint8_t> region(const Canvas *c, int w4, int h4) {
    std::vector<uint8_t> px(size_t(w4) * h4 * 4);
    for (int y = 0; y < h4; y++) std::memcpy(&px[size_t(y) * w4 * 4], c->bits + size_t(y) * c->w * 4, size_t(w4) * 4);
    return px;
}

static bool __fastcall render_hook(Canvas *c, HFONT font, uint32_t ch, int outline, void *extra, int *out) {
    Key k{};
    if (!c || !c->bits || !font || !out || c->w <= 0 || c->h <= 0 || GetObjectA(font, sizeof(LOGFONTA), &k.font) != sizeof(LOGFONTA))
        return render_orig(c, font, ch, outline, extra, out);
    k.ch = ch;
    k.outline = outline;
    k.w = c->w;
    k.h = c->h;
    std::string kb = key_bytes(k);
    const Entry *hit = nullptr;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!loaded) load();
        auto it = entries.find(kb);
        if (it != entries.end()) hit = &it->second;
    }
    if (hit && !verify && hit->w4 <= c->w && hit->h4 <= c->h) {
        std::memset(c->bits, 0, size_t(c->w) * c->h * 4);
        for (int y = 0; y < hit->h4; y++)
            std::memcpy(c->bits + size_t(y) * c->w * 4, &hit->pixels[size_t(y) * hit->w4 * 4], size_t(hit->w4) * 4);
        out[0] = hit->w4;
        out[1] = hit->h4;
        hits++;
        return true;
    }
    if (!hit) splash_caching("outlined text");
    bool r = render_orig(c, font, ch, outline, extra, out);
    if (!r || out[0] < 0 || out[1] < 0 || out[0] > c->w || out[1] > c->h) return r;
    auto px = region(c, out[0], out[1]);
    if (hit) {
        bool same = hit->w4 == out[0] && hit->h4 == out[1] && hit->pixels == px;
        (same ? verified : differed)++;
        if (!same) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "outline cache verify: differs (%ld so far)", differed.load());
        return r;
    }
    rendered++;
    std::lock_guard<std::mutex> g(lock);
    auto &e = entries[kb];
    e = {out[0], out[1], std::move(px)};
    unsaved.push_back({kb, &e});
    return r;
}

static bool apply(const Module &game) {
    Pattern p;
    parse_pattern("44 8B 8C 24 ?? ?? ?? ?? 48 8D 44 24 ?? 44 8B 84 24 ?? ?? ?? ?? 48 8B 49 08 48 89 44 24 28 E8 ?? ?? ?? ?? 48 8B 47 08", p);
    auto at = find_unique(game.text, game.text_size, p);
    auto target = at ? rel32_target(at + 30, 1, 5) : nullptr;
    wchar_t *local = nullptr;
    if (!target || !is_entry(target) || FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)))
        return hook("outline glyphs", nullptr, nullptr, nullptr);
    path = std::wstring(local) + L"\\spicefast\\cache\\";
    CoTaskMemFree(local);
    verify = GetFileAttributesW((path + L"verify-glyph").c_str()) != INVALID_FILE_ATTRIBUTES;
    return hook("outline glyphs", target, reinterpret_cast<void *>(render_hook), reinterpret_cast<void **>(&render_orig));
}

Fix fix_outline() { return {"cache outlined font glyphs between boots", apply}; }
