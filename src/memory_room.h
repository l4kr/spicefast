#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

constexpr uintptr_t high_memory_start = 0x30000000000;
constexpr size_t high_memory_min = 256u << 10;
constexpr size_t low_room_bytes = 64u << 20;

uint8_t *alloc_high(size_t bytes);
void free_high(uint8_t *mem, size_t bytes);
const uint8_t *map_high(HANDLE mapping, size_t bytes);

class LowRoom {
public:
    bool hold(size_t bytes);
    bool release();
    void *address() const { return mem_; }

private:
    void *volatile mem_ = nullptr;
};
