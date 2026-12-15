#include <atomic>
#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using StateFn = void(__fastcall *)(void *scene);

static StateFn error_orig = nullptr;
static std::atomic<bool> error_seen{false};

static void __fastcall error_hook(void *scene) {
    if (!error_seen.exchange(true)) {
        sdvx_pace_stop();
        splash_abort();
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "the game stopped on a startup check error; loading screen closed so the error shows");
    }
    error_orig(scene);
}

static const uint8_t *find_error_state(const Module &game, const uint8_t *after) {
    Pattern p;
    parse_pattern("48 8D 05 ?? ?? ?? ?? 89 6C 24 28 48 89 44 24 20 0F 10 44 24 20 89 6C 24 20 0F 11 86 ?? ?? 00 00 E9", p);
    auto at = find_unique(game.text, game.text_size, p);
    if (!at || at > after || after - at > 0x40) return nullptr;
    auto target = rel32_target(at, 3, 7);
    return is_entry(target) ? target : nullptr;
}

static bool apply(const Module &game) {
    Pattern before, after;
    parse_pattern("83 BE ?? ?? 00 00 1E 0F 8E ?? ?? ?? ?? C7 44 24 20 01 00 00 00 C6 44 24 24 01", before);
    parse_pattern("83 BE ?? ?? 00 00 3C 7E ?? C7 44 24 20 03 00 00 00 E9", after);
    auto a = find_unique(game.text, game.text_size, before);
    auto b = find_unique(game.text, game.text_size, after);
    if (!a || !b || std::memcmp(a + 2, b + 2, 4) != 0 || (a > b ? a - b : b - a) > 0x400) {
        return patch_bytes("boot scene frame waits", nullptr, nullptr, 0);
    }
    auto error_state = find_error_state(game, b);
    hook("boot error screen", error_state, reinterpret_cast<void *>(error_hook), reinterpret_cast<void **>(&error_orig));
    const uint8_t zero = 0;
    return patch_bytes("boot scene frame waits", b + 6, &zero, 1) && patch_bytes("boot scene frame waits", a + 6, &zero, 1);
}

Fix fix_bootscene() { return {"skip the boot screen's fixed frame waits", apply}; }
