#include <windows.h>

#include <atomic>
#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "splash_d3d.h"
#include "spicesdk.h"

namespace {

using PresentFn = void(__fastcall *)();

PresentFn present_orig = nullptr;
std::atomic<bool> booting{false};
std::atomic<bool> paused{false};
std::atomic<bool> pre_check{true};
std::atomic<int> skipped_frames{0};
std::atomic<int> pre_check_skips{0};
LARGE_INTEGER freq{};
std::atomic<LONGLONG> last_present{0};
std::atomic<LONGLONG> last_step{0};

void __fastcall present_hook() {
    if (!booting.load(std::memory_order_acquire) || paused.load(std::memory_order_acquire)) {
        present_orig();
        return;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    LONGLONG lp = last_present.load(std::memory_order_acquire);
    if (lp != 0 && splash_d3d_covering(0) && double(now.QuadPart - lp) < double(freq.QuadPart) * 0.05) {
        if (pre_check.load(std::memory_order_acquire)) {
            int n = pre_check_skips.fetch_add(1, std::memory_order_relaxed);
            LONGLONG ls = last_step.load(std::memory_order_relaxed);
            if (n >= 120 && ls != 0) {
                double dt = double(now.QuadPart - ls) / double(freq.QuadPart);
                if (dt < 0.004) {
                    DWORD ms = DWORD((0.004 - dt) * 1000.0);
                    if (ms > 0) Sleep(ms);
                    else SwitchToThread();
                    QueryPerformanceCounter(&now);
                }
            }
        }
        last_step.store(now.QuadPart, std::memory_order_relaxed);
        skipped_frames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    present_orig();
    QueryPerformanceCounter(&now);
    last_present.store(now.QuadPart, std::memory_order_release);
    last_step.store(now.QuadPart, std::memory_order_relaxed);
}

bool apply(const Module &game) {
    const char *what = "iidx boot frame cap";
    void **sleep_slot = find_iat_slot(game, "KERNEL32.dll", "SleepEx");
    void **qpc_slot = find_iat_slot(game, "KERNEL32.dll", "QueryPerformanceCounter");
    if (!sleep_slot || !qpc_slot) return hook(what, nullptr, nullptr, nullptr);
    Pattern p;
    parse_pattern("0F 57 C0 66 0F 2F D8 76 0D F2 48 0F 2C CB 33 D2 FF 15 ?? ?? ?? ?? 48 8D 4D ?? FF 15 ?? ?? ?? ??", p);
    auto at = find_unique(game.text, game.text_size, p);
    if (!at) return hook(what, nullptr, nullptr, nullptr);
    if (rel32_target(at + 16, 2, 6) != reinterpret_cast<const uint8_t *>(sleep_slot)) return hook(what, nullptr, nullptr, nullptr);
    if (rel32_target(at + 26, 2, 6) != reinterpret_cast<const uint8_t *>(qpc_slot)) return hook(what, nullptr, nullptr, nullptr);
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (!function_of(at, fn, len) || !is_entry(fn)) return hook(what, nullptr, nullptr, nullptr);
    if (!g_dry_run && !iidx_pace_hooks_ready()) return false;
    QueryPerformanceFrequency(&freq);
    if (!hook(what, fn, reinterpret_cast<void *>(&present_hook), reinterpret_cast<void **>(&present_orig))) return false;
    if (!g_dry_run) {
        booting.store(true, std::memory_order_release);
        paused.store(false, std::memory_order_release);
        pre_check.store(true, std::memory_order_release);
        splash_d3d_throttle_present(true);
    }
    return true;
}

}

void iidx_pace_pause(bool pause) {
    bool was_paused = paused.exchange(pause, std::memory_order_acq_rel);
    if (!pause) pre_check.store(false, std::memory_order_release);
    if (booting.load(std::memory_order_acquire)) splash_d3d_throttle_present(!pause);
    if (!pause && was_paused) last_present.store(0, std::memory_order_release);
}

void iidx_pace_stop() {
    bool was = booting.exchange(false, std::memory_order_acq_rel);
    paused.store(false, std::memory_order_release);
    pre_check.store(false, std::memory_order_release);
    splash_d3d_throttle_present(false);
    if (was) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot frame cap: skipped %d paced frames during boot", skipped_frames.load());
}

Fix fix_iidxpace() { return {"uncap boot frames outside monitor check", apply}; }
