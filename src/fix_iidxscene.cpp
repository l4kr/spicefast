#include <windows.h>
#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

double fb_uptime();
void iidx_boot_finished();
void xrpc_boot_finished();

namespace {

const char *const traced[] = {
    "CONFIGFILE_VERCHECK", "MONITOR_CHECK", "NETWORK_CONFIRM", "PACKAGE_DOWNLOAD",
    "LOGO", "TITLE", "CM", "CM_MV", "PLAY_DEMO", "TUTORIAL_DEMO", "CARD_ENTRY",
};
const char *const attract[] = {"TITLE", "CM", "CM_MV", "PLAY_DEMO", "TUTORIAL_DEMO", "CARD_ENTRY"};

constexpr size_t count = sizeof(traced) / sizeof(traced[0]);
using Create = void *(*)();
Create originals[count];
std::string labels[count];
volatile LONG booted = 0;
std::atomic<bool> monitor_hooked{false};
std::atomic<bool> attract_hooked{false};

bool is_attract(const char *name) {
    for (auto a : attract)
        if (std::strcmp(a, name) == 0) return true;
    return false;
}

template <size_t I>
void *created() {
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "scene %s at %.3fs", traced[I], fb_uptime());
    if (std::strcmp(traced[I], "MONITOR_CHECK") == 0) {
        iidx_pace_pause(true);
        monitor_reset_sync();
    } else if (std::strcmp(traced[I], "PACKAGE_DOWNLOAD") == 0 || std::strcmp(traced[I], "CONFIGFILE_VERCHECK") == 0 || std::strcmp(traced[I], "LOGO") == 0) {
        iidx_pace_pause(false);
    }
    if (is_attract(traced[I]) && InterlockedExchange(&booted, 1) == 0) iidx_boot_finished();
    return originals[I]();
}

template <size_t... I>
constexpr std::array<void *, count> make_detours(std::index_sequence<I...>) {
    return {reinterpret_cast<void *>(&created<I>)...};
}

bool lea_rax(const uint8_t *p, const uint8_t *&target) {
    if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x05) return false;
    int32_t disp;
    std::memcpy(&disp, p + 3, 4);
    target = p + 7 + disp;
    return true;
}

bool scene_name(const Module &m, const uint8_t *s, std::string &out) {
    out.clear();
    for (size_t i = 0; i < 40; i++) {
        if (!in_rdata(m, s + i, 1)) return false;
        char c = static_cast<char>(s[i]);
        if (!c) return !out.empty();
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == ' ')) return false;
        out += c;
    }
    return false;
}

using DrawChecks = void (*)(void *, void *, void *, void *);
DrawChecks checks_orig = nullptr;
size_t status_offset = 0, status_count = 0;
std::atomic<bool> check_failed{false};

void checks_hook(void *self, void *a, void *b, void *c) {
    if (!check_failed) {
        auto status = reinterpret_cast<const int32_t *>(static_cast<const uint8_t *>(self) + status_offset);
        for (size_t i = 0; i < status_count; i++) {
            if (status[i] != 3) continue;
            if (!check_failed.exchange(true)) {
                iidx_pace_stop();
                splash_abort();
                fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "error on the boot check screen (item %zu); loading screen closed so it shows", i);
            }
            break;
        }
    }
    checks_orig(self, a, b, c);
}

const uint8_t *find_check_list(const Module &game) {
    auto refs = find_rip_refs(game, find_cstring(game, "<color ffffffff>:</color>ERROR"));
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (refs.size() != 1 || refs[0][0] != 0x4C || refs[0][1] != 0x8D || refs[0][2] != 0x3D) return nullptr;
    if (!function_of(refs[0], fn, len) || !is_entry(fn)) return nullptr;
    Pattern self, loop, cases, step;
    parse_pattern("48 8B E9", self);
    parse_pattern("BB ?? 00 00 00 48 8D 7D ??", loop);
    parse_pattern("8B 07 85 C0 0F 84 ?? ?? ?? ?? 83 E8 01 74 ?? 83 E8 01 74 ?? 83 E8 01 74 ??", cases);
    parse_pattern("83 C3 ?? 48 83 C7 04 48 83 C6 08 81 FB ?? ?? 00 00", step);
    auto s = find_all(fn, len < 0x30 ? len : 0x30, self);
    auto l = find_all(fn, len, loop);
    auto c = find_all(fn, len, cases);
    auto e = find_all(fn, len, step);
    if (s.size() != 1 || l.size() != 1 || c.size() != 1 || e.size() != 1) return nullptr;
    const uint8_t *error_case = c[0] + 25 + static_cast<int8_t>(c[0][24]);
    static const uint8_t uses_error_text[5] = {0x4C, 0x89, 0x7C, 0x24, 0x20};
    if (!in_text(game, error_case, 5) || std::memcmp(error_case, uses_error_text, 5) != 0) return nullptr;
    uint32_t first, last;
    std::memcpy(&first, l[0] + 1, 4);
    std::memcpy(&last, e[0] + 13, 4);
    uint32_t stride = e[0][2];
    if (!stride || last <= first || (last - first) % stride || (last - first) / stride > 32) return nullptr;
    status_offset = l[0][8];
    status_count = (last - first) / stride;
    return fn;
}

std::vector<std::pair<std::string, const uint8_t *>> registry(const Module &game) {
    std::vector<std::pair<std::string, const uint8_t *>> found;
    auto anchor = find_cstring(game, "TITLEDEMO_FLOW");
    auto refs = find_rip_refs(game, anchor);
    if (refs.size() != 1) return found;
    const uint8_t *begin;
    size_t len;
    if (!function_of(refs[0], begin, len)) return found;
    std::string pending;
    for (const uint8_t *p = begin; p + 7 <= begin + len; p++) {
        const uint8_t *t;
        if (!lea_rax(p, t)) continue;
        std::string name;
        if (scene_name(game, t, name)) {
            pending = name;
        } else if (!pending.empty() && in_text(game, t, 1) && is_entry(t)) {
            found.emplace_back(pending, t);
            pending.clear();
        }
        p += 6;
    }
    return found;
}

}

bool iidx_title_detectable() { return attract_hooked.load(std::memory_order_acquire); }

bool iidx_pace_hooks_ready() {
    return monitor_hooked.load(std::memory_order_acquire) && attract_hooked.load(std::memory_order_acquire);
}

void iidx_boot_finished() {
    iidx_pace_stop();
    splash_finish();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot finished at %.3fs", fb_uptime());
    boot_files_finished();
    read_ahead_finished();
    charts_finished();
    fonts_finished();
    lz_report();
    lz_prefetch_boot_finished();
    xrpc_boot_finished();
    adpcm_report();
    atlas_pack_report();
    glyph_report();
    outline_report();
    glyph_flush();
    trace_flush();
}

static bool apply(const Module &game) {
    static const auto detours = make_detours(std::make_index_sequence<count>{});
    auto table = registry(game);
    if (table.empty()) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "scene trace: scene table not found in this version, skipped");
        splash_abort();
        return false;
    }
    bool any = false, ends = false, mon = false;
    for (size_t i = 0; i < count; i++) {
        labels[i] = std::string("scene ") + traced[i];
        const uint8_t *target = nullptr;
        for (auto &e : table)
            if (e.first == traced[i]) target = e.second;
        bool on = hook(labels[i].c_str(), target, detours[i], reinterpret_cast<void **>(&originals[i]));
        any |= on;
        ends |= on && is_attract(traced[i]);
        mon |= on && std::strcmp(traced[i], "MONITOR_CHECK") == 0;
    }
    if (!g_dry_run) {
        monitor_hooked.store(mon, std::memory_order_release);
        attract_hooked.store(ends, std::memory_order_release);
    }
    if (!ends) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "scene trace: the title screen cannot be detected in this version; loading screen closed");
        splash_abort();
    }
    hook("boot check errors", find_check_list(game), reinterpret_cast<void *>(checks_hook), reinterpret_cast<void **>(&checks_orig));
    return any;
}

Fix fix_iidxscene() { return {"scene trace", apply}; }
