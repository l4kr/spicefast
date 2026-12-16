#include <windows.h>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

#include "fixes.h"
#include "gd_steps.h"
#include "scan.h"
#include "spicesdk.h"

bool gd_booting();

namespace {

using Ready = bool(__fastcall *)();
using Warm = void(__fastcall *)(const char *);
Ready ready_orig = nullptr;
Warm warm_orig = nullptr;

using Escape = BOOL(WINAPI *)(HANDLE, DWORD);
using Reset = uint64_t(__fastcall *)(uint8_t *);
Escape escape_orig = nullptr;
Reset reset_orig = nullptr;
uint32_t reset_stamp = 0;
thread_local bool emulated_escape = false;

BOOL WINAPI escape(HANDLE h, DWORD func) {
    BOOL ok = escape_orig(h, func);
    DWORD e = GetLastError();
    emulated_escape = ok && (func == SETBREAK || func == CLRBREAK) && spice_emulated_handle(h);
    SetLastError(e);
    return ok;
}

uint64_t __fastcall reset_step(uint8_t *port) {
    emulated_escape = false;
    uint64_t r = reset_orig(port);
    if (emulated_escape) *reinterpret_cast<int64_t *>(port + reset_stamp) -= 1500;
    return r;
}

using AvsSleep = void(__fastcall *)(uint32_t);
using AvsRead = int(__fastcall *)(uint32_t, void *, uint32_t);
void **bank_sleep_slot = nullptr;
void **bank_read_slot = nullptr;
thread_local bool bank_read = false;

int __fastcall bank_read_chunk(uint32_t fd, void *buf, uint32_t size) {
    bank_read = true;
    return reinterpret_cast<AvsRead>(*bank_read_slot)(fd, buf, size);
}

void __fastcall bank_rest(uint32_t ms) {
    bool read = bank_read;
    bank_read = false;
    if (gd_bank_pause(gd_booting(), read, false)) reinterpret_cast<AvsSleep>(*bank_sleep_slot)(ms);
}

void __fastcall bank_pass(uint32_t ms) {
    if (gd_bank_pause(gd_booting(), false, true)) reinterpret_cast<AvsSleep>(*bank_sleep_slot)(ms);
}

bool __fastcall warning_done() { return gd_booting() || ready_orig(); }
void __fastcall no_warm(const char *) {}

std::vector<std::pair<const uint8_t *, size_t>> owners(const Module &game, const uint8_t *target) {
    std::vector<std::pair<const uint8_t *, size_t>> found;
    for (auto ref : find_rip_refs(game, target)) {
        const uint8_t *b;
        size_t l;
        if (!function_span(ref, b, l)) continue;
        bool seen = false;
        for (auto &f : found) seen |= f.first == b;
        if (!seen) found.emplace_back(b, l);
    }
    return found;
}

bool owner(const Module &game, const uint8_t *target, const uint8_t *&begin, size_t &len) {
    auto found = owners(game, target);
    if (found.size() != 1) return false;
    begin = found[0].first;
    len = found[0].second;
    return true;
}

const uint8_t *warning_table(const Module &game) {
    auto name = find_cstring(game, "in_warning");
    if (!name || !in_rdata(game, name - 4, 0x30)) return nullptr;
    int32_t index;
    std::memcpy(&index, name - 4, 4);
    if (index != 0 || std::strcmp(reinterpret_cast<const char *>(name + 0x28), "in_konami") != 0) return nullptr;
    return name - 4;
}

bool warning(const Module &game) {
    const uint8_t *fn;
    size_t len;
    if (!owner(game, warning_table(game), fn, len) || !is_entry(fn)) fn = nullptr;
    return hook("warning wait", fn, reinterpret_cast<void *>(&warning_done), reinterpret_cast<void **>(&ready_orig));
}

bool calls(const uint8_t *fn, const uint8_t *target) {
    const uint8_t *b;
    size_t l;
    if (!function_span(fn, b, l)) return false;
    for (auto p = b; p + 5 <= b + l; p++)
        if (p[0] == 0xE8 && rel32_target(p, 1, 5) == target) return true;
    return false;
}

bool stores_flag(const uint8_t *fn, const uint8_t *flag) {
    const uint8_t *b;
    size_t l;
    if (!function_span(fn, b, l)) return false;
    for (auto p = b; p + 7 <= b + l; p++)
        if (p[0] == 0x40 && p[1] == 0x88 && p[2] == 0x3D && rel32_target(p, 3, 7) == flag) return true;
    return false;
}

bool jacket_flag(const Module &game, const uint8_t *warm) {
    const char *what = "jacket worker done flag";
    Pattern start;
    parse_pattern("44 88 3D ?? ?? ?? ?? 41 B8 00 10 00 00 48 8D 0D ?? ?? ?? ?? 44 8D 4A 04 FF 15 ?? ?? ?? ?? 89 05 ?? ?? ?? ?? 85 C0 7E ?? FF 05 ?? ?? ?? ?? 41 8B DF 8B C3 44 88 3D ?? ?? ?? ??", start);
    const uint8_t *site = nullptr;
    for (auto h : find_all(game.text, game.text_size, start)) {
        auto worker = rel32_target(h + 13, 3, 7);
        auto flag = rel32_target(h, 3, 7);
        if (!in_text(game, worker, 1) || !calls(worker, warm) || !stores_flag(worker, flag) || rel32_target(h + 51, 3, 7) != flag) continue;
        if (site) return patch_bytes(what, nullptr, nullptr, 0);
        site = h;
    }
    if (!site) return patch_bytes(what, nullptr, nullptr, 0);
    static const uint8_t nop7[7] = {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00};
    return patch_bytes(what, site + 51, nop7, sizeof(nop7));
}

bool jacket(const Module &game) {
    const uint8_t *fn;
    size_t len;
    const uint8_t *warm = nullptr;
    if (owner(game, find_cstring(game, "/data/product/jacket"), fn, len)) {
        std::map<const uint8_t *, int> calls;
        for (auto p = fn; p + 5 <= fn + len; p++)
            if (p[0] == 0xE8) {
                auto t = rel32_target(p, 1, 5);
                if (in_text(game, t, 1) && is_entry(t)) calls[t]++;
            }
        for (auto &c : calls)
            if (c.second == 3) warm = warm ? reinterpret_cast<const uint8_t *>(1) : c.first;
        if (warm == reinterpret_cast<const uint8_t *>(1)) warm = nullptr;
    }
    if (!warm || !jacket_flag(game, warm)) return hook("jacket warm-up", nullptr, nullptr, nullptr);
    return hook("jacket warm-up", warm, reinterpret_cast<void *>(&no_warm), reinterpret_cast<void **>(&warm_orig));
}

bool retries(const Module &game) {
    const uint8_t *fn;
    size_t len;
    if (!owner(game, find_cstring(game, "/data/imagefs/seq/%s/%s"), fn, len)) return patch_bytes("missing file retries", nullptr, nullptr, 0);
    Pattern p;
    parse_pattern("B9 2C 01 00 00 FF ?? FF 15", p);
    auto hits = find_all(fn, len, p);
    if (hits.size() != 2) return patch_bytes("missing file retries", nullptr, nullptr, 0);
    static const uint8_t nop6[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    bool ok = true;
    for (auto h : hits) ok &= patch_bytes("missing file retries", h + 7, nop6, sizeof(nop6));
    return ok;
}

bool coin(const Module &game) {
    Pattern p;
    parse_pattern("B9 E8 03 00 00 48 83 C4 ?? 5F 5E 5D 5B 48 FF 25", p);
    std::vector<const uint8_t *> hits;
    for (auto &f : owners(game, find_cstring(game, "/dev/nvram/coin.xml")))
        for (auto h : find_all(f.first, f.second, p)) hits.push_back(h);
    static const uint8_t zero[4] = {0, 0, 0, 0};
    return patch_bytes("coin settings pause", hits.size() == 1 ? hits[0] + 1 : nullptr, zero, sizeof(zero));
}

bool io_reset(const Module &game) {
    Pattern brk, settle;
    parse_pattern("48 2B 43 ?? 48 3D 2C 01 00 00 76 ?? FF 15", brk);
    parse_pattern("48 2B 43 ?? 48 3D B0 04 00 00 0F 86", settle);
    auto b = find_unique(game.text, game.text_size, brk);
    auto s = find_unique(game.text, game.text_size, settle);
    void **slot = find_iat_slot(game, "KERNEL32.dll", "EscapeCommFunction");
    const uint8_t *fn = nullptr, *other;
    size_t len, other_len;
    if (b && s && slot && b[3] == s[3] && function_span(b, fn, len) && function_span(s, other, other_len) && fn == other && is_entry(fn))
        reset_stamp = b[3];
    else
        fn = nullptr;
    if (!hook("io board reset", fn, reinterpret_cast<void *>(&reset_step), reinterpret_cast<void **>(&reset_orig))) return false;
    return patch_iat(slot, reinterpret_cast<void *>(&escape), reinterpret_cast<void **>(&escape_orig));
}

bool banks(const Module &game) {
    const char *what = "sound bank reads";
    Pattern rest, pass, read;
    parse_pattern("8B 4D 04 FF 15 ?? ?? ?? ?? B9 02 00 00 00 FF 15 ?? ?? ?? ?? 44 38 BD ?? ?? 00 00 0F 84", rest);
    parse_pattern("48 8B 9B ?? ?? 00 00 B9 08 00 00 00 FF 15 ?? ?? ?? ?? 48 85 DB 75", pass);
    parse_pattern("BF 00 00 04 00 2B 83 ?? ?? 00 00 3B C7 0F 4C F8 FF 15 ?? ?? ?? ?? 48 63 93 ?? ?? 00 00 44 8B C7 48 03 93 ?? ?? 00 00 48 8B F0 8B 8B ?? ?? 00 00 FF 15", read);
    auto r = find_unique(game.text, game.text_size, rest);
    auto p = find_unique(game.text, game.text_size, pass);
    auto d = find_unique(game.text, game.text_size, read);
    const uint8_t *fr, *fp, *fd;
    size_t lr, lp, ld;
    if (!r || !p || !d || !function_span(r, fr, lr) || !function_span(p, fp, lp) || !function_span(d, fd, ld) || fr != fp || fr != fd)
        return redirect_call6(what, nullptr, nullptr);
    auto rest_at = r + 14, pass_at = p + 12, read_at = d + 48;
    auto sleep_slot = rel32_target(rest_at, 2, 6);
    if (rel32_target(pass_at, 2, 6) != sleep_slot || iat_slot_dll(game, reinterpret_cast<void **>(const_cast<uint8_t *>(sleep_slot))) == nullptr ||
        iat_slot_dll(game, reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(read_at, 2, 6)))) == nullptr)
        return redirect_call6(what, nullptr, nullptr);
    bank_sleep_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(sleep_slot));
    bank_read_slot = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(read_at, 2, 6)));
    return redirect_call6(what, read_at, reinterpret_cast<const void *>(bank_read_chunk)) &&
           redirect_call6(what, pass_at, reinterpret_cast<const void *>(bank_pass)) &&
           redirect_call6(what, rest_at, reinterpret_cast<const void *>(bank_rest));
}

bool apply(const Module &game) {
    bool steps = !fb_off("steps");
    bool e = steps && io_reset(game);
    bool f = !fb_off("banks") && banks(game);
    bool a = !fb_off("logo") && warning(game);
    bool b = steps && jacket(game);
    bool c = steps && retries(game);
    bool d = steps && coin(game);
    return a || b || c || d || e || f;
}

}

Fix fix_gdwaits() { return {"boot waits", apply}; }
