#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "fixes.h"
#include "gd_pack.h"
#include "scan.h"
#include "spicesdk.h"

bool gd_booting();

namespace {

using PackFn = int(__fastcall *)(void *self, int *out_x, int *out_y, int w, int h);

PackFn pack_orig;
uint32_t off_w = 0, off_h = 0, off_items = 0, off_count = 0;
bool verify = false;
std::mutex lock;
std::unordered_map<void *, GdPacker> packers;
std::atomic<long> calls{0}, verified{0}, differed{0};
std::atomic<int64_t> ticks{0};

int __fastcall pack_hook(void *self, int *out_x, int *out_y, int w, int h) {
    if (!gd_booting() || !self || !out_x || !out_y) return pack_orig(self, out_x, out_y, w, h);
    auto base = static_cast<const uint8_t *>(self);
    int tex_w = 0, tex_h = 0, count = 0;
    const AtlasItem *items = nullptr;
    std::memcpy(&tex_w, base + off_w, 4);
    std::memcpy(&tex_h, base + off_h, 4);
    std::memcpy(&items, base + off_items, sizeof(items));
    std::memcpy(&count, base + off_count, 4);
    if (tex_w - (w + 1) <= 0 || h < 0 || count < 0 || (count > 0 && !items)) return pack_orig(self, out_x, out_y, w, h);

    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    int gx = 0, gy = 0, gr = 1;
    {
        std::lock_guard<std::mutex> g(lock);
        gr = packers[self].pack(tex_w, tex_h, items, count, w, h, gx, gy);
    }
    QueryPerformanceCounter(&t1);
    ticks += t1.QuadPart - t0.QuadPart;
    calls++;
    if (verify) {
        int rx = -9999, ry = -9999;
        int rr = pack_orig(self, &rx, &ry, w, h);
        bool same = rr == gr && (rr != 0 || (rx == gx && ry == gy));
        (same ? verified : differed)++;
        if (!same)
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph atlas packer verify differed: n=%d req=%dx%d ref=(%d:%d,%d) got=(%d:%d,%d)",
                   count, w, h, rr, rx, ry, gr, gx, gy);
        if (rr == 0) {
            *out_x = rx;
            *out_y = ry;
        }
        return rr;
    }
    if (gr == 0) {
        *out_x = gx;
        *out_y = gy;
    }
    return gr;
}

bool offset_at(const uint8_t *fn, size_t len, const char *pattern, size_t at, uint32_t &out) {
    Pattern p;
    parse_pattern(pattern, p);
    auto hit = find_unique(fn, len, p);
    if (!hit) return false;
    std::memcpy(&out, hit + at, 4);
    return out > 0 && out < 0x100000;
}

bool apply(const Module &game) {
    const char *what = "glyph atlas packer";
    Pattern p;
    parse_pattern("4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 53 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 18 "
                  "44 8B 84 24 80 00 00 00 41 8D 51 01 8B A9 ?? ?? ?? ?? 41 FF C0 41 2B E8", p);
    auto fn = find_unique(game.text, game.text_size, p);
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (!fn || !function_span(fn, begin, len) || begin != fn) return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&off_h, fn + 0x2D, 4);
    if (!offset_at(fn, len, "44 8B 99 ?? ?? ?? ?? 45 33 C9 41 8B C3", 3, off_w) ||
        !offset_at(fn, len, "4C 63 A1 ?? ?? ?? ?? 0F 1F 40 00", 3, off_count) ||
        !offset_at(fn, len, "48 8B 89 ?? ?? ?? ?? 4A 8D 04 8D", 3, off_items) || off_w + 4 != off_h || off_items + 8 != off_count)
        return hook(what, nullptr, nullptr, nullptr);
    verify = GetFileAttributesW((cache_dir() + L"verify-pack").c_str()) != INVALID_FILE_ATTRIBUTES;
    return hook(what, fn, reinterpret_cast<void *>(pack_hook), reinterpret_cast<void **>(&pack_orig));
}

}

void gd_pack_report() {
    if (calls.load() == 0) return;
    int reb = 0;
    {
        std::lock_guard<std::mutex> g(lock);
        for (auto &kv : packers) reb += kv.second.rebuilds();
        packers.clear();
    }
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph atlas packer: %ld placements in %.1f ms (%d rebuilds), %ld verified, %ld differed", calls.load(),
           1000.0 * double(ticks.load()) / double(f.QuadPart), reb, verified.load(), differed.load());
}

Fix fix_gdpack() { return {"glyph atlas packer", apply}; }
