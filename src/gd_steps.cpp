#include "gd_steps.h"

#include <cstring>
#include <string>

#include "scan.h"

namespace {

constexpr int boot_first = 10, boot_last = 18, title_first = 20, title_id = 24;
constexpr size_t title_reach = 16;

bool run_at(const std::vector<int> &ids, size_t at, int first, int last) {
    if (at + size_t(last - first) >= ids.size()) return false;
    for (int id = first; id <= last; id++)
        if (ids[at + size_t(id - first)] != id) return false;
    return true;
}

size_t title_after(const std::vector<int> &ids, size_t boot) {
    size_t from = boot + size_t(boot_last - boot_first) + 1;
    for (size_t at = from; at <= from + title_reach && at < ids.size(); at++)
        if (run_at(ids, at, title_first, title_id)) return at + size_t(title_id - title_first);
    return gd_no_table;
}

}

size_t gd_step_table(const std::vector<int> &ids) {
    size_t found = gd_no_table;
    for (size_t at = 0; at < ids.size(); at++) {
        if (!run_at(ids, at, boot_first, boot_last) || title_after(ids, at) == gd_no_table) continue;
        if (found != gd_no_table) return gd_no_table;
        found = at;
    }
    return found;
}

size_t gd_scene_table(const std::vector<int> &ids) {
    size_t found = gd_no_table;
    for (size_t at = 1; at + 5 < ids.size(); at++) {
        if (ids[at - 1] != -1 || ids[at + 5] != -1 || !run_at(ids, at, 1, 5)) continue;
        if (found != gd_no_table) return gd_no_table;
        found = at;
    }
    return found;
}

size_t gd_title_step(const std::vector<int> &ids) {
    size_t boot = gd_step_table(ids);
    return boot == gd_no_table ? gd_no_table : title_after(ids, boot);
}

bool gd_present_due(int64_t now, int64_t last, int64_t freq) { return now - last >= freq / 20; }

bool gd_keep_stepping(uint64_t result, int runs, int64_t elapsed, int64_t freq) {
    return uint32_t(result) != 0 && runs < 1000 && elapsed < freq / 125;
}

bool gd_skipped_at_boot(int id) { return id == title_id - 2 || id == title_id - 1; }

bool gd_title_repeat(int32_t wipe_before, int32_t wipe_after, int32_t state) { return wipe_after != wipe_before && state < 2; }

bool gd_backup_notice(int32_t state) { return state == 1 || state == 2 || state == 7; }

bool gd_title_shown(uint64_t result, int32_t wipe, int64_t since_title, int64_t freq) {
    return uint32_t(result) == 0 || wipe >= 2 || since_title > freq * 5;
}

bool gd_ends_boot(int id) { return !((id >= boot_first && id <= boot_last) || (id >= title_first && id <= title_id)); }

bool gd_boot_overdue(double uptime) { return uptime > 120.0; }

bool gd_test_gate(int id) { return id == title_id - 3; }

bool gd_bank_pause(bool booting, bool read_chunk, bool passed_finished) { return !booting || (!read_chunk && !passed_finished); }

GdLimiter gd_frame_limiter(const uint8_t *text, size_t size) {
    constexpr size_t cap = 13, present = cap + 22, again = present + 5;
    Pattern p;
    std::string any;
    for (size_t i = cap; i < present; i++) any += "?? ";
    parse_pattern("FF 15 ?? ?? ?? ?? 48 2B 05 ?? ?? ?? ?? " + any + "E8 ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 48 89 05", p);
    GdLimiter found;
    for (auto at : find_all(text, size, p)) {
        if (size_t(at - text) + again + 13 > size) continue;
        if (rel32_target(at, 2, 6) != rel32_target(at + again, 2, 6)) continue;
        if (rel32_target(at + 6, 3, 7) != rel32_target(at + again + 6, 3, 7)) continue;
        if (found.clock) return {};
        found = {at, at + cap, at + present};
    }
    return found;
}

const uint8_t *gd_foreign_pacer(const uint8_t *cap) {
    static const uint8_t load[5] = {0x48, 0x89, 0xC1, 0x48, 0xB8};
    static const uint8_t call[9] = {0xFF, 0xD0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (!cap || std::memcmp(cap, load, sizeof(load)) != 0 || std::memcmp(cap + 13, call, sizeof(call)) != 0) return nullptr;
    return cap + 5;
}
