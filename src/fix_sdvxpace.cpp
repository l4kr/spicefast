#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "fixes.h"
#include "scan.h"
#include "splash_d3d.h"
#include "spicesdk.h"

namespace {

using PresentFrameFn = void(__fastcall *)(void *self);

PresentFrameFn present_orig = nullptr;
std::mutex pace_lock;
volatile int32_t *fps_target = nullptr;
int32_t saved_fps = 0;
bool seen_cover = false;
std::atomic<bool> booting{false};

void restore_locked() {
    if (fps_target && saved_fps > 0 && *fps_target == 0) *fps_target = saved_fps;
}

void __fastcall present_hook(void *self) {
    if (booting.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(pace_lock);
        if (booting.load(std::memory_order_relaxed) && fps_target) {
            if (splash_d3d_covering(0)) {
                seen_cover = true;
                int32_t cur = *fps_target;
                if (cur > 0) {
                    saved_fps = cur;
                    *fps_target = 0;
                }
            } else if (seen_cover) {
                booting.store(false, std::memory_order_release);
                splash_d3d_throttle_present(false);
                restore_locked();
            }
        }
    }
    present_orig(self);
}

bool apply(const Module &game) {
    const char *what = "sdvx boot frame cap";
    if (!g_dry_run && !sdvx_boot_end_hooked()) return hook(what, nullptr, nullptr, nullptr);
    Pattern p;
    parse_pattern("C7 05 ?? ?? ?? ?? ?? ?? ?? ?? 33 C0 48 89 05 ?? ?? ?? ?? 4C 89 3D ?? ?? ?? ?? 83 3D ?? ?? ?? ?? 00 74", p);
    auto hits = find_all(game.text, game.text_size, p);
    if (hits.size() != 2) return hook(what, nullptr, nullptr, nullptr);
    const uint8_t *t0 = rel32_target(hits[0] + 26, 2, 7);
    const uint8_t *t1 = rel32_target(hits[1] + 26, 2, 7);
    if (!t0 || t0 != t1) return hook(what, nullptr, nullptr, nullptr);
    const uint8_t *present_fn = nullptr;
    for (auto h : hits) {
        const uint8_t *fn = nullptr;
        size_t len = 0;
        if (!function_of(h, fn, len) || !is_entry(fn)) continue;
        if (size_t(h - fn) > 0x400) {
            if (present_fn && present_fn != fn) return hook(what, nullptr, nullptr, nullptr);
            present_fn = fn;
        }
    }
    if (!present_fn) return hook(what, nullptr, nullptr, nullptr);
    fps_target = reinterpret_cast<volatile int32_t *>(const_cast<uint8_t *>(t0));
    if (!hook(what, present_fn, reinterpret_cast<void *>(&present_hook), reinterpret_cast<void **>(&present_orig))) return false;
    if (!g_dry_run) {
        std::lock_guard<std::mutex> g(pace_lock);
        seen_cover = false;
        booting.store(true, std::memory_order_release);
        splash_d3d_throttle_present(true);
    }
    return true;
}

}

void sdvx_pace_stop() {
    std::lock_guard<std::mutex> g(pace_lock);
    if (!booting.exchange(false, std::memory_order_acq_rel)) return;
    splash_d3d_throttle_present(false);
    restore_locked();
}

Fix fix_sdvxpace() { return {"uncap boot frames behind the loading screen", apply}; }
