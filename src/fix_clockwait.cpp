#include <windows.h>

#include "clock_wait.h"
#include "fixes.h"
#include "spicesdk.h"

using WaitFn = void(__cdecl *)();

static constexpr unsigned answer_limit_ms = 1000;

static WaitFn wait_orig = nullptr;
static ClockFlags flags;

static void __cdecl wait_hook() {
    if (wait_for_clock(flags, answer_limit_ms) == ClockWait::GaveUp) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "no time server reply after 1 s; booting on the PC clock while sync continues in the background");
    }
}

static bool apply(const Module &) {
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    auto fn = avs ? reinterpret_cast<const uint8_t *>(GetProcAddress(avs, "XCgsqzn0000149")) : nullptr;
    const uint8_t *begin;
    size_t len;
    if (!fn || !function_of(fn, begin, len) || begin != fn || len < clock_wait_size || !read_clock_flags(fn, flags)) {
        return hook("internet clock wait", nullptr, nullptr, nullptr);
    }
    return hook("internet clock wait", fn, reinterpret_cast<void *>(wait_hook), reinterpret_cast<void **>(&wait_orig));
}

Fix fix_clockwait() { return {"stop waiting for time servers after 1 s", apply}; }
