#include <cstring>

#include "fixes.h"
#include "once_pick.h"
#include "scan.h"

const uint8_t *warning_ready_callback(const Module &game) {
    Pattern finish;
    parse_pattern("48 83 78 38 00 75 ?? 48 83 78 60 00 75 ?? 48 83 78 48 00 75", finish);
    auto in_finish = find_unique(game.text, game.text_size, finish);
    const uint8_t *last;
    size_t last_len;
    if (!in_finish || !function_of(in_finish, last, last_len) || !is_entry(last)) return nullptr;
    return last;
}

static bool apply(const Module &game) {
    Pattern install, schedule;
    parse_pattern("48 8D 05 ?? ?? ?? ?? 48 89 44 24 40 89 74 24 48 0F 28 44 24 40 66 0F 7F 44 24 50 48 8D 8F", install);
    parse_pattern("48 8D 05 ?? ?? ?? ?? 48 89 44 24 ?? C7 44 24 ?? 00 00 00 00 0F 10 44 24 ?? 0F 11 87", schedule);

    auto last = warning_ready_callback(game);
    auto at_install = find_unique(game.text, game.text_size, install);
    const uint8_t *first;
    size_t first_len;
    if (!last || !at_install) return patch_bytes("warning screen", nullptr, nullptr, 0);
    auto first_target = rel32_target(at_install, 3, 7);
    if (!function_of(first_target, first, first_len) || first != first_target) return patch_bytes("warning screen", nullptr, nullptr, 0);

    auto next = find_all(first, first_len, schedule);
    if (next.size() != 1) return patch_bytes("warning screen", nullptr, nullptr, 0);
    auto lea = next[0];
    auto old_target = rel32_target(lea, 3, 7);
    if (!in_text(game, old_target, 1) || old_target == last) return patch_bytes("warning screen", nullptr, nullptr, 0);

    if (g_dry_run) return patch_bytes("warning screen", lea, nullptr, 0);
    auto stub = near_alloc(lea, once_pick_size);
    if (!stub) return patch_bytes("warning screen", nullptr, nullptr, 0);
    write_once_pick(stub, last, old_target, lea + 7);
    FlushInstructionCache(GetCurrentProcess(), stub, once_pick_size);
    uint8_t jump[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    int32_t disp = static_cast<int32_t>(stub - (lea + 5));
    std::memcpy(jump + 1, &disp, sizeof(disp));
    return patch_bytes("warning screen", lea, jump, sizeof(jump));
}

Fix fix_warning() { return {"skip the warning and logo screens", apply}; }
