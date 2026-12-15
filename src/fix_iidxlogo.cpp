#include <windows.h>

#include "fixes.h"
#include "scan.h"

namespace {

using DoneFn = bool(__fastcall *)(void *scene);
using LoadFn = bool(__fastcall *)(void *scene);

DoneFn done_orig = nullptr;
LoadFn load_orig = nullptr;
volatile LONG skipped = 0;

bool __fastcall done_hook(void *scene) {
    if (InterlockedExchange(&skipped, 1) == 0) return true;
    return done_orig(scene);
}

bool __fastcall load_hook(void *scene) {
    if (InterlockedCompareExchange(&skipped, 0, 0) == 0) return true;
    return load_orig(scene);
}

const uint8_t *find_logo_load(const Module &game) {
    auto logo = find_cstring(game, "/0/logo.ifs");
    auto err = find_cstring(game, "SSD DATA ERROR (GRAPHIC)");
    if (!logo || !err) return nullptr;
    const uint8_t *found = nullptr;
    for (auto r : find_rip_refs(game, logo)) {
        const uint8_t *fn = nullptr;
        size_t len = 0;
        if (!function_of(r, fn, len) || !is_entry(fn)) continue;
        bool has_err = false;
        for (auto er : find_rip_refs(game, err)) {
            if (er >= fn && er < fn + len) {
                has_err = true;
                break;
            }
        }
        if (!has_err) continue;
        if (found && found != fn) return nullptr;
        found = fn;
    }
    return found;
}

bool apply(const Module &game) {
    Pattern exit_check;
    parse_pattern("E8 ?? ?? ?? ?? 33 D2 84 C0 74 0B 48 8B 07 48 8B CF FF 50 58", exit_check);
    auto at = find_unique(game.text, game.text_size, exit_check);
    auto target = at ? rel32_target(at, 1, 5) : nullptr;
    if (target && (!in_text(game, target, 16) || !is_entry(target))) target = nullptr;
    if (!hook("logo screens", target, reinterpret_cast<void *>(&done_hook), reinterpret_cast<void **>(&done_orig))) return false;
    if (auto load_fn = find_logo_load(game))
        hook("logo load", load_fn, reinterpret_cast<void *>(&load_hook), reinterpret_cast<void **>(&load_orig));
    return true;
}

}

Fix fix_iidxlogo() { return {"skip the warning and logo screens", apply}; }
