#pragma once
#include <cstddef>
#include <cstdint>

struct ClockFlags {
    const volatile uint8_t *done = nullptr;
    const volatile uint8_t *stop = nullptr;
};

enum class ClockWait { Set, Stopped, GaveUp };

constexpr size_t clock_wait_size = 0x40;

bool read_clock_flags(const uint8_t *fn, ClockFlags &out);
ClockWait wait_for_clock(const ClockFlags &flags, unsigned limit_ms);
