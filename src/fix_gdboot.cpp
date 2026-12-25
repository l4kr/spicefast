#include <windows.h>
#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "fixes.h"
#include "gd_steps.h"
#include "scan.h"
#include "spicesdk.h"

double fb_uptime();
void gd_boot_finished();
void gd_glyph_flush();
void gd_glyph_service();
void gd_pack_report();
void gd_lzss_report();
void afp_finished();

namespace {

volatile LONG booting = 1;
LARGE_INTEGER freq{};
volatile LONGLONG last_present = 0;

using Step = uint64_t(__fastcall *)(void *, uint64_t, uint64_t, uint64_t);
using Delay = void(__fastcall *)(uint64_t);
using Present = uint64_t(__fastcall *)();
using Raise = uint64_t(__fastcall *)(uint64_t, uint64_t, uint64_t, uint64_t);
using Clock = uint64_t(__fastcall *)();

constexpr int stepped = 13, exits = 48;
Step update_orig[stepped];
Step exit_orig[exits];
Step title_orig = nullptr;
Step title_update_orig = nullptr;
const volatile int32_t *title_wipe = nullptr;
const volatile int32_t *wipe_frames = nullptr;
const volatile int32_t *backup_state = nullptr;
bool skipped[stepped] = {};
int step_ids[stepped] = {};
volatile LONG last_step = -1;
volatile LONG step_updates = 0;
bool test_gate[stepped] = {};
volatile LONGLONG title_at = 0;
Present present_orig = nullptr;
Raise raise_orig = nullptr;
Raise screen_orig = nullptr;
void **delay_slot = nullptr;
void **clock_slot = nullptr;
const uint8_t *frame_cap = nullptr;
Delay foreign_pacer = nullptr;
int foreign_seen = 0;
bool fast_steps = true;
bool fast_title = true;

size_t image_size(const Module &m);

int64_t now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void finish_boot() {
    if (InterlockedExchange(&booting, 0)) gd_boot_finished();
}

void end_boot(const char *why) {
    if (!booting) return;
    boot_incomplete();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot ended at %.3fs: %s", fb_uptime(), why);
    finish_boot();
}

template <int I>
uint64_t __fastcall update(void *self, uint64_t a, uint64_t b, uint64_t c) {
    if (!booting) return update_orig[I](self, a, b, c);
    if (skipped[I]) return 0;
    if (InterlockedExchange(&last_step, I) != I) InterlockedExchange(&step_updates, 0);
    InterlockedIncrement(&step_updates);
    int64_t start = now();
    uint64_t r;
    int runs = 0;
    do {
        r = update_orig[I](self, a, b, c);
        runs++;
        if (test_gate[I] && uint32_t(r) != 0) end_boot("the game opened the test menu");
        if (backup_state && gd_backup_notice(*backup_state)) end_boot("the game is showing a backup RAM notice");
    } while (booting && fast_steps && gd_keep_stepping(r, runs, now() - start, freq.QuadPart));
    return r;
}

template <int... I>
std::vector<void *> update_detours(std::integer_sequence<int, I...>) {
    return {reinterpret_cast<void *>(&update<I>)...};
}

template <int I>
uint64_t __fastcall left_path(void *self, uint64_t a, uint64_t b, uint64_t c) {
    end_boot("the game went to a step that is not on the way to the title");
    return exit_orig[I](self, a, b, c);
}

template <int... I>
std::vector<void *> exit_detours(std::integer_sequence<int, I...>) {
    return {reinterpret_cast<void *>(&left_path<I>)...};
}

uint64_t __fastcall title(void *self, uint64_t a, uint64_t b, uint64_t c) {
    if (booting && title_wipe) {
        InterlockedCompareExchange64(&title_at, now(), 0);
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "title step reached at %.3fs", fb_uptime());
    } else {
        finish_boot();
    }
    return title_orig(self, a, b, c);
}

uint64_t __fastcall title_update(void *self, uint64_t a, uint64_t b, uint64_t c) {
    if (!booting) return title_update_orig(self, a, b, c);
    int64_t start = now();
    int runs = 0;
    uint64_t r;
    bool again;
    do {
        int32_t before = *wipe_frames;
        r = title_update_orig(self, a, b, c);
        runs++;
        if (booting && gd_title_shown(r, *title_wipe, title_at ? now() - title_at : 0, freq.QuadPart)) finish_boot();
        again = fast_title && gd_title_repeat(before, *wipe_frames, *title_wipe);
    } while (booting && again && gd_keep_stepping(r, runs, now() - start, freq.QuadPart));
    return r;
}

const volatile int32_t *find_title_wipe(const Module &game, const volatile int32_t *&frames) {
    Pattern p;
    parse_pattern("8B 05 ?? ?? ?? ?? FF C0 89 05 ?? ?? ?? ?? 83 F8 19 7E ?? C7 05 ?? ?? ?? ?? 02 00 00 00", p);
    auto hit = find_unique(game.text, game.text_size, p);
    if (!hit) return nullptr;
    auto counter = rel32_target(hit, 2, 6);
    if (rel32_target(hit + 8, 2, 6) != counter) return nullptr;
    auto state = rel32_target(hit + 19, 2, 10);
    size_t size = image_size(game);
    if (state < game.base || size_t(state - game.base) + 4 > size) return nullptr;
    if (counter < game.base || size_t(counter - game.base) + 4 > size) return nullptr;
    frames = reinterpret_cast<const volatile int32_t *>(counter);
    return reinterpret_cast<const volatile int32_t *>(state);
}

uint64_t __fastcall frame_clock() {
    if (booting && fast_steps) return uint64_t(INT64_MAX);
    return reinterpret_cast<Clock>(*clock_slot)();
}

void __fastcall paced(uint64_t elapsed) {
    if (booting && fast_steps) return;
    foreign_pacer(elapsed);
}

void bypass_foreign_pacer() {
    if (foreign_pacer) return;
    auto at = gd_foreign_pacer(frame_cap);
    if (!at || ++foreign_seen < 3) return;
    std::memcpy(&foreign_pacer, at, sizeof(foreign_pacer));
    auto mine = &paced;
    if (patch_bytes("boot frame pacing", at, &mine, sizeof(mine)))
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "another mod paces the frames; it takes over once the game has booted");
}

uint64_t __fastcall present() {
    gd_glyph_service();
    if (booting && splash_closed_early()) {
        LONG s = last_step;
        if (s >= 0)
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "the game was still on boot step %d after %ld updates", step_ids[s], step_updates);
        else
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "the game had not reached its first boot step");
        end_boot("the loading screen closed early");
    }
    if (booting && gd_boot_overdue(fb_uptime())) end_boot("still booting after two minutes");
    if (booting && fast_steps) {
        bypass_foreign_pacer();
        int64_t t = now();
        if (!gd_present_due(t, last_present, freq.QuadPart)) return 0;
        last_present = t;
    }
    return present_orig();
}

void __fastcall delay(uint64_t ms) {
    if (booting && fast_steps) return;
    reinterpret_cast<Delay>(*delay_slot)(ms);
}

BOOL WINAPI yield() {
    if (booting && fast_steps) return FALSE;
    return SwitchToThread();
}

uint64_t __fastcall raise_error(uint64_t code, uint64_t sub, uint64_t c, uint64_t d) {
    if (booting) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "the game raised error %d-%d while booting; loading screen closed so the error shows", int(code), int(sub));
        boot_incomplete();
        splash_abort();
        finish_boot();
    }
    return raise_orig(code, sub, c, d);
}

uint64_t __fastcall error_screen(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (booting) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "the game is showing an error while booting; loading screen closed so the error shows");
        boot_incomplete();
        splash_abort();
        finish_boot();
    }
    return screen_orig(a, b, c, d);
}

size_t image_size(const Module &m) {
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(m.base + reinterpret_cast<const IMAGE_DOS_HEADER *>(m.base)->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

struct Record {
    const uint8_t *at;
    int id;
};

std::vector<Record> step_slots(const Module &game) {
    std::vector<Record> slots;
    size_t size = image_size(game);
    auto first = game.rdata + ((8 - reinterpret_cast<uintptr_t>(game.rdata) % 8) % 8);
    for (auto p = first; p + 8 <= game.rdata + game.rdata_size; p += 8) {
        const uint8_t *getter;
        std::memcpy(&getter, p, 8);
        Record r{nullptr, -1};
        if (in_text(game, getter, 8) && getter[0] == 0x48 && getter[1] == 0x8D && getter[2] == 0x05 && getter[7] == 0xC3) {
            auto rec = rel32_target(getter, 3, 7);
            if (rec >= game.base && size_t(rec - game.base) + 0x28 <= size) {
                uint64_t id;
                std::memcpy(&id, rec, 8);
                if (id < 0x10000) r = {rec, int(id)};
            }
        }
        slots.push_back(r);
    }
    return slots;
}

const uint8_t *code_at(const Module &game, const uint8_t *rec, size_t off) {
    const uint8_t *fn;
    std::memcpy(&fn, rec + off, 8);
    return in_text(game, fn, 16) && is_entry(fn) ? fn : nullptr;
}

const uint8_t *function_referencing(const Module &game, const char *s) {
    const uint8_t *found = nullptr;
    for (auto ref : find_rip_refs(game, find_cstring(game, s))) {
        const uint8_t *begin;
        size_t len;
        if (!function_span(ref, begin, len)) return nullptr;
        if (found && found != begin) return nullptr;
        found = begin;
    }
    return found;
}

const uint8_t *tail_target(const uint8_t *fn) {
    const uint8_t *begin;
    size_t len;
    if (!fn || !function_span(fn, begin, len)) return nullptr;
    const uint8_t *found = nullptr;
    for (size_t i = 0; i + 6 <= len; i++) {
        if (begin[i] != 0x5D || begin[i + 1] != 0xE9) continue;
        auto t = rel32_target(begin + i + 1, 1, 5);
        if (t >= begin && t < begin + len) continue;
        if (!is_entry(t) || (found && found != t)) return nullptr;
        found = t;
    }
    return found;
}

bool calls(const uint8_t *fn, const uint8_t *target) {
    const uint8_t *begin;
    size_t len;
    if (!fn || !target || !function_span(fn, begin, len)) return false;
    for (size_t i = 0; i + 5 <= len; i++)
        if (begin[i] == 0xE8 && rel32_target(begin + i, 1, 5) == target) return true;
    return false;
}

bool contains(const uint8_t *fn, const uint8_t *at) {
    const uint8_t *begin;
    size_t len;
    return fn && at && function_span(fn, begin, len) && at >= begin && at < begin + len;
}

const volatile int32_t *find_backup_state(const Module &game, const uint8_t *&draw) {
    draw = function_referencing(game, "PLEASE RELEASE THE TEST BUTTON.");
    if (!draw) return nullptr;
    auto reboot = find_rip_refs(game, find_cstring(game, "PLEASE TURN OFF THE SWITCH AND REBOOT."));
    if (std::none_of(reboot.begin(), reboot.end(), [&](const uint8_t *ref) { return contains(draw, ref); })) return nullptr;
    const uint8_t *begin;
    size_t len;
    if (!function_span(draw, begin, len) || begin != draw) return nullptr;
    Pattern head, two, seven;
    parse_pattern("8B 05 ?? ?? ?? ?? 83 F8 01 0F 85", head);
    parse_pattern("83 F8 02 0F 85", two);
    parse_pattern("83 F8 07 0F 85", seven);
    auto at = find_unique(begin, std::min<size_t>(len, 32), head);
    if (!at || !find_unique(begin, len, two) || !find_unique(begin, len, seven)) return nullptr;
    auto state = rel32_target(at, 2, 6);
    size_t size = image_size(game);
    if (state < game.base || size_t(state - game.base) + 4 > size || in_text(game, state, 4) || in_rdata(game, state, 4)) return nullptr;
    return reinterpret_cast<const volatile int32_t *>(state);
}

bool test_gate_matches(int id, const uint8_t *update) {
    if (!gd_test_gate(id) || !update) return false;
    Pattern p;
    parse_pattern("80 3D ?? ?? ?? ?? 01 8B DA 74 ?? E8 ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 74 ?? B8 01 00 00 00 EB ?? 33 C0 83 3D ?? ?? ?? ?? 04 0F 94 C0 83 FB 03", p);
    const uint8_t *begin;
    size_t len;
    return function_span(update, begin, len) && begin == update && find_unique(begin, len, p) != nullptr;
}

bool skip_matches(const Module &game, int id, const uint8_t *update) {
    if (!gd_skipped_at_boot(id) || !update) return false;
    if (gd_skipped_at_boot(id + 1)) return calls(update, function_referencing(game, "top_warning"));
    Pattern movie;
    parse_pattern("E8 ?? ?? ?? ?? 3D 4F 01 00 00 7F ?? E8 ?? ?? ?? ?? 85 C0 0F 89", movie);
    return contains(update, find_unique(game.text, game.text_size, movie));
}

void watch_exits(const Module &game, const std::vector<Record> &slots, size_t at_title) {
    static const auto detours = exit_detours(std::make_integer_sequence<int, exits>{});
    std::vector<const uint8_t *> seen;
    for (auto &r : slots)
        if (r.at && !gd_ends_boot(r.id))
            for (size_t off : {size_t(8), size_t(0x10)})
                if (auto shared = code_at(game, r.at, off)) seen.push_back(shared);
    size_t on_path = seen.size();
    int gap = 0;
    for (size_t i = at_title + 1; i < slots.size() && gap < 8 && int(seen.size() - on_path) < exits; i++) {
        if (!slots[i].at) {
            gap++;
            continue;
        }
        gap = 0;
        if (!gd_ends_boot(slots[i].id)) continue;
        auto entry = code_at(game, slots[i].at, 8);
        if (!entry) entry = code_at(game, slots[i].at, 0x10);
        if (!entry || std::find(seen.begin(), seen.end(), entry) != seen.end()) continue;
        size_t k = seen.size() - on_path;
        if (hook("boot path exits", entry, detours[k], reinterpret_cast<void **>(&exit_orig[k]))) seen.push_back(entry);
    }
    std::vector<int> ids;
    for (auto &r : slots) ids.push_back(r.id);
    size_t scenes = gd_scene_table(ids);
    if (scenes == gd_no_table) return;
    for (size_t i = scenes + 2; i < scenes + 5 && int(seen.size() - on_path) < exits; i++) {
        auto entry = code_at(game, slots[i].at, 8);
        if (!entry || std::find(seen.begin(), seen.end(), entry) != seen.end()) continue;
        size_t k = seen.size() - on_path;
        if (hook("boot path exits", entry, detours[k], reinterpret_cast<void **>(&exit_orig[k]))) seen.push_back(entry);
    }
}

void give_up() {
    if (g_dry_run) return;
    boot_incomplete();
    splash_abort();
    if (InterlockedExchange(&booting, 0)) gd_boot_finished();
}

bool lift_frame_cap(const Module &game) {
    Pattern boot;
    parse_pattern("B9 04 00 00 00 FF 15 ?? ?? ?? ?? 0F 1F 80 00 00 00 00 F3 90 FF 15 ?? ?? ?? ?? 85 C0 75 F4 E8", boot);
    auto limiter = gd_frame_limiter(game.text, game.text_size);
    auto loops = find_all(game.text, game.text_size, boot);
    if (!limiter.clock || loops.empty() || loops.size() > 4) return patch_bytes("boot frame delay", nullptr, nullptr, 0);
    auto slot = rel32_target(loops[0] + 5, 2, 6);
    auto target = rel32_target(limiter.present, 1, 5);
    for (auto b : loops)
        if (rel32_target(b + 5, 2, 6) != slot || rel32_target(b + 30, 1, 5) != target) return patch_bytes("boot frame delay", nullptr, nullptr, 0);
    if (!is_entry(target)) return patch_bytes("boot frame delay", nullptr, nullptr, 0);
    auto clock = rel32_target(limiter.clock, 2, 6);
    if (!in_rdata(game, slot, 8) || !in_rdata(game, clock, 8)) return patch_bytes("boot frame delay", nullptr, nullptr, 0);
    delay_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(slot));
    clock_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(clock));
    frame_cap = limiter.cap;
    if (!hook("boot frame cap", target, reinterpret_cast<void *>(&present), reinterpret_cast<void **>(&present_orig))) return false;
    bool ok = redirect_call6("boot frame clock", limiter.clock, reinterpret_cast<const void *>(&frame_clock));
    for (auto b : loops) ok &= redirect_call6("boot frame delay", b + 5, reinterpret_cast<const void *>(&delay));
    void **switch_slot = find_iat_slot(game, "KERNEL32.dll", "SwitchToThread");
    for (auto b : loops)
        if (switch_slot && rel32_target(b + 20, 2, 6) == reinterpret_cast<const uint8_t *>(switch_slot)) redirect_call6("boot yield", b + 20, reinterpret_cast<const void *>(&yield));
    return ok;
}

bool apply(const Module &game) {
    QueryPerformanceFrequency(&freq);
    fast_steps = !fb_off("steps");
    fast_title = !fb_off("title");
    auto slots = step_slots(game);
    std::vector<int> ids;
    ids.reserve(slots.size());
    for (auto &s : slots) ids.push_back(s.id);
    size_t boot = gd_step_table(ids);
    size_t at_title = gd_title_step(ids);
    if (boot == gd_no_table || at_title == gd_no_table) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "boot steps: step table not found in this version, skipped");
        give_up();
        return false;
    }
    if (!lift_frame_cap(game)) {
        give_up();
        return false;
    }
    if (!hook("title step", code_at(game, slots[at_title].at, 8), reinterpret_cast<void *>(&title), reinterpret_cast<void **>(&title_orig))) {
        give_up();
        return false;
    }
    const volatile int32_t *frames = nullptr;
    auto wipe = find_title_wipe(game, frames);
    if (wipe && hook("title wipe", code_at(game, slots[at_title].at, 0x10), reinterpret_cast<void *>(&title_update), reinterpret_cast<void **>(&title_update_orig))) {
        wipe_frames = frames;
        title_wipe = wipe;
    }
    static const auto detours = update_detours(std::make_integer_sequence<int, stepped>{});
    std::vector<size_t> stepping;
    for (size_t i = boot; i <= boot + 8; i++) stepping.push_back(i);
    for (size_t i = at_title - 4; i <= at_title - 1; i++) stepping.push_back(i);
    for (size_t k = 0; k < stepping.size(); k++) {
        auto upd = code_at(game, slots[stepping[k]].at, 0x10);
        skipped[k] = !fb_off("logo") && skip_matches(game, slots[stepping[k]].id, upd);
        if (skipped[k] && g_dry_run) g_planned.emplace_back("boot skips", upd);
        step_ids[k] = slots[stepping[k]].id;
        test_gate[k] = test_gate_matches(slots[stepping[k]].id, upd);
        if (test_gate[k] && g_dry_run) g_planned.emplace_back("test menu watch", upd);
        hook("boot step updates", upd, detours[k], reinterpret_cast<void **>(&update_orig[k]));
    }
    const uint8_t *notice = nullptr;
    backup_state = find_backup_state(game, notice);
    if (backup_state && g_dry_run) g_planned.emplace_back("backup RAM notice watch", notice);
    watch_exits(game, slots, at_title);
    auto raise = function_referencing(game, "CALL_ATTENDANT");
    hook("boot error", raise, reinterpret_cast<void *>(&raise_error), reinterpret_cast<void **>(&raise_orig));
    auto screen = tail_target(raise);
    if (screen && in_text(game, screen, 16)) hook("error screen", screen, reinterpret_cast<void *>(&error_screen), reinterpret_cast<void **>(&screen_orig));
    return true;
}

}

bool gd_booting() { return booting != 0; }

void gd_give_up_boot() {
    if (booting) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "boot speedups turned off because the game's hooks could not be enabled");
    give_up();
}

void gd_boot_finished() {
    double at = fb_uptime();
    gd_glyph_flush();
    splash_finish();
    afp_finished();
    fonts_finished();
    read_ahead_finished();
    boot_files_finished();
    lz_report();
    adpcm_report();
    gd_pack_report();
    gd_lzss_report();
    gd_cache_report();
    outline_report();
    gd_cache_flush();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot finished at %.3fs", at);
}

Fix fix_gdboot() { return {"boot steps", apply}; }
