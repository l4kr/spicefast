#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using FontInitFn = void(__fastcall *)();
using GroupLoadFn = uint64_t(__fastcall *)(int group, uint64_t a, uint64_t b, uint64_t c);
using ThreadCreateFn = int(__cdecl *)(int(__cdecl *)(void *), void *, int stack, int priority);
using PumpFn = int(__fastcall *)(void *state);

static FontInitFn font_orig;
static GroupLoadFn group_orig;
static ThreadCreateFn thread_create;
static PumpFn pump_main;
static std::atomic<DWORD> main_tid{0};
static thread_local int pump_depth = 0;

static void pump_once_guarded() {
    if (!pump_main || pump_depth > 0) return;
    DWORD mt = main_tid.load(std::memory_order_acquire);
    if (!mt || GetCurrentThreadId() != mt) return;
    pump_depth++;
    alignas(16) uint8_t state[16] = {};
    pump_main(state);
    pump_depth--;
}

static void wait_pumping(HANDLE event) {
    while (WaitForSingleObject(event, 1) == WAIT_TIMEOUT) pump_once_guarded();
}
static HANDLE font_done, preload_done;
static std::atomic<int> font_state{0}, preload_state{0};
static thread_local bool in_worker = false;
static std::vector<int> preload_groups;
static std::mutex learn_lock;
static std::vector<int> slow_groups;
static std::atomic<bool> learning{true};

double fb_uptime();

static std::wstring cache_file(const wchar_t *name) {
    return cache_dir() + name;
}

static int __cdecl font_worker(void *) {
    in_worker = true;
    double t0 = fb_uptime();
    font_orig();
    double t1 = fb_uptime();
    font_state = 2;
    SetEvent(font_done);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "fonts prepared alongside asset loading in %.3fs", t1 - t0);
    return 0;
}

static int __cdecl preload_worker(void *) {
    in_worker = true;
    double t0 = fb_uptime();
    for (int g : preload_groups) group_orig(g, 0, 0, 0);
    double t1 = fb_uptime();
    preload_state = 2;
    SetEvent(preload_done);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "loaded the title assets early, while the loader was idle, in %.3fs", t1 - t0);
    return 0;
}

static bool is_preloaded(int group) {
    for (int g : preload_groups)
        if (g == group) return true;
    return false;
}

static uint64_t __fastcall group_hook(int group, uint64_t a, uint64_t b, uint64_t c) {
    if (in_worker) return group_orig(group, a, b, c);
    if (main_tid.load(std::memory_order_relaxed) == 0) main_tid.store(GetCurrentThreadId(), std::memory_order_release);
    int expected = 0;
    if (group == 0 && font_state.compare_exchange_strong(expected, 1)) {
        sound_prefetch_start();
        propcache_prefetch_start();
        if (thread_create(font_worker, nullptr, 0x100000, 1) <= 0) {
            font_state = 3;
            SetEvent(font_done);
        }
    }
    if (preload_state != 0 && is_preloaded(group)) wait_pumping(preload_done);
    double t0 = fb_uptime();
    uint64_t r = group_orig(group, a, b, c);
    double took = fb_uptime() - t0;
    if (group != 0 && took >= 0.05 && learning) {
        std::lock_guard<std::mutex> g(learn_lock);
        bool known = false;
        for (int s : slow_groups) known |= s == group;
        if (!known) slow_groups.push_back(group);
    }
    expected = 0;
    if (group == 0) wave_preload_start();
    if (group == 0 && !preload_groups.empty() && preload_state.compare_exchange_strong(expected, 1)) {
        if (thread_create(preload_worker, nullptr, 0x100000, 1) <= 0) {
            preload_state = 3;
            SetEvent(preload_done);
        }
    }
    return r;
}

void sdvx_pump_main() {
    if (preload_state.load(std::memory_order_acquire) != 1) return;
    pump_once_guarded();
}

void group_preload_boot_finished() {
    std::lock_guard<std::mutex> g(learn_lock);
    learning = false;
    std::vector<int> next = slow_groups;
    for (int p : preload_groups) {
        bool known = false;
        for (int s : next) known |= s == p;
        if (!known) next.push_back(p);
    }
    if (next == preload_groups) return;
    auto path = cache_file(L"preload_groups.txt");
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"w")) {
        for (int n : next) fprintf(f, "%d\n", n);
        fclose(f);
    }
}

static void __fastcall font_hook() {
    if (!in_worker && font_state != 0) wait_pumping(font_done);
    font_orig();
}

static const uint8_t *find_group_load(const Module &game) {
    auto s = find_cstring(game, "/data/others/taboo");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    if (refs.size() != 1) return nullptr;
    for (auto p = refs[0] - 5; p > refs[0] - 0x200; p--) {
        if (p[-2] == 0x33 && p[-1] == 0xC9 && p[0] == 0xE8) {
            auto target = rel32_target(p, 1, 5);
            return in_text(game, target, 16) && is_entry(target) ? target : nullptr;
        }
    }
    return nullptr;
}

static const uint8_t *find_main_pump(const Module &game) {
    auto s = find_cstring(game, "GraphicUtility Timeout AddLoadBuff. %s");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    const uint8_t *begin;
    size_t len;
    if (refs.empty() || !function_of(refs[0], begin, len)) return nullptr;
    Pattern p;
    parse_pattern("0F 57 C0 F3 0F 7F 45 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90", p);
    auto at = find_unique(begin, len, p);
    if (!at || at[7] != at[11]) return nullptr;
    auto target = rel32_target(at + 12, 1, 5);
    return in_text(game, target, 16) && is_entry(target) ? target : nullptr;
}

static bool apply(const Module &game) {
    auto s = find_cstring(game, "%s nr_fonts=%d added.\n");
    auto refs = s ? find_rip_refs(game, s) : std::vector<const uint8_t *>{};
    const uint8_t *font = nullptr;
    size_t len;
    if (refs.size() != 1 || !function_of(refs[0], font, len) || !is_entry(font)) font = nullptr;
    auto group = find_group_load(game);
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    thread_create = reinterpret_cast<ThreadCreateFn>(avs ? GetProcAddress(avs, "XCgsqzn0000004") : nullptr);
    pump_main = reinterpret_cast<PumpFn>(const_cast<uint8_t *>(find_main_pump(game)));
    if (!font || !group || !pump_main || (!thread_create && !g_dry_run)) return hook("font init", nullptr, nullptr, nullptr);
    if (g_dry_run) g_planned.emplace_back("main pump", reinterpret_cast<const void *>(pump_main));
    font_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    preload_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto path = cache_file(L"preload_groups.txt");
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"r")) {
        int g;
        while (fscanf(f, "%d", &g) == 1)
            if (g > 0 && g < 16) preload_groups.push_back(g);
        fclose(f);
    }
    return hook("font init", font, reinterpret_cast<void *>(font_hook), reinterpret_cast<void **>(&font_orig)) &&
           hook("group load", group, reinterpret_cast<void *>(group_hook), reinterpret_cast<void **>(&group_orig));
}

Fix fix_fontasync() { return {"prepare fonts and the title assets while the loader would otherwise wait", apply}; }
