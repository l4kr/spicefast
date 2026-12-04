#include <windows.h>

#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

const uint8_t *find_sleep_100(const Module &m, const uint8_t *fn, size_t len) {
    void **sleep = find_iat_slot(m, "KERNEL32.dll", "Sleep");
    if (!sleep) return nullptr;
    Pattern p;
    parse_pattern("B9 64 00 00 00 FF 15", p);
    const uint8_t *hit = nullptr;
    for (auto h : find_all(fn, len, p)) {
        if (rel32_target(h + 5, 2, 6) != reinterpret_cast<const uint8_t *>(sleep)) continue;
        if (hit) return nullptr;
        hit = h;
    }
    return hit;
}

static const uint8_t *function_calling_after(const Module &m, const char *text) {
    auto s = find_cstring(m, text);
    if (!s) return nullptr;
    const uint8_t *found = nullptr;
    for (auto ref : find_rip_refs(m, s)) {
        const uint8_t *target = nullptr;
        for (auto p = ref + 7; p < ref + 0x30 && !target; p++) {
            if (p[0] == 0xFF && p[1] == 0x15) {
                p += 5;
                continue;
            }
            if (p[0] == 0xE8 || p[0] == 0xE9) target = rel32_target(p, 1, 5);
        }
        if (!target || !in_text(m, target, 16) || !is_entry(target) || (found && found != target)) return nullptr;
        found = target;
    }
    return found;
}

static bool apply(const Module &game) {
    auto fn = function_calling_after(game, "Starting SoftwareWatchdog...");
    const uint8_t *begin;
    size_t len;
    const uint8_t *hit = fn && function_of(fn, begin, len) ? find_sleep_100(game, begin, len) : nullptr;
    if (!hit) return patch_bytes("watchdog start sleep", nullptr, nullptr, 0);
    const uint32_t zero = 0;
    return patch_bytes("watchdog start sleep", hit + 1, &zero, 4);
}

void skip_spice_boot_sleep() {
    Module exe = load_module(nullptr);
    auto s = exe.rdata ? find_cstring(exe, "prop/avs-config.xml") : nullptr;
    auto refs = s ? find_rip_refs(exe, s) : std::vector<const uint8_t *>{};
    const uint8_t *begin;
    size_t len;
    const uint8_t *hit = refs.size() == 1 && function_of(refs[0], begin, len) ? find_sleep_100(exe, begin, len) : nullptr;
    const uint32_t zero = 0;
    if (hit && patch_bytes("spice boot sleep", hit + 1, &zero, 4)) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "skip spice's 100 ms pause after avs boot: on");
    }
}

Fix fix_sleeps() { return {"skip the fixed sleep after the watchdog starts", apply}; }
