#include <windows.h>

#include <string>

#include "fixes.h"
#include "game_id.h"
#include "spicesdk.h"
#include "xrpc_cache.h"

bool iidx_title_detectable();

namespace {

using Request = int (*)(void *, uintptr_t, const char *, const char *const *, const void *, uintptr_t);
using Get = int (*)(void *, uintptr_t, void *, uintptr_t, const char *);
using Ctrl = int (*)(void *, uintptr_t, uintptr_t, uintptr_t);
using Destroy = void (*)(void *);
using Query = bool (*)(void *, uintptr_t, void *);

Request request_orig = nullptr;
Get get_orig = nullptr;
Ctrl ctrl_orig = nullptr;
Destroy destroy_orig = nullptr;
Query url_query = nullptr;
XrpcCache *cache = nullptr;

int real_request(void *h, uintptr_t m, const char *url, const char *const *hd, const void *b, uintptr_t n) { return request_orig(h, m, url, hd, b, n); }
int real_get(void *h, uintptr_t k, void *buf, uintptr_t size, const char *name) { return get_orig(h, k, buf, size, name); }
int real_ctrl(void *h, uintptr_t c, uintptr_t a, uintptr_t b) { return ctrl_orig(h, c, a, b); }
void real_destroy(void *h) { destroy_orig(h); }

bool real_origin(void *h, std::string &out) {
    void *url = h ? *reinterpret_cast<void **>(static_cast<uint8_t *>(h) + 8) : nullptr;
    const char *host = nullptr;
    uint16_t port = 0;
    if (!url || !url_query(url, 4, &host) || !host || !url_query(url, 3, &port)) return false;
    out = std::string(host) + ":" + std::to_string(port);
    return true;
}

int request_hook(void *h, uintptr_t m, const char *url, const char *const *hd, const void *b, uintptr_t n) { return cache->request(h, m, url, hd, b, n); }
int get_hook(void *h, uintptr_t k, void *buf, uintptr_t size, const char *name) { return cache->get(h, k, buf, size, name); }
int ctrl_hook(void *h, uintptr_t c, uintptr_t a, uintptr_t b) { return cache->ctrl(h, c, a, b); }
void destroy_hook(void *h) { cache->destroy(h); }

void on_miss() { splash_caching("server clear rates"); }

int (*avs_thread_create)(int (*)(void *), void *, int, int) = nullptr;

int spawn_avs(int (*fn)(void *), void *arg) { return avs_thread_create(fn, arg, 0x100000, 1); }

void on_refreshed(int saved, int tried) {
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "clear rates: %d of %d saved copies refreshed from the server for the next boot", saved, tried);
}

bool apply(const Module &) {
    const char *what = "server reply cache";
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    auto req = avs ? GetProcAddress(avs, "XCgsqzn000015e") : nullptr;
    auto get = avs ? GetProcAddress(avs, "XCgsqzn000015f") : nullptr;
    auto ctl = avs ? GetProcAddress(avs, "XCgsqzn0000160") : nullptr;
    auto des = avs ? GetProcAddress(avs, "XCgsqzn000015d") : nullptr;
    url_query = avs ? reinterpret_cast<Query>(GetProcAddress(avs, "XCgsqzn000014e")) : nullptr;
    auto thread_create = avs ? reinterpret_cast<int (*)(int (*)(void *), void *, int, int)>(GetProcAddress(avs, "XCgsqzn0000004")) : nullptr;
    if (!req || !get || !ctl || !des || !url_query || !thread_create) return hook(what, nullptr, nullptr, nullptr);
    if (!g_dry_run && !iidx_title_detectable()) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s: the title screen cannot be detected, so saved clear rates could never be refreshed; skipped", what);
        return false;
    }
    avs_thread_create = thread_create;
    if (!cache) {
        cache = new XrpcCache({real_request, real_get, real_ctrl, real_destroy, real_origin}, cache_dir() + L"xrpc\\", true);
        cache->on_miss = on_miss;
        cache->on_refreshed = on_refreshed;
        cache->spawn = spawn_avs;
    }
    return hook(what, des, reinterpret_cast<void *>(destroy_hook), reinterpret_cast<void **>(&destroy_orig)) &&
           hook(what, ctl, reinterpret_cast<void *>(ctrl_hook), reinterpret_cast<void **>(&ctrl_orig)) &&
           hook(what, get, reinterpret_cast<void *>(get_hook), reinterpret_cast<void **>(&get_orig)) &&
           hook(what, req, reinterpret_cast<void *>(request_hook), reinterpret_cast<void **>(&request_orig));
}

}

void xrpc_boot_finished() {
    if (!cache) return;
    int refreshing = cache->boot_finished();
    if (cache->replayed())
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "clear rates: %d request(s) answered from cache (server took %.1f s last time)", cache->replayed(),
               cache->saved_ms() / 1000.0);
    if (refreshing) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "clear rates: refreshing %d saved copies from the server in the background", refreshing);
    if (cache->missed()) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "clear rates: %d request(s) fetched from the server and saved for the next boot", cache->missed());
}

Fix fix_xrpccache() { return {"replay cached clear rates during boot", apply}; }
