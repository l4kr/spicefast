#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "atlas_pack.h"
#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

using PackFn = int(__fastcall *)(void *self, int *out_x, int *out_y, int w, int h);

PackFn pack_orig;
uint32_t off_w = 0, off_h = 0, off_items = 0, off_count = 0;
bool verify = false;
std::mutex lock;
std::unordered_map<void *, AtlasPacker> packers;
std::atomic<long> calls{0}, verified{0}, differed{0};

int __fastcall pack_hook(void *self, int *out_x, int *out_y, int w, int h) {
    if (!self || !out_x || !out_y) return pack_orig(self, out_x, out_y, w, h);
    auto base = static_cast<const uint8_t *>(self);
    int tex_w = 0, tex_h = 0, count = 0;
    const AtlasItem *items = nullptr;
    std::memcpy(&tex_w, base + off_w, 4);
    std::memcpy(&tex_h, base + off_h, 4);
    std::memcpy(&items, base + off_items, sizeof(items));
    std::memcpy(&count, base + off_count, 4);
    if (tex_w <= 0 || tex_h <= 0 || count < 0 || (count > 0 && !items)) return pack_orig(self, out_x, out_y, w, h);

    int gx = 0, gy = 0, gr = 1;
    {
        std::lock_guard<std::mutex> g(lock);
        static thread_local void *last_self = nullptr;
        static thread_local AtlasPacker *last_packer = nullptr;
        AtlasPacker *pk = (self == last_self && last_packer) ? last_packer : &packers[self];
        last_self = self;
        last_packer = pk;
        gr = pk->pack(tex_w, tex_h, items, count, w, h, gx, gy);
    }
    calls++;
    if (verify) {
        int rx = -9999, ry = -9999;
        int rr = pack_orig(self, &rx, &ry, w, h);
        bool same = rr == gr && (rr != 0 || (rx == gx && ry == gy));
        (same ? verified : differed)++;
        if (!same)
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "atlas pack verify differed: n=%d req=%dx%d ref=(%d:%d,%d) got=(%d:%d,%d)",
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

bool apply(const Module &game) {
    const char *what = "fast glyph atlas packer";
    Pattern p;
    parse_pattern("4C 89 44 24 18 48 89 54 24 10 53 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 18 "
                  "8B 84 24 80 00 00 00 41 8D 59 01 4C 63 A9 ?? ?? 00 00 FF C0", p);
    auto fn = find_unique(game.text, game.text_size, p);
    if (!fn || !in_text(game, fn, 0x90)) return hook(what, nullptr, nullptr, nullptr);
    if (fn[0x3A] != 0x3B || fn[0x3B] != 0x99 || fn[0x46] != 0x3B || fn[0x47] != 0x81 ||
        fn[0x88] != 0x48 || fn[0x89] != 0x8B || fn[0x8A] != 0x81)
        return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&off_count, fn + 0x28, 4);
    std::memcpy(&off_w, fn + 0x3C, 4);
    std::memcpy(&off_h, fn + 0x48, 4);
    std::memcpy(&off_items, fn + 0x8B, 4);
    verify = GetFileAttributesW((cache_dir() + L"verify-pack").c_str()) != INVALID_FILE_ATTRIBUTES;
    return hook(what, fn, reinterpret_cast<void *>(pack_hook), reinterpret_cast<void **>(&pack_orig));
}

}

void atlas_pack_report() {
    if (calls.load() == 0) return;
    int reb = 0;
    {
        std::lock_guard<std::mutex> g(lock);
        for (auto &kv : packers) reb += kv.second.rebuilds();
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "atlas pack: %ld placements (%d rebuilds), %ld verified, %ld differed",
           calls.load(), reb, verified.load(), differed.load());
}

Fix fix_iidxpack() { return {"pack font atlas glyphs without quadratic scan", apply}; }
