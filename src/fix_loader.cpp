#include <windows.h>
#include <timeapi.h>

#include <atomic>
#include <cstring>

#include "fixes.h"
#include "mfcache.h"
#include "scan.h"
#include "spicesdk.h"

using ReadyFn = void(__fastcall *)(void *scene);

static ReadyFn ready_orig = nullptr;
static volatile uint8_t *booting = nullptr;
static uint8_t ready_offset = 0;
static std::atomic<bool> boot_end_installed{false};
static std::atomic<bool> timer_active{false};
static std::atomic<bool> loader_cleanup_done{false};

bool sdvx_boot_end_hooked() { return boot_end_installed.load(std::memory_order_acquire); }

static bool end_loader_boot_once() {
    if (loader_cleanup_done.exchange(true, std::memory_order_acq_rel)) return false;
    if (booting) *booting = 0;
    if (timer_active.exchange(false, std::memory_order_acq_rel)) timeEndPeriod(1);
    mfcache_boot_finished();
    return true;
}

void sdvx_loader_boot_abort() {
    boot_end_installed.store(false, std::memory_order_release);
    if (booting) *booting = 0;
    end_loader_boot_once();
}

static void __fastcall ready_hook(void *scene) {
    ready_orig(scene);
    if (booting && *booting && *reinterpret_cast<int *>(static_cast<uint8_t *>(scene) + ready_offset) == 4) {
        if (!end_loader_boot_once()) return;
        sdvx_pace_stop();
        splash_finish();
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot finished, asset loading back to its normal pace");
        boot_files_finished();
        read_ahead_finished();
        fonts_finished();
        sound_boot_finished();
        propcache_boot_finished();
        lz_report();
        adpcm_report();
        lz_prefetch_boot_finished();
        group_preload_boot_finished();
        online_update_finished();
        waveasync_boot_finished();
        glyph_report();
        glyph_flush();
        outline_flush();
        trace_flush();
    }
}

static uint8_t *stub_for(const uint8_t *call, const uint8_t *code, size_t len, size_t flag_at, size_t orig_at) {
    auto mem = near_alloc(call, 24 + len);
    if (!mem) return nullptr;
    auto stub = mem + 16;
    auto slot = reinterpret_cast<void *const *>(rel32_target(call, 2, 6));
    void *original = *slot;
    int64_t f_delta = const_cast<const uint8_t *>(booting) - (stub + flag_at + 5);
    int64_t o_delta = (mem + 8) - (stub + orig_at + 4);
    if (f_delta < INT32_MIN || f_delta > INT32_MAX || o_delta < INT32_MIN || o_delta > INT32_MAX) return nullptr;
    std::memcpy(mem, &stub, 8);
    std::memcpy(mem + 8, &original, 8);
    std::memcpy(stub, code, len);
    auto flag_disp = static_cast<int32_t>(f_delta);
    auto orig_disp = static_cast<int32_t>(o_delta);
    std::memcpy(stub + flag_at, &flag_disp, 4);
    std::memcpy(stub + orig_at, &orig_disp, 4);
    FlushInstructionCache(GetCurrentProcess(), mem, 24 + len);
    return mem;
}

static bool point_call(const char *what, const uint8_t *call, const uint8_t *slot) {
    if (!slot) return patch_bytes(what, nullptr, nullptr, 0);
    int64_t delta = slot - (call + 6);
    if (delta < INT32_MIN || delta > INT32_MAX) return patch_bytes(what, nullptr, nullptr, 0);
    auto disp = static_cast<int32_t>(delta);
    return patch_bytes(what, call + 2, &disp, sizeof(disp));
}

static bool apply(const Module &game) {
    Pattern loop, poll, done;
    parse_pattern("48 39 BB ?? ?? ?? ?? 74 ?? 48 8D 8B ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B D0 48 8B CB E8 ?? ?? ?? ?? "
                  "48 8D 8B ?? ?? ?? ?? E8 ?? ?? ?? ?? B9 0A 00 00 00 FF 15 ?? ?? ?? ?? E9",
                  loop);
    parse_pattern("0F 2F C7 77 ?? B9 0A 00 00 00 FF 15 ?? ?? ?? ?? EB ?? 48 8B CE E8 ?? ?? ?? ?? 48 8B D0 48 8D 0D", poll);
    parse_pattern("C7 43 ?? 04 00 00 00", done);
    auto at = find_unique(game.text, game.text_size, loop);
    auto wait = find_unique(game.text, game.text_size, poll);
    auto ready = warning_ready_callback(game);
    if (!at || !wait || !ready || at + 9 + static_cast<int8_t>(at[8]) != at + 44) return hook("loader idle wait", nullptr, nullptr, nullptr);
    auto timeout = find_cstring(game, "GraphicUtility Timeout AddLoadBuff. %s");
    if (!timeout || rel32_target(wait + 29, 3, 7) != timeout) return hook("loader idle wait", nullptr, nullptr, nullptr);
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (!function_of(ready, begin, len)) return hook("loader idle wait", nullptr, nullptr, nullptr);
    auto set = find_all(begin, len, done);
    if (set.size() != 1) return hook("loader idle wait", nullptr, nullptr, nullptr);
    ready_offset = set[0][2];

    auto loader_call = at + 49, poll_call = wait + 10;
    for (auto call : {loader_call, poll_call}) {
        auto dll = iat_slot_dll(game, reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(call, 2, 6))));
        if (!dll || _stricmp(dll, "avs2-core.dll") != 0) return hook("loader idle wait", nullptr, nullptr, nullptr);
    }
    auto delay_slot = rel32_target(poll_call, 2, 6);
    if (rel32_target(loader_call, 2, 6) != delay_slot) return hook("loader idle wait", nullptr, nullptr, nullptr);
    Pattern pump_poll;
    parse_pattern("E8 ?? ?? ?? ?? 90 B9 0A 00 00 00 FF 15 ?? ?? ?? ?? EB", pump_poll);
    std::vector<const uint8_t *> extra_polls;
    for (auto h : find_all(game.text, game.text_size, pump_poll)) {
        if (rel32_target(h + 11, 2, 6) == delay_slot) extra_polls.push_back(h + 11);
    }
    int32_t queue;
    std::memcpy(&queue, at + 3, 4);

    if (!hook("boot end", ready, reinterpret_cast<void *>(ready_hook), reinterpret_cast<void **>(&ready_orig))) return false;
    if (g_dry_run) {
        bool ok = patch_bytes("loader idle wait", loader_call, nullptr, 0) && patch_bytes("load poll wait", poll_call, nullptr, 0);
        for (auto ep : extra_polls) ok = patch_bytes("load pump wait", ep, nullptr, 0) && ok;
        return ok;
    }

    auto flag = near_alloc(loader_call, 16);
    if (!flag) return patch_bytes("loader idle wait", nullptr, nullptr, 0);
    *flag = 1;
    booting = flag;
    boot_end_installed.store(true, std::memory_order_release);

    uint8_t loader_code[] = {
        0x80, 0x3D, 0, 0, 0, 0, 0x00,
        0x74, 0x10,
        0x48, 0x83, 0xBB, 0, 0, 0, 0, 0x00,
        0x74, 0x01,
        0xC3,
        0xB9, 0x00, 0x00, 0x00, 0x00,
        0xFF, 0x25, 0, 0, 0, 0,
    };
    std::memcpy(loader_code + 12, &queue, 4);
    uint8_t poll_code[] = {
        0x80, 0x3D, 0, 0, 0, 0, 0x00,
        0x74, 0x05,
        0xB9, 0x00, 0x00, 0x00, 0x00,
        0xFF, 0x25, 0, 0, 0, 0,
    };
    auto loader_stub = stub_for(loader_call, loader_code, sizeof(loader_code), 2, 27);
    auto poll_stub = stub_for(poll_call, poll_code, sizeof(poll_code), 2, 16);
    timeBeginPeriod(1);
    timer_active.store(true, std::memory_order_release);
    bool ok = point_call("loader idle wait", loader_call, loader_stub) && point_call("load poll wait", poll_call, poll_stub);
    for (auto ep : extra_polls) ok = point_call("load pump wait", ep, poll_stub) && ok;
    mfcache_defer_writes();
    return ok;
}

Fix fix_loader() { return {"asset loading hands off without sleeping during boot", apply}; }
