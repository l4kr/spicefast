#include <windows.h>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "fixes.h"
#include "spicesdk.h"

double fb_uptime();
void iidx_boot_finished();

namespace {

const char *const traced[] = {
    "CONFIGFILE_VERCHECK", "MONITOR_CHECK", "NETWORK_CONFIRM", "PACKAGE_DOWNLOAD",
    "LOGO", "TITLE", "CM", "CM_MV", "PLAY_DEMO", "TUTORIAL_DEMO", "CARD_ENTRY", "ERROR",
};
const char *const attract[] = {"TITLE", "CM", "CM_MV", "PLAY_DEMO", "TUTORIAL_DEMO", "CARD_ENTRY"};

constexpr size_t count = sizeof(traced) / sizeof(traced[0]);
using Create = void *(*)();
Create originals[count];
std::string labels[count];
volatile LONG booted = 0;

bool is_attract(const char *name) {
    for (auto a : attract)
        if (std::strcmp(a, name) == 0) return true;
    return false;
}

template <size_t I>
void *created() {
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "scene %s at %.3fs", traced[I], fb_uptime());
    if (std::strcmp(traced[I], "ERROR") == 0) {
        splash_abort();
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "the game opened its error screen; loading screen closed so the error shows");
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

void iidx_boot_finished() {
    boot_files_finished();
    charts_finished();
    fonts_finished();
    lz_report();
    lz_prefetch_boot_finished();
    adpcm_report();
    atlas_pack_report();
    glyph_report();
    outline_report();
    glyph_flush();
    splash_finish();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot finished at %.3fs", fb_uptime());
}

static bool apply(const Module &game) {
    static const auto detours = make_detours(std::make_index_sequence<count>{});
    auto table = registry(game);
    if (table.empty()) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "scene trace: scene table not found in this version, skipped");
        splash_abort();
        return false;
    }
    bool any = false, ends = false;
    for (size_t i = 0; i < count; i++) {
        labels[i] = std::string("scene ") + traced[i];
        const uint8_t *target = nullptr;
        for (auto &e : table)
            if (e.first == traced[i]) target = e.second;
        bool on = hook(labels[i].c_str(), target, detours[i], reinterpret_cast<void **>(&originals[i]));
        any |= on;
        ends |= on && is_attract(traced[i]);
    }
    if (!ends) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "scene trace: the title screen cannot be detected in this version; loading screen closed");
        splash_abort();
    }
    return any;
}

Fix fix_iidxscene() { return {"scene trace", apply}; }
