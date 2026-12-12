#include <windows.h>

#include "fixes.h"
#include "scan.h"

namespace {

bool apply(const Module &game) {
    const char *what = "device check pauses";
    auto refs = find_rip_refs(game, find_cstring(game, "CARD DEVICE ERROR"));
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (refs.size() != 1 || !function_of(refs[0], fn, len)) return patch_bytes(what, nullptr, nullptr, 0);
    Pattern first, second, last;
    parse_pattern("39 4B 38 7E ?? C7 43 2C 01 00 00 00 C6 43 30 01", first);
    parse_pattern("39 4B 38 0F 8E ?? ?? ?? ?? C7 43 2C 03 00 00 00", second);
    parse_pattern("44 39 43 38 0F 8E ?? ?? ?? ?? C7 43 2C 05 00 00", last);
    auto a = find_all(fn, len, first);
    auto b = find_all(fn, len, second);
    auto c = find_all(fn, len, last);
    if (a.size() != 1 || b.size() != 1 || c.size() != 1) return patch_bytes(what, nullptr, nullptr, 0);
    static const uint8_t nops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    return patch_bytes(what, a[0] + 3, nops, 2) && patch_bytes(what, b[0] + 3, nops, 6) && patch_bytes(what, c[0] + 4, nops, 6);
}

bool apply_backup(const Module &game) {
    const char *what = "backup data pause";
    auto refs = find_rip_refs(game, find_cstring(game, "BACKUP DATA IS NOT FOUND"));
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (refs.size() != 1 || !function_of(refs[0], fn, len)) return patch_bytes(what, nullptr, nullptr, 0);
    Pattern wait;
    parse_pattern("39 43 38 0F 8D ?? ?? ?? ?? E8 ?? ?? ?? ?? 8B 48 0C C1 E9 0E F6 C1 01", wait);
    auto hits = find_all(fn, len, wait);
    if (hits.size() != 1) return patch_bytes(what, nullptr, nullptr, 0);
    static const uint8_t jump[2] = {0x90, 0xE9};
    return patch_bytes(what, hits[0] + 3, jump, 2);
}

}

Fix fix_iidxbackup() { return {"skip the pause after the backup data check", apply_backup}; }

Fix fix_iidxwaits() { return {"skip the fixed pauses between device checks", apply}; }
