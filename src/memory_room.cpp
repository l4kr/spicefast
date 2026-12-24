#include "memory_room.h"

#include <atomic>
#include <cstdlib>

static std::atomic<uintptr_t> next_high{high_memory_start};

static void *high_spot(size_t bytes) {
    constexpr size_t step = 64u << 10;
    return reinterpret_cast<void *>(next_high.fetch_add((bytes + 2 * step - 1) & ~(step - 1)));
}

uint8_t *alloc_high(size_t bytes) {
    if (bytes < high_memory_min) return static_cast<uint8_t *>(std::malloc(bytes));
    void *mem = VirtualAlloc(high_spot(bytes), bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) mem = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return static_cast<uint8_t *>(mem);
}

void free_high(uint8_t *mem, size_t bytes) {
    if (bytes < high_memory_min) std::free(mem);
    else if (mem) VirtualFree(mem, 0, MEM_RELEASE);
}

const uint8_t *map_high(HANDLE mapping, size_t bytes) {
    if (!mapping) return nullptr;
    void *view = MapViewOfFileEx(mapping, FILE_MAP_READ, 0, 0, 0, high_spot(bytes));
    if (!view) view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    return static_cast<const uint8_t *>(view);
}

bool LowRoom::hold(size_t bytes) {
    if (mem_) return false;
    mem_ = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    return mem_ != nullptr;
}

bool LowRoom::release() {
    void *mem = InterlockedExchangePointer(&mem_, nullptr);
    return mem && VirtualFree(mem, 0, MEM_RELEASE);
}
