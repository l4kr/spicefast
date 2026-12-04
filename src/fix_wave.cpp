#include <windows.h>
#include <mutex>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using LoadFn = bool(__fastcall *)(void *cache, uint32_t id);
using ReadFn = void *(__fastcall *)(void *out, void *path, uint32_t flags, uint32_t size);

static LoadFn load_orig = nullptr;
static ReadFn read_orig = nullptr;
static std::mutex stats;
static int loads = 0, loaded = 0;
static double spent = 0;
static thread_local bool in_load = false;

static double now() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / f.QuadPart;
}

static void *__fastcall read_hook(void *out, void *path, uint32_t flags, uint32_t size) {
    double t0 = now();
    void *r = read_orig(out, path, flags, size);
    if (in_load) fb_log(SPICE_SDK_LOG_LEVEL_MISC, "wave read flags=%x size=%x in %.3fs", flags, size, now() - t0);
    return r;
}

static bool __fastcall load_hook(void *cache, uint32_t id) {
    double t0 = now();
    in_load = true;
    bool ok = load_orig(cache, id);
    in_load = false;
    double s = now() - t0;
    std::lock_guard<std::mutex> lock(stats);
    spent += s;
    loads++;
    if (ok) loaded++;
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "wave table %u %s in %.3fs (%d/%d, %.3fs total)", id, ok ? "loaded" : "failed", s, loaded, loads, spent);
    return ok;
}

static bool apply(const Module &game) {
    Pattern read;
    parse_pattern("41 B9 00 00 80 00 41 B8 17 00 00 00 48 8D 95 ?? ?? ?? ?? 48 8D 4D ?? E8", read);
    auto at = find_unique(game.text, game.text_size, read);
    const uint8_t *loader;
    size_t len;
    if (!at || !function_of(at, loader, len)) return hook("wave table timing", nullptr, nullptr, nullptr);
    auto wrapper = rel32_target(at + 23, 1, 5);
    if (!in_text(game, wrapper, 16)) return hook("wave table timing", nullptr, nullptr, nullptr);
    return hook("wave read timing", wrapper, reinterpret_cast<void *>(read_hook), reinterpret_cast<void **>(&read_orig)) &&
           hook("wave table timing", loader, reinterpret_cast<void *>(load_hook), reinterpret_cast<void **>(&load_orig));
}

Fix fix_wave() { return {"wave table load timing", apply}; }
