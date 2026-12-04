#include <windows.h>
#include <cstring>
#include <vector>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using BreakFn = BOOL(WINAPI *)(HANDLE);
using StateFn = bool(__fastcall *)(uint8_t *manager);

static BreakFn set_break_orig = nullptr;
static BreakFn clear_break_orig = nullptr;
using TimeFn = int64_t(__cdecl *)();

static StateFn state_orig = nullptr;
static StateFn sync_orig[2] = {};
static TimeFn now_ms = nullptr;
static uint32_t deadline_offset = 0;
static uint8_t *volatile emulated_manager = nullptr;
static thread_local bool emulated_break = false;

static bool is_emulated(HANDLE h) {
    auto p = reinterpret_cast<uintptr_t>(h);
    if (p < 0x10000 || (p & 7)) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(h, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) || (mbi.Protect & PAGE_GUARD)) return false;
    if (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize < p + sizeof(void *)) return false;
    auto vtable = *reinterpret_cast<const uint8_t *const *>(h);
    auto exe = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(exe + reinterpret_cast<const IMAGE_DOS_HEADER *>(exe)->e_lfanew);
    return vtable >= exe && vtable < exe + nt->OptionalHeader.SizeOfImage;
}

static bool observe(HANDLE h, BOOL ok) {
    DWORD err = GetLastError();
    bool emulated = ok && is_emulated(h);
    SetLastError(err);
    return emulated;
}

static BOOL WINAPI set_break_hook(HANDLE h) {
    BOOL ok = set_break_orig(h);
    emulated_break = observe(h, ok);
    return ok;
}

static BOOL WINAPI clear_break_hook(HANDLE h) {
    BOOL ok = clear_break_orig(h);
    emulated_break = observe(h, ok);
    return ok;
}

static bool __fastcall state_hook(uint8_t *manager) {
    emulated_break = false;
    bool done = state_orig(manager);
    if (emulated_break) {
        *reinterpret_cast<int64_t *>(manager + deadline_offset) = 0;
        emulated_manager = manager;
    }
    return done;
}

template <int I>
static bool __fastcall sync_hook(uint8_t *manager) {
    bool done = sync_orig[I](manager);
    if (manager == emulated_manager) {
        auto &deadline = *reinterpret_cast<int64_t *>(manager + deadline_offset);
        int64_t left = deadline - now_ms();
        if (left > 250 && left <= 500) deadline = 0;
    }
    return done;
}

static std::vector<const uint8_t *> find_sync(const Module &iob) {
    Pattern quiet;
    parse_pattern("FF 15 ?? ?? ?? ?? 48 05 F4 01 00 00 48 89 86 ?? ?? ?? ??", quiet);
    void **clock = find_iat_slot(iob, "libacc.dll", "?GetTime@AC_TIME@@YA_JXZ");
    std::vector<const uint8_t *> fns;
    std::vector<int> uses;
    if (!clock) return {};
    for (auto h : find_all(iob.text, iob.text_size, quiet)) {
        uint32_t off;
        std::memcpy(&off, h + 15, 4);
        const uint8_t *begin;
        size_t len;
        if (off != deadline_offset || rel32_target(h, 2, 6) != reinterpret_cast<const uint8_t *>(clock) || !function_of(h, begin, len)) return {};
        size_t i = 0;
        while (i < fns.size() && fns[i] != begin) i++;
        if (i == fns.size()) {
            fns.push_back(begin);
            uses.push_back(0);
        }
        uses[i]++;
    }
    if (fns.empty() || fns.size() > 2) return {};
    for (int u : uses) {
        if (u != 2) return {};
    }
    now_ms = reinterpret_cast<TimeFn>(*clock);
    return fns;
}

static bool apply(const Module &) {
    Module iob = load_module(L"libaio-iob.dll");
    Module aio = load_module(L"libaio.dll");
    if (!iob.text || !aio.text) return false;

    Pattern hold;
    parse_pattern("FF 15 ?? ?? ?? ?? 48 05 FA 00 00 00 48 89 87 ?? ?? ?? ?? 48 8B 5C 24 20", hold);
    auto at = find_unique(iob.text, iob.text_size, hold);
    if (!at) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "card reader: code not found in this version, skipped");
        return false;
    }
    std::memcpy(&deadline_offset, at + 15, 4);

    const uint8_t *fn;
    size_t len;
    if (!function_of(at, fn, len)) return false;
    Pattern line_break;
    parse_pattern("48 8B 8F ?? ?? 00 00 48 8B 01 ?? ?? ?? 48 8D 54 24 ?? FF 50 40", line_break);
    if (find_all(fn, len, line_break).size() != 2) return false;

    Pattern settle;
    parse_pattern("48 05 B8 0B 00 00 48 89 87", settle);
    int settles = 0;
    for (auto s : find_all(fn, len, settle)) {
        uint32_t off;
        std::memcpy(&off, s + 9, 4);
        if (off == deadline_offset) settles++;
    }
    if (settles == 0) return false;

    void **set_slot = find_iat_slot(aio, "KERNEL32.dll", "SetCommBreak");
    void **clear_slot = find_iat_slot(aio, "KERNEL32.dll", "ClearCommBreak");
    if (!set_slot || !clear_slot) return false;
    if (!patch_iat(set_slot, reinterpret_cast<void *>(set_break_hook), reinterpret_cast<void **>(&set_break_orig))) return false;
    if (!patch_iat(clear_slot, reinterpret_cast<void *>(clear_break_hook), reinterpret_cast<void **>(&clear_break_orig))) return false;
    if (!hook("card reader", fn, reinterpret_cast<void *>(state_hook), reinterpret_cast<void **>(&state_orig))) return false;
    void *sync_hooks[] = {reinterpret_cast<void *>(&sync_hook<0>), reinterpret_cast<void *>(&sync_hook<1>)};
    auto sync = find_sync(iob);
    for (size_t i = 0; i < sync.size(); i++) hook("card reader sync", sync[i], sync_hooks[i], reinterpret_cast<void **>(&sync_orig[i]));
    return true;
}

Fix fix_serial() { return {"skip serial settle wait for the emulated card reader", apply}; }
