#include <windows.h>

#include "fixes.h"
#include "scan.h"

namespace {

using DoneFn = bool(__fastcall *)(void *scene);

DoneFn done_orig = nullptr;
volatile LONG skipped = 0;

bool __fastcall done_hook(void *scene) {
    if (InterlockedExchange(&skipped, 1) == 0) return true;
    return done_orig(scene);
}

bool apply(const Module &game) {
    Pattern exit_check;
    parse_pattern("E8 ?? ?? ?? ?? 33 D2 84 C0 74 0B 48 8B 07 48 8B CF FF 50 58", exit_check);
    auto at = find_unique(game.text, game.text_size, exit_check);
    auto target = at ? rel32_target(at, 1, 5) : nullptr;
    if (target && (!in_text(game, target, 16) || !is_entry(target))) target = nullptr;
    return hook("logo screens", target, reinterpret_cast<void *>(&done_hook), reinterpret_cast<void **>(&done_orig));
}

}

Fix fix_iidxlogo() { return {"skip the warning and logo screens", apply}; }
