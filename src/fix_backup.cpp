#include "fixes.h"
#include "scan.h"

static bool apply(const Module &game) {
    Pattern p;
    parse_pattern("84 C0 74 ?? C7 45 ?? 01 00 00 00 C6 45 ?? 01 48 8B 45 ?? 48 89 83 ?? ?? ?? ?? "
                  "81 BB ?? ?? ?? ?? 2C 01 00 00 7C", p);
    auto at = find_unique(game.text, game.text_size, p);
    const uint32_t frames = 0;
    return patch_bytes("backup prompt", at ? at + 32 : nullptr, &frames, sizeof(frames));
}

Fix fix_backup() { return {"skip the backup reset prompt", apply}; }
