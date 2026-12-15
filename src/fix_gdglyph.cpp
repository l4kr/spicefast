#include <windows.h>
#include <d3d9.h>

#include <cstring>
#include <vector>

#include "fixes.h"
#include "prepared_memory.h"
#include "rect_copy.h"
#include "scan.h"
#include "spicesdk.h"

bool gd_booting();

namespace {

using LockFn = HRESULT(WINAPI *)(void *, UINT, D3DLOCKED_RECT *, const RECT *, DWORD);
using UnlockFn = HRESULT(WINAPI *)(void *, UINT);
using DescFn = HRESULT(WINAPI *)(void *, UINT, D3DSURFACE_DESC *);
using RegisterFn = uint64_t(__fastcall *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

constexpr int lock_slot = 19, unlock_slot = 20, desc_slot = 17;

RegisterFn register_orig = nullptr;
volatile LONG shadowing = 1, owed = 0;
bool verify = false;
int tries = 0;

using Atlas = ShadowAtlas;

constexpr size_t max_atlases = 4;
Atlas atlases[max_atlases];
size_t atlas_count = 0;
Atlas *active = nullptr;
DWORD owner = 0;
size_t batched = 0;
PreparedMemory ahead;
UINT ahead_w = 0;

uint8_t *take_ahead(UINT w, UINT h) {
    if (w != ahead_w) return nullptr;
    return ahead.take(size_t(w) * 4 * h);
}

void drop_ahead() { ahead.drop(); }

template <typename T>
T slot(void *texture, int i) {
    return reinterpret_cast<T>((*reinterpret_cast<void ***>(texture))[i]);
}

Atlas *find_atlas(void *texture) {
    for (size_t i = 0; i < atlas_count; i++)
        if (atlases[i].texture == texture) return &atlases[i];
    return nullptr;
}

Atlas *adopt(void *texture) {
    if (atlas_count == max_atlases || (owner && GetCurrentThreadId() != owner)) return nullptr;
    D3DSURFACE_DESC d{};
    if (FAILED(slot<DescFn>(texture, desc_slot)(texture, 0, &d))) return nullptr;
    if (d.Pool != D3DPOOL_DEFAULT || !(d.Usage & D3DUSAGE_DYNAMIC) || d.Format != D3DFMT_A8R8G8B8 || !d.Width || !d.Height) return nullptr;
    size_t pitch = size_t(d.Width) * 4;
    auto mem = take_ahead(d.Width, d.Height);
    if (!mem) mem = static_cast<uint8_t *>(VirtualAlloc(nullptr, pitch * d.Height, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!mem) return nullptr;
    static_cast<IUnknown *>(texture)->AddRef();
    Atlas &a = atlases[atlas_count];
    a.texture = texture;
    a.shadow = mem;
    a.pitch = pitch;
    a.w = d.Width;
    a.h = d.Height;
    owner = GetCurrentThreadId();
    MemoryBarrier();
    atlas_count++;
    return &a;
}

void flush_owned() {
    if (!atlas_count || active || GetCurrentThreadId() != owner) return;
    size_t stray = 0;
    size_t failed = send_atlases(
        atlases, atlas_count,
        [](void *texture, uint8_t *&bits, size_t &pitch) {
            D3DLOCKED_RECT real{};
            if (FAILED(slot<LockFn>(texture, lock_slot)(texture, 0, &real, nullptr, 0))) return false;
            bits = static_cast<uint8_t *>(real.pBits);
            pitch = size_t(real.Pitch);
            return true;
        },
        [](void *texture) { return SUCCEEDED(slot<UnlockFn>(texture, unlock_slot)(texture, 0)); });
    if (failed && ++tries < 120) return;
    size_t lost = 0, copied = 0, opened = 0;
    for (size_t i = 0; i < atlas_count; i++) {
        Atlas &a = atlases[i];
        if (a.sent) {
            opened++;
            copied += a.placed;
        } else {
            lost += a.pending.size();
        }
        if (verify) stray += pixels_outside(a.shadow, a.pitch, int(a.w), int(a.h), a.pending);
    }
    if (lost) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph images: the game's text texture could not be opened; %zu glyphs were not placed", lost);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "glyph images: %zu uploads sent as %zu, %zu placed%s", batched, opened, copied, verify ? (stray ? ", pixels outside the glyphs!" : ", verified") : "");
    if (stray) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "glyph images: %zu pixels drawn outside the glyphs", stray);
    for (size_t i = 0; i < atlas_count; i++) {
        Atlas &a = atlases[i];
        VirtualFree(a.shadow, 0, MEM_RELEASE);
        static_cast<IUnknown *>(a.texture)->Release();
        a = Atlas{};
    }
    atlas_count = 0;
    InterlockedExchange(&owed, 0);
}

HRESULT WINAPI glyph_lock(void *texture, UINT level, D3DLOCKED_RECT *out, const RECT *rect, DWORD flags) {
    if ((owed || !gd_booting()) && find_atlas(texture)) flush_owned();
    if (shadowing && gd_booting() && level == 0 && !rect && out && !active && (!owner || GetCurrentThreadId() == owner)) {
        Atlas *a = find_atlas(texture);
        if (!a) {
            a = adopt(texture);
            if (!a && !atlas_count) InterlockedExchange(&shadowing, 0);
        }
        if (a && shadowing) {
            out->Pitch = static_cast<INT>(a->pitch);
            out->pBits = a->shadow;
            active = a;
            return D3D_OK;
        }
    }
    return slot<LockFn>(texture, lock_slot)(texture, level, out, rect, flags);
}

HRESULT WINAPI glyph_unlock(void *texture, UINT level) {
    if (active && texture == active->texture && GetCurrentThreadId() == owner) {
        active = nullptr;
        batched++;
        return D3D_OK;
    }
    return slot<UnlockFn>(texture, unlock_slot)(texture, level);
}

uint64_t __fastcall glyph_placed(uint64_t a, uint64_t b, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t g, uint64_t i, uint64_t j, uint64_t k, uint64_t l) {
    if (active && GetCurrentThreadId() == owner) active->pending.push_back({int(x), int(y), int(w), int(h)});
    return register_orig(a, b, x, y, w, h, g, i, j, k, l);
}

bool prebake(const Module &game) {
    Pattern lock, unlock, place;
    parse_pattern("49 8B 4E 08 4C 8D 45 A0 45 33 C9 89 7C 24 20 33 D2 48 8B 01 FF 90 98 00 00 00 85 C0", lock);
    parse_pattern("33 D2 48 8B 4B 08 48 8B 01 FF 90 A0 00 00 00", unlock);
    parse_pattern("8B 95 ?? ?? 00 00 44 89 54 24 20 E8", place);
    auto l = find_unique(game.text, game.text_size, lock);
    auto u = find_unique(game.text, game.text_size, unlock);
    auto p = find_unique(game.text, game.text_size, place);
    if (!l || !u || !p || u < l || p < l || u - l > 0x1000 || p - l > 0x1000) return patch_bytes("prebaked glyph images", nullptr, nullptr, 0);
    if (rel32_target(p + 11, 1, 5) != reinterpret_cast<const uint8_t *>(register_orig)) return patch_bytes("prebaked glyph images", nullptr, nullptr, 0);
    return redirect_call("prebaked glyph images", p + 11, reinterpret_cast<const void *>(&glyph_placed)) &&
           redirect_call6("prebaked glyph images", u + 9, reinterpret_cast<const void *>(&glyph_unlock)) &&
           redirect_call6("prebaked glyph images", l + 20, reinterpret_cast<const void *>(&glyph_lock));
}

void memory_ahead(const Module &game) {
    Pattern size;
    parse_pattern("C7 81 ?? ?? 00 00 ?? ?? 00 00 48 8B F9 C7 81 ?? ?? 00 00 ?? ?? 00 00 45 33 C9 49 8B 06 BA", size);
    auto at = find_unique(game.text, game.text_size, size);
    if (!at || !in_text(game, at + 30, 4)) return;
    UINT w = *reinterpret_cast<const UINT *>(at + 6), h = *reinterpret_cast<const UINT *>(at + 19);
    if (!w || !h || w > 16384 || h > 16384 || *reinterpret_cast<const UINT *>(at + 30) != w) return;
    if (g_dry_run) {
        g_planned.emplace_back("glyph image memory ahead", at);
        return;
    }
    ahead_w = w;
    if (HANDLE t = ahead.start(size_t(w) * 4 * h)) CloseHandle(t);
}

bool apply(const Module &game) {
    Pattern lock, place, unlock;
    parse_pattern("45 33 F6 45 33 C9 49 8B 4D 08 33 D2 44 89 74 24 20 48 8B 01 FF 90 98 00 00 00 85 C0", lock);
    parse_pattern("44 89 74 24 38 44 89 74 24 30 89 74 24 28 89 7C 24 20 E8", place);
    parse_pattern("49 8B 4D 08 33 D2 48 8B 01 FF 90 A0 00 00 00 85 C0", unlock);
    auto l = find_unique(game.text, game.text_size, lock);
    const uint8_t *fn = nullptr, *p = nullptr, *u = nullptr;
    size_t len = 0;
    if (l && function_span(l, fn, len)) {
        p = find_unique(fn, len, place);
        u = find_unique(fn, len, unlock);
    }
    if (!l || !p || !u) {
        InterlockedExchange(&shadowing, 0);
        return patch_bytes("glyph image uploads", nullptr, nullptr, 0);
    }
    auto target = rel32_target(p + 18, 1, 5);
    if (!in_text(game, target, 1) || !is_entry(target)) {
        InterlockedExchange(&shadowing, 0);
        return patch_bytes("glyph image uploads", nullptr, nullptr, 0);
    }
    register_orig = reinterpret_cast<RegisterFn>(const_cast<uint8_t *>(target));
    verify = GetFileAttributesW((cache_dir() + L"verify-glyph-upload").c_str()) != INVALID_FILE_ATTRIBUTES;
    bool ok = redirect_call("glyph image uploads", p + 18, reinterpret_cast<const void *>(&glyph_placed)) &&
              redirect_call6("glyph image uploads", u + 9, reinterpret_cast<const void *>(&glyph_unlock)) && redirect_call6("glyph image uploads", l + 20, reinterpret_cast<const void *>(&glyph_lock));
    if (!ok) {
        InterlockedExchange(&shadowing, 0);
        return false;
    }
    if (prebake(game)) memory_ahead(game);
    return true;
}

}

void gd_glyph_flush() {
    InterlockedExchange(&shadowing, 0);
    InterlockedExchange(&owed, 1);
    flush_owned();
    drop_ahead();
}

void gd_glyph_service() {
    if (owed) flush_owned();
}

Fix fix_gdglyph() { return {"glyph images", apply}; }
