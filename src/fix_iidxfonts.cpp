#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstring>
#include <set>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"
#include "upload_queue.h"

namespace {

using WrappedFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
using CountedFn = HRESULT(WINAPI *)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

thread_local UploadQueue queue;
WrappedFn setup_fn, titles_fn;
bool verify;
std::atomic<long> holding{0};
std::atomic<size_t> draws{0};
void *counted_orig[128];

double now_ms() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

template <int Slot>
HRESULT WINAPI counted(void *dev, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
    if (holding.load()) draws++;
    return reinterpret_cast<CountedFn>(counted_orig[Slot])(dev, a, b, c, d, e, f, g, h);
}

template <int Slot>
void count_slot(void **vt) {
    DWORD old;
    if (!VirtualProtect(&vt[Slot], sizeof(void *), PAGE_READWRITE, &old)) return;
    counted_orig[Slot] = vt[Slot];
    vt[Slot] = reinterpret_cast<void *>(&counted<Slot>);
    VirtualProtect(&vt[Slot], sizeof(void *), old, &old);
}

void count_draws(IDirect3DDevice9 *dev) {
    static bool done = false;
    if (done) return;
    done = true;
    auto vt = *reinterpret_cast<void ***>(dev);
    count_slot<17>(vt);
    count_slot<41>(vt);
    count_slot<65>(vt);
    count_slot<81>(vt);
    count_slot<82>(vt);
    count_slot<83>(vt);
    count_slot<84>(vt);
}

HRESULT upload(IDirect3DDevice9 *dev, IDirect3DBaseTexture9 *src, IDirect3DBaseTexture9 *dst) {
    if (!queue.active() || !src || !dst) return dev->UpdateTexture(src, dst);
    if (queue.add(dev, src, dst)) {
        if (verify) count_draws(dev);
        src->AddRef();
        dst->AddRef();
        holding++;
    }
    return D3D_OK;
}

uint64_t scoped(WrappedFn fn, const char *what, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    double t0 = now_ms();
    size_t before = draws;
    queue.enter();
    uint64_t r = fn(a, b, c, d);
    if (!queue.leave()) return r;
    double t1 = now_ms();
    auto held = queue.take();
    for (auto &u : held) {
        auto src = static_cast<IDirect3DBaseTexture9 *>(u.src), dst = static_cast<IDirect3DBaseTexture9 *>(u.dst);
        static_cast<IDirect3DDevice9 *>(u.device)->UpdateTexture(src, dst);
        src->Release();
        dst->Release();
        holding--;
    }
    if (verify)
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "font uploads: %s took %.0f ms, %zu texture uploads sent together in %.1f ms, %zu draws while they were held", what, t1 - t0,
               held.size(), now_ms() - t1, size_t(draws) - before);
    else
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "font uploads: %s took %.0f ms, %zu texture uploads sent together in %.1f ms", what, t1 - t0, held.size(), now_ms() - t1);
    return r;
}

uint64_t setup(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return scoped(setup_fn, "font setup", a, b, c, d); }
uint64_t titles(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return scoped(titles_fn, "song titles", a, b, c, d); }

const uint8_t *entry_of(const uint8_t *p) {
    DWORD64 image = 0;
    const RUNTIME_FUNCTION *rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &image, nullptr);
    for (int i = 0; rf && i < 8; i++) {
        auto info = reinterpret_cast<const uint8_t *>(image + rf->UnwindData);
        if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) return reinterpret_cast<const uint8_t *>(image + rf->BeginAddress);
        rf = reinterpret_cast<const RUNTIME_FUNCTION *>(info + 4 + ((info[2] + 1) & ~1) * 2);
    }
    return nullptr;
}

bool reaches(const uint8_t *fn, const uint8_t *target, int depth, std::set<const uint8_t *> &seen) {
    if (fn == target) return true;
    if (depth == 0 || !seen.insert(fn).second) return false;
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (!function_of(fn, begin, len) || begin != fn) return false;
    for (size_t i = 0; i + 5 <= len; i++) {
        if (fn[i] != 0xE8) continue;
        auto t = rel32_target(fn + i, 1, 5);
        const uint8_t *b = nullptr;
        size_t n = 0;
        if (function_of(t, b, n) && b == t && reaches(t, target, depth - 1, seen)) return true;
    }
    return false;
}

std::vector<const uint8_t *> calls_to(const Module &game, const uint8_t *target) {
    std::vector<const uint8_t *> out;
    for (size_t i = 0; i + 5 <= game.text_size; i++)
        if (game.text[i] == 0xE8 && rel32_target(game.text + i, 1, 5) == target) out.push_back(game.text + i);
    return out;
}

bool apply(const Module &game) {
    const char *what = "font uploads";
    Pattern up, pair;
    parse_pattern("48 8B 45 ?? 4C 8B 40 10 48 8B 50 08 4C 3B C2 74 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 90 F8 00 00 00 85 C0 79", up);
    parse_pattern("E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 40 0F B6 CD E8 ?? ?? ?? ?? B0 01", pair);
    auto u = find_unique(game.text, game.text_size, up);
    auto p = find_unique(game.text, game.text_size, pair);
    if (!u || !p) return patch_bytes(what, nullptr, nullptr, 0);
    auto site = u + 27;
    auto upload_fn = entry_of(site);
    if (!upload_fn) return patch_bytes(what, nullptr, nullptr, 0);
    auto a = rel32_target(p, 1, 5), b = rel32_target(p + 17, 1, 5);
    std::set<const uint8_t *> seen_a, seen_b;
    if (!reaches(a, upload_fn, 3, seen_a) || !reaches(b, upload_fn, 4, seen_b)) return patch_bytes(what, nullptr, nullptr, 0);
    auto ca = calls_to(game, a), cb = calls_to(game, b);
    if (ca.empty() || cb.empty() || ca.size() > 4 || cb.size() > 4) return patch_bytes(what, nullptr, nullptr, 0);
    verify = !g_dry_run && GetFileAttributesW((cache_dir() + L"verify").c_str()) != INVALID_FILE_ATTRIBUTES;
    setup_fn = reinterpret_cast<WrappedFn>(const_cast<uint8_t *>(a));
    titles_fn = reinterpret_cast<WrappedFn>(const_cast<uint8_t *>(b));
    uint8_t call[6] = {0xE8, 0, 0, 0, 0, 0x90};
    if (!g_dry_run) {
        auto thunk = near_jump(site, reinterpret_cast<const void *>(&upload));
        if (!thunk) return patch_bytes(what, nullptr, nullptr, 0);
        auto disp = static_cast<int32_t>(thunk - (site + 5));
        std::memcpy(call + 1, &disp, 4);
    }
    bool ok = true;
    for (auto c : ca) ok = redirect_call(what, c, reinterpret_cast<const void *>(&setup)) && ok;
    for (auto c : cb) ok = redirect_call(what, c, reinterpret_cast<const void *>(&titles)) && ok;
    return patch_bytes(what, site, call, sizeof(call)) && ok;
}

}

Fix fix_iidxfonts() { return {"send font texture uploads together instead of waiting on each one", apply}; }
