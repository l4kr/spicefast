#include <windows.h>

#include <atomic>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using CtorFn = void(__fastcall *)();
using AtexitFn = int(__cdecl *)(void (*)());
using ThreadCreateFn = int(__cdecl *)(int(__cdecl *)(void *), void *, int stack, int priority);

static CtorFn ctor_orig;
static AtexitFn atexit_orig;
static ThreadCreateFn thread_create;
static volatile long *guard = nullptr;
static const void *dtor = nullptr;
static std::atomic<int> state{0};
static std::atomic<bool> dtor_registered{false};
static HANDLE done = nullptr;
static thread_local bool in_worker = false;

static HANDLE online_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

void online_update_finished() { SetEvent(online_done); }

bool wait_online_update(unsigned ms) { return WaitForSingleObject(online_done, ms) == WAIT_OBJECT_0; }

static int __cdecl worker(void *) {
    in_worker = true;
    wait_online_update(3000);
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    ctor_orig();
    QueryPerformanceCounter(&b);
    _InterlockedOr(guard, 1);
    state = 2;
    SetEvent(done);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "mode data built in the background in %.3fs", double(b.QuadPart - a.QuadPart) / f.QuadPart);
    return 0;
}

static void __fastcall ctor_hook() {
    if (in_worker) return ctor_orig();
    int expected = 0;
    if (state.compare_exchange_strong(expected, 1)) {
        _InterlockedAnd(guard, ~1L);
        if (thread_create(worker, nullptr, 0x10000, 1) > 0) return;
        _InterlockedOr(guard, 1);
        state = 2;
        SetEvent(done);
        return ctor_orig();
    }
    if (state == 1) WaitForSingleObject(done, INFINITE);
    if (state == 2) return;
    ctor_orig();
}

static int __cdecl atexit_hook(void (*fn)()) {
    if (reinterpret_cast<const void *>(fn) == dtor && dtor_registered.exchange(true)) return 0;
    return atexit_orig(fn);
}

static bool apply(const Module &game) {
    Pattern p;
    parse_pattern("8B 05 ?? ?? ?? ?? A8 01 75 ?? 83 C8 01 89 05 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E8", p);
    auto sites = find_all(game.text, game.text_size, p);
    const uint8_t *g = nullptr, *ctor = nullptr, *d = nullptr, *reg = nullptr;
    std::vector<const uint8_t *> wave_fns;
    if (auto waves = find_cstring(game, "/data/sound/automa/waves/")) {
        for (auto ref : find_rip_refs(game, waves)) {
            const uint8_t *fb;
            size_t fl;
            if (function_of(ref, fb, fl)) wave_fns.push_back(fb);
        }
    }
    int count = 0;
    for (auto s : sites) {
        auto sg = rel32_target(s, 2, 6), sg2 = rel32_target(s + 13, 2, 6), sc = rel32_target(s + 19, 1, 5);
        auto sd = rel32_target(s + 24, 3, 7), sr = rel32_target(s + 31, 1, 5);
        if (sg != sg2 || wave_fns.empty()) continue;
        if (!g) {
            const uint8_t *begin;
            size_t len;
            if (!function_of(sc, begin, len) || begin != sc) continue;
            bool loads_waves = false;
            for (size_t i = 0; i + 5 <= len && !loads_waves; i++)
                if (begin[i] == 0xE8) {
                    auto t = rel32_target(begin + i, 1, 5);
                    for (auto fn : wave_fns) loads_waves |= t == fn;
                }
            if (!loads_waves) continue;
            g = sg, ctor = sc, d = sd, reg = sr;
        }
        if (sg == g && sc == ctor && sd == d && sr == reg) count++;
    }
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    thread_create = reinterpret_cast<ThreadCreateFn>(avs ? GetProcAddress(avs, "XCgsqzn0000004") : nullptr);
    if (!g || count < 5 || !thread_create || !is_entry(ctor) || !is_entry(reg)) return hook("background wave data", nullptr, nullptr, nullptr);
    guard = reinterpret_cast<volatile long *>(const_cast<uint8_t *>(g));
    dtor = d;
    done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return hook("wave atexit", reg, reinterpret_cast<void *>(atexit_hook), reinterpret_cast<void **>(&atexit_orig)) &&
           hook("background wave data", ctor, reinterpret_cast<void *>(ctor_hook), reinterpret_cast<void **>(&ctor_orig));
}

Fix fix_waveasync() { return {"build mode data in the background", apply}; }
