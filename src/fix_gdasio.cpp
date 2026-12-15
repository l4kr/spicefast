#include <windows.h>
#include <cstring>
#include <vector>

#include "asio_lookup.h"
#include "fixes.h"
#include "scan.h"

namespace {

using LowerFn = DWORD(WINAPI *)(LPSTR, DWORD);
using EnumFn = LONG(WINAPI *)(HKEY, DWORD, LPSTR, DWORD);

LowerFn lower_real = nullptr;
EnumFn enum_real = nullptr;
thread_local char pending[256];
thread_local bool have_pending = false;

DWORD WINAPI lower(LPSTR text, DWORD len) {
    DWORD r = lower_real(text, len);
    have_pending = text && len < sizeof(pending);
    if (have_pending) {
        std::memcpy(pending, text, len);
        pending[len] = 0;
    }
    return r;
}

LONG WINAPI enumerate(HKEY clsids, DWORD index, LPSTR name, DWORD size) {
    if (index == 0 && have_pending) {
        have_pending = false;
        int r = asio_lookup(clsids, pending, name, size);
        if (r == asio_found) return ERROR_SUCCESS;
        if (r == asio_missing) return ERROR_NO_MORE_ITEMS;
    }
    return enum_real(clsids, index, name, size);
}

bool apply(const Module &game) {
    const char *what = "asio driver lookup";
    void **lower_slot = find_iat_slot(game, "USER32.dll", "CharLowerBuffA");
    void **open_slot = find_iat_slot(game, "ADVAPI32.dll", "RegOpenKeyA");
    void **enum_slot = find_iat_slot(game, "ADVAPI32.dll", "RegEnumKeyA");
    if (!lower_slot || !open_slot || !enum_slot) return redirect_call6(what, nullptr, nullptr);
    Pattern lower_at, enum_at;
    parse_pattern("FF 15 ?? ?? ?? ?? 4C 8D 44 24 ?? 48 C7 C1 00 00 00 80 48 8D 15 ?? ?? ?? ?? FF 15", lower_at);
    parse_pattern("41 B9 00 02 00 00 41 FF C6 FF 15", enum_at);
    std::vector<const uint8_t *> lowers, enums;
    for (auto h : find_all(game.text, game.text_size, lower_at)) {
        auto key = rel32_target(h + 18, 3, 7);
        if (rel32_target(h, 2, 6) != reinterpret_cast<const uint8_t *>(lower_slot)) continue;
        if (rel32_target(h + 25, 2, 6) != reinterpret_cast<const uint8_t *>(open_slot)) continue;
        if (!in_rdata(game, key, 6) || _strnicmp(reinterpret_cast<const char *>(key), "clsid", 6) != 0) continue;
        lowers.push_back(h);
    }
    for (auto h : find_all(game.text, game.text_size, enum_at)) {
        if (rel32_target(h + 9, 2, 6) == reinterpret_cast<const uint8_t *>(enum_slot)) enums.push_back(h + 9);
    }
    if (lowers.empty() || lowers.size() != enums.size()) return redirect_call6(what, nullptr, nullptr);
    for (size_t i = 0; i < lowers.size(); i++) {
        const uint8_t *a, *b;
        size_t la, lb;
        if (!function_span(lowers[i], a, la) || !function_span(enums[i], b, lb) || a != b || enums[i] < lowers[i]) return redirect_call6(what, nullptr, nullptr);
    }
    lower_real = reinterpret_cast<LowerFn>(*lower_slot);
    enum_real = reinterpret_cast<EnumFn>(*enum_slot);
    bool ok = true;
    for (size_t i = 0; i < lowers.size(); i++) {
        ok = redirect_call6(what, lowers[i], reinterpret_cast<const void *>(&lower)) && ok;
        ok = redirect_call6(what, enums[i], reinterpret_cast<const void *>(&enumerate)) && ok;
    }
    return ok;
}

}

Fix fix_gdasio() { return {"open the ASIO driver's class directly instead of walking every registered class", apply}; }
