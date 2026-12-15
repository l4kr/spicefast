#include <windows.h>
#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using UpdateFn = uintptr_t(__fastcall *)(uint8_t *self, uintptr_t flag, void *arg);
using GetUpdaterFn = void *(__fastcall *)();
using ReadyFn = bool(__fastcall *)(void *updater);
using StatusFn = int32_t(__cdecl *)(void *a, int32_t *downloading, void *c);

static UpdateFn update_orig = nullptr;
static StatusFn status_orig = nullptr;
static GetUpdaterFn get_updater = nullptr;
static ReadyFn server_data_ready = nullptr;
static uint32_t phase_offset = 0, frames_offset = 0;

static thread_local uint8_t *ticking = nullptr;
static thread_local bool injected = false;
static thread_local int32_t saved_frames = 0;
static bool logged = false;
static LONGLONG wait_start = 0;
static LARGE_INTEGER wait_freq{};

static int32_t __cdecl status_hook(void *a, int32_t *downloading, void *c) {
    int32_t ret = status_orig(a, downloading, c);
    if (ticking && injected && (!downloading || *downloading != 0)) {
        *reinterpret_cast<int32_t *>(ticking + frames_offset) = saved_frames;
        injected = false;
    }
    return ret;
}

static uintptr_t __fastcall update_hook(uint8_t *self, uintptr_t flag, void *arg) {
    auto frames = reinterpret_cast<int32_t *>(self + frames_offset);
    injected = false;
    if (*reinterpret_cast<int32_t *>(self + phase_offset) == 0) {
        if (server_data_ready(get_updater())) {
            saved_frames = *frames;
            *frames = 0x3FFFFFFF;
            injected = true;
        } else {
            if (!wait_freq.QuadPart) QueryPerformanceFrequency(&wait_freq);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (!wait_start) wait_start = now.QuadPart;
            int32_t paced = int32_t(double(now.QuadPart - wait_start) * 60.0 / double(wait_freq.QuadPart));
            if (*frames > paced) *frames = paced;
            Sleep(1);
        }
    } else {
        wait_start = 0;
    }
    ticking = self;
    uintptr_t ret = update_orig(self, flag, arg);
    ticking = nullptr;
    if (injected && !logged) {
        logged = true;
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "online update: server data ready, no download pending");
        online_update_finished();
    }
    injected = false;
    return ret;
}

static bool apply(const Module &game) {
    Pattern entry;
    parse_pattern("48 89 5C 24 10 55 56 57 48 83 EC 30 48 8B D9 49 8B F0 8B 89 ?? ?? 00 00 0F B6 EA 85 C9 0F 84", entry);
    auto fn = find_unique(game.text, game.text_size, entry);
    const uint8_t *begin;
    size_t span;
    if (!fn || !function_of(fn, begin, span) || begin != fn) return hook("online update", nullptr, nullptr, nullptr);
    std::memcpy(&phase_offset, fn + 20, 4);

    Pattern ready, status, frames, timeout;
    parse_pattern("E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? 84 C0 75", ready);
    parse_pattern("4C 8D 44 24 ?? 48 8D 54 24 ?? 48 8D 4C 24 ?? FF 15 ?? ?? ?? ?? 83 7C 24 ?? 00 74", status);
    parse_pattern("44 8B 83 ?? ?? 00 00 8B 05 ?? ?? ?? ?? 41 FF C0 44 89 83", frames);
    parse_pattern("44 3B C1 7E ?? 33 C9 FF 15 ?? ?? ?? ?? C7 83", timeout);
    auto r = find_all(fn, span, ready);
    auto s = find_all(fn, span, status);
    auto f = find_all(fn, span, frames);
    auto t = find_all(fn, span, timeout);
    if (r.size() != 1 || s.size() != 1 || f.size() != 1 || t.size() != 1 || s[0][9] != s[0][24] || f[0] > t[0] || s[0] > f[0]) {
        return hook("online update", nullptr, nullptr, nullptr);
    }
    auto slot = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(s[0] + 15, 2, 6)));
    if (!slot || find_iat_slot(game, "ess.dll", "ess_ea3_get_status") != slot) return hook("online update", nullptr, nullptr, nullptr);
    std::memcpy(&frames_offset, f[0] + 3, 4);
    uint32_t frames_store;
    std::memcpy(&frames_store, f[0] + 19, 4);
    if (frames_store != frames_offset) return hook("online update", nullptr, nullptr, nullptr);

    get_updater = reinterpret_cast<GetUpdaterFn>(const_cast<uint8_t *>(rel32_target(r[0], 1, 5)));
    server_data_ready = reinterpret_cast<ReadyFn>(const_cast<uint8_t *>(rel32_target(r[0] + 8, 1, 5)));
    if (!in_text(game, reinterpret_cast<const uint8_t *>(get_updater), 1) ||
        !in_text(game, reinterpret_cast<const uint8_t *>(server_data_ready), 1)) {
        return hook("online update", nullptr, nullptr, nullptr);
    }
    if (!patch_iat(slot, reinterpret_cast<void *>(status_hook), reinterpret_cast<void **>(&status_orig))) return false;
    return hook("online update", fn, reinterpret_cast<void *>(update_hook), reinterpret_cast<void **>(&update_orig));
}

Fix fix_online() { return {"leave online update once server data is in", apply}; }
