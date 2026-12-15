#include <windows.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using LoadFn = bool(__fastcall *)(void *cache, uint32_t id);
using ReadFn = void *(__fastcall *)(void *out, void *path, uint32_t flags, uint32_t size);
using WaveMgrFn = void *(__fastcall *)();
using WaveEnsureFn = void *(__fastcall *)(void *mgr, uint32_t id);
using WaveSv7Fn = void(__fastcall *)(void *mgr);
using ThreadCreateFn = int(__cdecl *)(int(__cdecl *)(void *), void *, int stack, int priority);

static LoadFn load_orig = nullptr;
static ReadFn read_orig = nullptr;
static WaveMgrFn get_wave_mgr = nullptr;
static WaveEnsureFn wave_ensure = nullptr;
static WaveSv7Fn sv7_orig = nullptr;
static ThreadCreateFn avs_thread_create = nullptr;
static volatile uint8_t *keep_map1_flag = nullptr;
static void *preloaded_mgr = nullptr;
static HANDLE preload_done = nullptr;
static std::atomic<int> preload_state{0};
static std::atomic<bool> preload_ok{false};
static std::atomic<bool> preload_consumed{false};
static std::mutex stats;
static int loads = 0, loaded = 0;
static double spent = 0;
static thread_local bool in_load = false;
static thread_local int worker_ok_count = 0;

double fb_uptime();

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
    if (ok) worker_ok_count++;
    double s = now() - t0;
    int cur_loaded = 0, cur_loads = 0;
    double cur_spent = 0;
    {
        std::lock_guard<std::mutex> lock(stats);
        spent += s;
        loads++;
        if (ok) loaded++;
        cur_loaded = loaded;
        cur_loads = loads;
        cur_spent = spent;
    }
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "wave table %u %s in %.3fs (%d/%d, %.3fs total)", id, ok ? "loaded" : "failed", s, cur_loaded, cur_loads, cur_spent);
    return ok;
}

static int __cdecl wave_preload_worker(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    double t0 = now();
    worker_ok_count = 0;
    wave_ensure(preloaded_mgr, 12);
    wave_ensure(preloaded_mgr, 25);
    bool ok = worker_ok_count == 2;
    preload_ok.store(ok, std::memory_order_release);
    preload_state.store(2, std::memory_order_release);
    SetEvent(preload_done);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "wave tables preloaded in background (%s) in %.3fs", ok ? "ok" : "partial", now() - t0);
    return 0;
}

void wave_preload_start() {
    if (!get_wave_mgr || !wave_ensure || !avs_thread_create || !keep_map1_flag || !preload_done) return;
    int expected = 0;
    if (!preload_state.compare_exchange_strong(expected, 1)) return;
    preloaded_mgr = get_wave_mgr();
    if (!preloaded_mgr || avs_thread_create(wave_preload_worker, nullptr, 0x100000, 1) <= 0) {
        preload_state.store(3, std::memory_order_release);
        SetEvent(preload_done);
    }
}

static void __fastcall sv7_hook(void *mgr) {
    bool use_preloaded = false;
    if (preload_state.load(std::memory_order_acquire) != 0 && !preload_consumed.exchange(true)) {
        if (preload_done) {
            while (WaitForSingleObject(preload_done, 1) == WAIT_TIMEOUT) sdvx_pump_main();
        }
        use_preloaded = preload_ok.load(std::memory_order_acquire) && mgr == preloaded_mgr;
    }
    if (use_preloaded && keep_map1_flag) *keep_map1_flag = 1;
    sv7_orig(mgr);
    if (keep_map1_flag) *keep_map1_flag = 0;
}

static bool install_preload(const Module &game, const uint8_t *loader) {
    std::vector<const uint8_t *> ensure_candidates;
    for (size_t i = 0; i + 5 <= game.text_size; i++) {
        if (game.text[i] != 0xE8) continue;
        if (rel32_target(game.text + i, 1, 5) != loader) continue;
        const uint8_t *fn;
        size_t flen;
        if (function_of(game.text + i, fn, flen) && is_entry(fn)) ensure_candidates.push_back(fn);
    }
    const uint8_t *ensure_fn = nullptr, *sv7_fn = nullptr;
    size_t sv7_len = 0;
    Pattern call12;
    parse_pattern("BA 0C 00 00 00 49 8B CE E8", call12);
    for (auto hit : find_all(game.text, game.text_size, call12)) {
        if (hit + 13 > game.text + game.text_size) continue;
        auto target = rel32_target(hit + 8, 1, 5);
        for (auto cand : ensure_candidates) {
            if (target != cand) continue;
            const uint8_t *fn;
            size_t flen;
            if (function_of(hit, fn, flen) && is_entry(fn)) {
                if (sv7_fn && sv7_fn != fn) return false;
                ensure_fn = cand;
                sv7_fn = fn;
                sv7_len = flen;
            }
        }
    }
    if (!ensure_fn || !sv7_fn) return false;

    Pattern clear_pat;
    parse_pattern("49 8B 5E 18 48 8B 53 08 49 8D 4E 18 E8 ?? ?? ?? ?? 49 8B 46 18 48 89 58 08 49 8B 46 18 48 89 18 49 8B 46 18 48 89 58 10 33 ED 49 89 6E 20", clear_pat);
    auto clear_start = find_unique(sv7_fn, sv7_len, clear_pat);
    if (!clear_start) return false;
    auto clear_end = clear_start + clear_pat.bytes.size();

    const uint8_t *mgr_fn = nullptr;
    Pattern caller_pat;
    parse_pattern("E8 ?? ?? ?? ?? 48 8B C8 E8", caller_pat);
    for (auto hit : find_all(game.text, game.text_size, caller_pat)) {
        if (hit + 13 > game.text + game.text_size) continue;
        if (rel32_target(hit + 8, 1, 5) != sv7_fn) continue;
        auto t = rel32_target(hit, 1, 5);
        if (in_text(game, t, 16) && is_entry(t)) {
            if (mgr_fn && mgr_fn != t) return false;
            mgr_fn = t;
        }
    }
    if (!mgr_fn) return false;

    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    avs_thread_create = reinterpret_cast<ThreadCreateFn>(avs ? GetProcAddress(avs, "XCgsqzn0000004") : nullptr);
    if (!avs_thread_create && !g_dry_run) return false;

    if (g_dry_run) {
        g_planned.emplace_back("wave sv7 update", sv7_fn);
        g_planned.emplace_back("wave clear skip", clear_start);
        return true;
    }

    uint8_t *stub = near_alloc(clear_start, 64);
    if (!stub) return false;
    auto fits = [](int64_t d) { return d >= INT32_MIN && d <= INT32_MAX; };
    uint8_t *flag_addr = stub + 48;
    int64_t r_cmp = flag_addr - (stub + 7);
    int64_t r_mov = flag_addr - (stub + 16);
    int64_t r_skip = clear_end - (stub + 23);
    int64_t r_cont = (clear_start + 8) - (stub + 36);
    int64_t r_entry = stub - (clear_start + 5);
    if (!fits(r_cmp) || !fits(r_mov) || !fits(r_skip) || !fits(r_cont) || !fits(r_entry)) return false;
    std::memset(stub, 0, 64);
    int32_t d_cmp = static_cast<int32_t>(r_cmp);
    int32_t d_mov = static_cast<int32_t>(r_mov);
    int32_t d_skip = static_cast<int32_t>(r_skip);
    int32_t d_cont = static_cast<int32_t>(r_cont);
    uint8_t code[36] = {
        0x80, 0x3D, 0, 0, 0, 0, 0x00,
        0x74, 0x0E,
        0xC6, 0x05, 0, 0, 0, 0, 0x00,
        0x33, 0xED,
        0xE9, 0, 0, 0, 0,
        0x49, 0x8B, 0x5E, 0x18,
        0x48, 0x8B, 0x53, 0x08,
        0xE9, 0, 0, 0, 0,
    };
    std::memcpy(code + 2, &d_cmp, 4);
    std::memcpy(code + 11, &d_mov, 4);
    std::memcpy(code + 19, &d_skip, 4);
    std::memcpy(code + 32, &d_cont, 4);
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, 64);

    uint8_t jmp[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    int32_t d_entry = static_cast<int32_t>(r_entry);
    std::memcpy(jmp + 1, &d_entry, 4);

    if (!hook("wave sv7 update", sv7_fn, reinterpret_cast<void *>(sv7_hook), reinterpret_cast<void **>(&sv7_orig))) return false;
    if (!patch_bytes("wave clear skip", clear_start, jmp, sizeof(jmp))) return false;

    keep_map1_flag = flag_addr;
    get_wave_mgr = reinterpret_cast<WaveMgrFn>(const_cast<uint8_t *>(mgr_fn));
    wave_ensure = reinterpret_cast<WaveEnsureFn>(const_cast<uint8_t *>(ensure_fn));
    preload_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return true;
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
    install_preload(game, loader);
    return hook("wave read timing", wrapper, reinterpret_cast<void *>(read_hook), reinterpret_cast<void **>(&read_orig)) &&
           hook("wave table timing", loader, reinterpret_cast<void *>(load_hook), reinterpret_cast<void **>(&load_orig));
}

Fix fix_wave() { return {"wave table load timing", apply}; }
