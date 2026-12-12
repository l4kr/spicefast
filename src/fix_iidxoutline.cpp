#include <windows.h>

#include <cstring>
#include <vector>

#include "fixes.h"
#include "outline_pass.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

struct Region {
    uint32_t *base;
    int pitch, x0, y0, w, h, passes;
    uint32_t strength, color;
};

bool verify;
Region pending{};
std::vector<uint32_t> expected;
LONG calls, same, differ;
LONGLONG spent;

Region region_of(uint8_t *rbp, uint8_t *rsp, int32_t border) {
    Region r{};
    std::memcpy(&r.base, rbp - 0x50, sizeof(r.base));
    std::memcpy(&r.pitch, rbp - 0x58, 4);
    std::memcpy(&r.passes, rbp - 0x78, 4);
    std::memcpy(&r.strength, rbp - 0x74, 4);
    std::memcpy(&r.color, rbp - 0x64, 4);
    std::memcpy(&r.x0, rsp + 0x60, 4);
    std::memcpy(&r.y0, rsp + 0x68, 4);
    int32_t a, b;
    std::memcpy(&a, rsp + 0x70, 4);
    std::memcpy(&b, rsp + 0x74, 4);
    r.w = int(uint32_t(border) + uint32_t(a));
    r.h = int(uint32_t(border) + uint32_t(b));
    return r;
}

std::vector<uint32_t> copy_of(const Region &r) {
    std::vector<uint32_t> out(size_t(r.w) * r.h);
    int pitch4 = r.pitch / 4;
    for (int j = 0; j < r.h; j++) {
        const uint32_t *row = r.base + int64_t(int32_t(uint32_t(pitch4) * uint32_t(r.y0 + j))) + r.x0;
        std::memcpy(&out[size_t(j) * r.w], row, size_t(r.w) * 4);
    }
    return out;
}

bool __fastcall outline(uint8_t *rbp, uint8_t *rsp, int32_t border) {
    Region r = region_of(rbp, rsp, border);
    if (!r.base || r.w < 0 || r.h < 0 || r.passes <= 0 || r.pitch < r.w * 4) return false;
    InterlockedIncrement(&calls);
    if (verify) {
        expected = copy_of(r);
        outline_fast(expected.data(), r.w * 4, 0, 0, r.w, r.h, r.passes, r.strength, r.color);
        pending = r;
        return false;
    }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    outline_fast(r.base, r.pitch, r.x0, r.y0, r.w, r.h, r.passes, r.strength, r.color);
    QueryPerformanceCounter(&t1);
    spent += t1.QuadPart - t0.QuadPart;
    return true;
}

void __fastcall compare(uint8_t *, uint8_t *) {
    if (!pending.base) return;
    (copy_of(pending) == expected ? same : differ)++;
    pending = {};
}

void put(std::vector<uint8_t> &out, std::initializer_list<uint8_t> bytes) { out.insert(out.end(), bytes); }

void put32(std::vector<uint8_t> &out, int32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    out.insert(out.end(), b, b + 4);
}

void put64(std::vector<uint8_t> &out, uint64_t v) {
    uint8_t b[8];
    std::memcpy(b, &v, 8);
    out.insert(out.end(), b, b + 8);
}

void call_saving_xmm(std::vector<uint8_t> &s, const void *fn) {
    put(s, {0x48, 0x89, 0xE9, 0x48, 0x89, 0xE2});
    put(s, {0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00});
    for (uint8_t i = 0; i < 6; i++) put(s, {0xF3, 0x0F, 0x7F, uint8_t(0x44 | (i << 3)), 0x24, uint8_t(0x20 + 16 * i)});
    put(s, {0x48, 0xB8});
    put64(s, reinterpret_cast<uint64_t>(fn));
    put(s, {0xFF, 0xD0});
    for (uint8_t i = 0; i < 6; i++) put(s, {0xF3, 0x0F, 0x6F, uint8_t(0x44 | (i << 3)), 0x24, uint8_t(0x20 + 16 * i)});
    put(s, {0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00});
}

void jump_to(std::vector<uint8_t> &s, uint8_t *stub, const uint8_t *target, std::initializer_list<uint8_t> op) {
    put(s, op);
    put32(s, int32_t(target - (stub + s.size() + 4)));
}

bool install(const char *what, uint8_t *site, std::vector<uint8_t> &code, uint8_t *stub, size_t patch_len) {
    std::memcpy(stub, code.data(), code.size());
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());
    std::vector<uint8_t> jump(patch_len, 0x90);
    jump[0] = 0xE9;
    int32_t rel = int32_t(stub - (site + 5));
    std::memcpy(&jump[1], &rel, 4);
    return patch_bytes(what, site, jump.data(), jump.size());
}

bool between(const uint8_t *from, const uint8_t *to, const char *pattern) {
    Pattern p;
    parse_pattern(pattern, p);
    return find_all(from, size_t(to - from), p).size() == 1;
}

bool apply(const Module &game) {
    const char *what = "outline passes";
    Pattern entry_p, exit_p;
    parse_pattern("44 8B 5D 88 45 85 DB 0F 8E ?? ?? ?? ?? 41 8B DB 48 89 5D B8 EB 05 44 8B 64 24 60 43 8D 04 3E 45 8B E9", entry_p);
    parse_pattern("48 83 EB 01 48 89 5D B8 0F 85 ?? ?? ?? ?? 44 8B 5D 88 EB 04 8B 74 24 60", exit_p);
    auto entry = find_unique(game.text, game.text_size, entry_p);
    if (!entry || !in_text(game, entry, 0x400)) return patch_bytes(what, nullptr, nullptr, 0);
    auto exits = find_all(entry, 0x400, exit_p);
    if (exits.size() != 1) return patch_bytes(what, nullptr, nullptr, 0);
    auto exit = exits[0];
    if (!between(entry, exit, "8B 5C 24 70 41 8D 0C 1E 89 4C 24 64") || !between(entry, exit, "44 8B 5C 24 68") ||
        !between(entry, exit, "48 8B 7D B0") || !between(entry, exit, "0F AF 4D 8C") || !between(entry, exit, "0B 45 9C") ||
        !between(entry, exit, "43 81 24 88 FF 00 00 00") || !between(entry, exit, "B8 81 80 80 80"))
        return patch_bytes(what, nullptr, nullptr, 0);
    auto site = const_cast<uint8_t *>(entry);
    if (g_dry_run) return patch_bytes(what, site, nullptr, 0);
    const uint8_t *skip = rel32_target(entry + 7, 2, 6);
    const uint8_t *loop = entry + 0x1b;
    const uint8_t *after = exit + 0x18;
    verify = GetFileAttributesW((cache_dir() + L"verify-outline").c_str()) != INVALID_FILE_ATTRIBUTES;

    uint8_t *stub = near_alloc(site, 256);
    if (!stub) return patch_bytes(what, nullptr, nullptr, 0);
    std::vector<uint8_t> s;
    put(s, {0x44, 0x8B, 0x5D, 0x88, 0x45, 0x85, 0xDB});
    jump_to(s, stub, skip, {0x0F, 0x8E});
    put(s, {0x44, 0x3B, 0x64, 0x24, 0x60});
    size_t guard1 = s.size() + 2;
    put(s, {0x0F, 0x85, 0, 0, 0, 0});
    put(s, {0x44, 0x3B, 0x7C, 0x24, 0x74});
    size_t guard2 = s.size() + 2;
    put(s, {0x0F, 0x85, 0, 0, 0, 0});
    put(s, {0x45, 0x89, 0xF0});
    call_saving_xmm(s, reinterpret_cast<const void *>(&outline));
    put(s, {0x84, 0xC0});
    size_t handled = s.size() + 2;
    put(s, {0x0F, 0x84, 0, 0, 0, 0});
    put(s, {0x45, 0x31, 0xC9, 0x31, 0xDB, 0x48, 0x89, 0x5D, 0xB8, 0x44, 0x8B, 0x5D, 0x88, 0x44, 0x8B, 0x44, 0x24, 0x70, 0x8B, 0x74, 0x24, 0x60,
            0x44, 0x8B, 0x64, 0x24, 0x60, 0x47, 0x8D, 0x2C, 0x3E, 0x48, 0x8B, 0x7D, 0xB0});
    jump_to(s, stub, after, {0xE9});
    int32_t fallback = int32_t(s.size());
    for (size_t at : {guard1, guard2, handled}) {
        int32_t rel = fallback - int32_t(at + 4);
        std::memcpy(&s[at], &rel, 4);
    }
    put(s, {0x44, 0x8B, 0x5D, 0x88, 0x45, 0x31, 0xC9, 0x41, 0x8B, 0xDB, 0x48, 0x89, 0x5D, 0xB8});
    jump_to(s, stub, loop, {0xE9});
    if (s.size() > 256) return patch_bytes(what, nullptr, nullptr, 0);

    if (verify) {
        uint8_t *check = near_alloc(exit, 128);
        if (!check) return patch_bytes(what, nullptr, nullptr, 0);
        std::vector<uint8_t> c;
        call_saving_xmm(c, reinterpret_cast<const void *>(&compare));
        put(c, {0x44, 0x8B, 0x44, 0x24, 0x70, 0x45, 0x31, 0xC9, 0x44, 0x8B, 0x5D, 0x88});
        jump_to(c, check, after, {0xE9});
        if (!install("outline passes check", const_cast<uint8_t *>(exit) + 0x0e, c, check, 6)) return false;
    }
    return install(what, site, s, stub, 13);
}

}

void outline_report() {
    if (!calls) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    if (verify)
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "outline passes: %ld checked, %ld identical, %ld DIFFERED", calls, same, differ);
    else
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "outline passes: %ld done in %.0f ms", calls, spent * 1000.0 / f.QuadPart);
}

Fix fix_iidxoutline() { return {"faster outlines for text drawn into textures", apply}; }
