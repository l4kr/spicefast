#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using SleepUntilFn = void(__fastcall *)(const void *until);

static SleepUntilFn sleep_orig = nullptr;
static void **scaling_slot = nullptr;

static bool in_exe(const uint8_t *p) {
    auto exe = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(exe + reinterpret_cast<const IMAGE_DOS_HEADER *>(exe)->e_lfanew);
    return p >= exe && p < exe + nt->OptionalHeader.SizeOfImage;
}

static bool readable(const uint8_t *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (!(mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_READONLY | PAGE_READWRITE))) return false;
    return p + n <= static_cast<const uint8_t *>(mbi.BaseAddress) + mbi.RegionSize;
}

static bool spice_owns_scaling() {
    auto p = static_cast<const uint8_t *>(*scaling_slot);
    for (int hop = 0; hop < 4 && p; hop++) {
        if (in_exe(p)) return true;
        if (!readable(p, 16)) return false;
        if (p[0] == 0xE9) {
            p = rel32_target(p, 1, 5);
        } else if (p[0] == 0xFF && p[1] == 0x25) {
            auto at = rel32_target(p, 2, 6);
            if (!readable(at, 8)) return false;
            std::memcpy(&p, at, 8);
        } else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) {
            std::memcpy(&p, p + 2, 8);
        } else {
            return false;
        }
    }
    return false;
}

static void __fastcall settle_hook(const void *until) {
    if (spice_owns_scaling()) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor scaling is handled by spice, skipped the 1 s settle wait");
        return;
    }
    sleep_orig(until);
}

static bool apply(const Module &game) {
    Pattern p;
    parse_pattern("B9 02 00 00 00 FF 15 ?? ?? ?? ?? E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 05 80 96 98 00 48 6B C8 64", p);
    auto at = find_unique(game.text, game.text_size, p);
    scaling_slot = find_iat_slot(game, "USER32.dll", "DisplayConfigSetDeviceInfo");
    if (!at || !scaling_slot || at[0x5B] != 0xE8) return redirect_call("display settle", nullptr, nullptr);
    auto scaler = rel32_target(at + 11, 1, 5);
    const uint8_t *begin;
    size_t len;
    if (!is_entry(scaler) || !function_of(scaler, begin, len)) return redirect_call("display settle", nullptr, nullptr);
    bool sets_scaling = false;
    for (size_t i = 0; i + 6 <= len; i++) {
        if (begin[i] == 0xFF && begin[i + 1] == 0x15 && rel32_target(begin + i, 2, 6) == reinterpret_cast<uint8_t *>(scaling_slot)) sets_scaling = true;
    }
    auto sleeper = rel32_target(at + 0x5B, 1, 5);
    if (!sets_scaling || !is_entry(sleeper)) return redirect_call("display settle", nullptr, nullptr);
    sleep_orig = reinterpret_cast<SleepUntilFn>(const_cast<uint8_t *>(sleeper));
    return redirect_call("display settle", at + 0x5B, reinterpret_cast<void *>(settle_hook));
}

Fix fix_settle() { return {"skip the monitor scaling settle wait when spice blocks scaling", apply}; }
