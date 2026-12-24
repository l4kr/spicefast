#include <windows.h>

#include "clock_wait.h"
#include "scan.h"

bool read_clock_flags(const uint8_t *fn, ClockFlags &out) {
    Pattern p;
    if (!parse_pattern("55 48 83 EC 30 48 8D 6C 24 20 48 C7 45 00 FE FF FF FF "
                       "0F B6 05 ?? ?? ?? ?? 85 C0 74 06 48 8D 65 10 5D C3 "
                       "0F B6 05 ?? ?? ?? ?? 85 C0 74 06 48 8D 65 10 5D C3 "
                       "B9 F4 01 00 00 E8 ?? ?? ?? ?? EB D2",
                       p) ||
        p.bytes.size() != clock_wait_size) {
        return false;
    }
    for (size_t i = 0; i < p.bytes.size(); i++) {
        if (p.mask[i] && fn[i] != p.bytes[i]) return false;
    }
    out.done = rel32_target(fn + 0x12, 3, 7);
    out.stop = rel32_target(fn + 0x23, 3, 7);
    return true;
}

ClockWait wait_for_clock(const ClockFlags &flags, unsigned limit_ms) {
    auto began = GetTickCount64();
    while (true) {
        if (*flags.done) return ClockWait::Set;
        if (*flags.stop) return ClockWait::Stopped;
        if (GetTickCount64() - began >= limit_ms) return ClockWait::GaveUp;
        Sleep(5);
    }
}
